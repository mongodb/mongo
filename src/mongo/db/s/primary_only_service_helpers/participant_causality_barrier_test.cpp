// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/s/primary_only_service_helpers/participant_causality_barrier.h"

#include "mongo/db/sharding_environment/shard_server_test_fixture.h"
#include "mongo/executor/mock_async_rpc.h"
#include "mongo/executor/network_interface_factory.h"
#include "mongo/executor/thread_pool_task_executor.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest

namespace mongo {
namespace {

bool requestOsiMatches(const write_ops::UpdateCommandRequest& cmd,
                       const OperationSessionInfo& expected) {
    const auto& args = cmd.getGenericArguments();
    return args.getLsid() && expected.getSessionId() &&
        args.getLsid()->getId() == expected.getSessionId()->getId() &&
        args.getTxnNumber() == expected.getTxnNumber();
}

// Matches the no-op write that the barrier sends, carrying 'osi'.
auto matchesNoopWriteWithOsi(const OperationSessionInfo& osi) {
    return [osi](const auto& req) {
        auto cmd = write_ops::UpdateCommandRequest::parse(
            req.cmdBSON.addFields(BSON("$db" << req.dbName)),
            IDLParserContext("ParticipantCausalityBarrierTest"));
        return requestOsiMatches(cmd, osi);
    };
}

class ParticipantCausalityBarrierTest : public ShardServerTestFixture {
public:
    bool shouldSetupTransportLayer() const override {
        return true;
    }

    void setUp() override {
        ShardServerTestFixture::setUp();
        addRemoteShards({{kShardId, HostAndPort("shard0", 1234)}});

        _executor = executor::ThreadPoolTaskExecutor::create(
            ThreadPool::make({
                .poolName = "ParticipantCausalityBarrierTest",
            }),
            executor::makeNetworkInterface("ParticipantCausalityBarrierTest"));
        _executor->startup();

        auto mock = std::make_unique<async_rpc::AsyncMockAsyncRPCRunner>();
        async_rpc::detail::AsyncRPCRunner::set(getServiceContext(), std::move(mock));
    }

    void tearDown() override {
        _executor->shutdown();
        ShardServerTestFixture::tearDown();
    }

protected:
    const ShardId kShardId{"shard0"};
    std::shared_ptr<executor::ThreadPoolTaskExecutor> _executor;
};

TEST_F(ParticipantCausalityBarrierTest, NoopWriteRequestIncludesProvidedOSI) {
    OperationSessionInfo osi;
    osi.setSessionId(makeLogicalSessionIdForTest());
    osi.setTxnNumber(TxnNumber{42});

    auto* runner = dynamic_cast<async_rpc::AsyncMockAsyncRPCRunner*>(
        async_rpc::detail::AsyncRPCRunner::get(operationContext()->getServiceContext()));

    auto expectation = runner->expect(
        matchesNoopWriteWithOsi(osi), BSON("ok" << 1), "NoopWriteRequestIncludesProvidedOSI");

    ParticipantCausalityBarrier barrier{
        {kShardId}, _executor, operationContext()->getCancellationToken()};
    barrier.perform(operationContext(), osi);

    expectation.get();
}

// A shard that fails the no-op write fails the barrier with that shard's error, so that a caller
// can tell a non-retryable failure from a transient one.
TEST_F(ParticipantCausalityBarrierTest, NoopWriteFailureOnShardFailsBarrierWithShardError) {
    OperationSessionInfo osi;
    osi.setSessionId(makeLogicalSessionIdForTest());
    osi.setTxnNumber(TxnNumber{42});

    auto* runner = dynamic_cast<async_rpc::AsyncMockAsyncRPCRunner*>(
        async_rpc::detail::AsyncRPCRunner::get(operationContext()->getServiceContext()));

    auto expectation = runner->expect(
        matchesNoopWriteWithOsi(osi),
        BSON("ok" << 0 << "code" << static_cast<int>(ErrorCodes::InvalidOptions) << "codeName"
                  << ErrorCodes::errorString(ErrorCodes::InvalidOptions) << "errmsg"
                  << "Simulating a shard that fails the no-op write"),
        "NoopWriteFailureOnShardFailsBarrierWithShardError");

    ParticipantCausalityBarrier barrier{
        {kShardId}, _executor, operationContext()->getCancellationToken()};
    ASSERT_THROWS_CODE_AND_WHAT(barrier.perform(operationContext(), osi),
                                DBException,
                                ErrorCodes::InvalidOptions,
                                "Simulating a shard that fails the no-op write");

    expectation.get();
}

}  // namespace
}  // namespace mongo
