// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/sharding_environment/client/shard_remote.h"

#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/client/connection_string.h"
#include "mongo/client/remote_command_targeter_factory_mock.h"
#include "mongo/client/remote_command_targeter_mock.h"
#include "mongo/client/retry_strategy_server_parameters_gen.h"
#include "mongo/db/error_labels.h"
#include "mongo/db/global_catalog/type_shard.h"
#include "mongo/db/sharding_environment/client/shard.h"
#include "mongo/db/sharding_environment/sharding_mongos_test_fixture.h"
#include "mongo/db/topology/shard_registry.h"
#include "mongo/executor/network_test_env.h"
#include "mongo/executor/remote_command_request.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/duration.h"

#include <cmath>
#include <cstddef>
#include <set>
#include <string_view>
#include <system_error>
#include <utility>

#include <boost/move/utility_core.hpp>
#include <fmt/format.h>
// IWYU pragma: no_include "cxxabi.h"

namespace mongo {
namespace {

constexpr std::string_view kNamespaceName = "unittests.shard_remote_test";
const HostAndPort kTestConfigShardHost = HostAndPort("FakeConfigHost", 12345);

struct TestShardInfo {
    ShardId id;
    std::vector<HostAndPort> hosts;
};

std::array kTestShards = {
    TestShardInfo{
        .id = ShardId("FakeShard1"),
        .hosts = {HostAndPort("FakeShard1Host", 12345), HostAndPort("FakeShard1Host2", 12345)}},
    TestShardInfo{
        .id = ShardId("FakeShard2"),
        .hosts = {HostAndPort("FakeShard2Host", 12345), HostAndPort("FakeShard2Host2", 12345)}},
    TestShardInfo{
        .id = ShardId("FakeShard3"),
        .hosts = {HostAndPort("FakeShard3Host", 12345), HostAndPort("FakeShard3Host2", 12345)}},
};

class ShardRemoteTest : public ShardingTestFixture {
protected:
    void setUp() override {
        ShardingTestFixture::setUp();

        configTargeter()->setFindHostReturnValue(kTestConfigShardHost);

        std::vector<ShardType> shards;

        for (const auto& shard : kTestShards) {
            ShardType shardType;
            auto host = ConnectionString::forReplicaSet(shard.id.toString(), shard.hosts);
            shardType.setName(shard.id.toString());
            shardType.setHost(host.toString());
            shards.push_back(shardType);

            std::unique_ptr<RemoteCommandTargeterMock> targeter(
                std::make_unique<RemoteCommandTargeterMock>());
            targeter->setConnectionStringReturnValue(host);
            targeter->setFindHostsReturnValue(shard.hosts);

            targeterFactory()->addTargeterToReturn(host, std::move(targeter));
        }

        setupShards(shards);
    }

    void runDummyCommandOnShard(ShardId shardId,
                                Shard::RetryPolicy retryPolicy = Shard::RetryPolicy::kNoRetry) {
        auto shard = unittest::assertGet(shardRegistry()->getShard(operationContext(), shardId));
        auto result = uassertStatusOK(
            shard->runCommand(operationContext(),
                              ReadPreferenceSetting{ReadPreference::PrimaryOnly},
                              DatabaseName::createDatabaseName_forTest(boost::none, "unusedDb"),
                              BSON("unused" << "cmd"),
                              retryPolicy));
        uassertStatusOK(result.commandStatus);
    }

    void runDummyCommandOnShardWithMaxTimeMS(
        ShardId shardId,
        Milliseconds maxTimeMS,
        Shard::RetryPolicy retryPolicy = Shard::RetryPolicy::kNoRetry,
        Shard::TimeoutPolicy timeoutPolicy = Shard::TimeoutPolicy::kMaxTimeMS) {
        auto shard = unittest::assertGet(shardRegistry()->getShard(operationContext(), shardId));
        auto result = uassertStatusOK(
            shard->runCommand(operationContext(),
                              ReadPreferenceSetting{ReadPreference::PrimaryOnly},
                              DatabaseName::createDatabaseName_forTest(boost::none, "unusedDb"),
                              BSON("unused" << "cmd"),
                              maxTimeMS,
                              retryPolicy,
                              timeoutPolicy));
        uassertStatusOK(result.commandStatus);
    }

    void runExhaustiveRetryBackoffTest(auto networkCommand) {
        for (int i = 0; i < kMaxCommandExecutions; ++i) {
            onCommand(networkCommand);

            if (i < kDefaultClientMaxRetryAttemptsDefault) {
                ASSERT_GT(advanceUntilReadyRequest(), Milliseconds{0});
            }
        }
    }

    void runRetryBackoffTestExpectingExponentialDelay(auto networkCommand, Milliseconds baseDelay) {
        for (int i = 0; i < kMaxCommandExecutions; ++i) {
            onCommand(networkCommand);

            if (i < kDefaultClientMaxRetryAttemptsDefault) {
                ASSERT_GTE(advanceUntilReadyRequest(),
                           baseDelay * static_cast<std::int64_t>(std::exp2(i + 1)));
            }
        }
    }

    inline static auto errorLabelsSystemOverloaded =
        std::vector{std::string{ErrorLabel::kSystemOverloadedError}};

    static constexpr auto kSystemOverloadedErrorCode = ErrorCodes::IngressRequestRateLimitExceeded;
    static constexpr int kMaxCommandExecutions = kDefaultClientMaxRetryAttemptsDefault + 1;
    static constexpr std::uint32_t kKnownGoodSeed = 0xc0ffee;

    inline static auto kConfigShard = ShardId("config");
    FailPointEnableBlock _{"returnMaxBackoffDelay"};
};

class ShardRetryabilityTest : public ShardRemoteTest {
protected:
    inline static const std::array retryableErrorLabel = {std::string{ErrorLabel::kRetryableError}};
    inline static const std::array retryableWriteLabel = {std::string{ErrorLabel::kRetryableWrite}};

    void setUp() override {
        ShardRemoteTest::setUp();
        _shard =
            uassertStatusOK(shardRegistry()->getShard(operationContext(), kTestShards.front().id));
    }

    void tearDown() override {
        _shard = nullptr;
        ShardRemoteTest::tearDown();
    }

    std::shared_ptr<Shard> _shard;
};

TEST_F(ShardRemoteTest, TargeterMarksHostAsDownWhenConfigStepdown) {
    ASSERT_EQ(0UL, configTargeter()->getAndClearMarkedDownHosts().size());
    auto future = launchAsync([&] { runDummyCommandOnShard(kConfigShard); });

    auto error = Status(ErrorCodes::PrimarySteppedDown, "Config stepped down");
    onCommand([&](const executor::RemoteCommandRequest& request) { return error; });

    ASSERT_THROWS_CODE(future.default_timed_get(), DBException, ErrorCodes::PrimarySteppedDown);
    ASSERT_EQ(1UL, configTargeter()->getAndClearMarkedDownHosts().size());
}

TEST_F(ShardRemoteTest, GridSetRetryBudgetCapacityServerParameter) {
    auto firstShard = kTestShards.front().id;
    auto firstShardHostAndPort = kTestShards.front().hosts.front();

    auto shard = uassertStatusOK(shardRegistry()->getShard(operationContext(), firstShard));
    auto& retryBudget = shard->getRetryBudget_forTest();
    auto retryStrategy = Shard::RetryStrategy{
        *shard,
        Shard::RetryPolicy::kIdempotent,
        Shard::RetryStrategy::RequestStartTransactionState::kNotStartingTransaction};

    auto initialBalance = retryBudget.getBalance_forTest();

    {
        auto _ = unittest::ServerParameterGuard{"shardRetryTokenBucketCapacity",
                                                retryBudget.getBalance_forTest() + 1};
        retryStrategy.recordSuccess(firstShardHostAndPort);
        ASSERT_GT(retryBudget.getBalance_forTest(), initialBalance);
    }
}

TEST_F(ShardRemoteTest, GridSetRetryBudgetReturnRateServerParameter) {
    auto firstShard = kTestShards.front().id;
    auto firstShardHostAndPort = kTestShards.front().hosts.front();

    auto shard = uassertStatusOK(shardRegistry()->getShard(operationContext(), firstShard));
    auto& retryBudget = shard->getRetryBudget_forTest();
    auto retryStrategy = Shard::RetryStrategy{
        *shard,
        Shard::RetryPolicy::kIdempotent,
        Shard::RetryStrategy::RequestStartTransactionState::kNotStartingTransaction};

    auto initialBalance = retryBudget.getBalance_forTest();
    auto error = Status(ErrorCodes::PrimarySteppedDown, "Interrupted at shutdown");

    constexpr auto kReturnRate = 0.5;

    {
        auto _ = unittest::ServerParameterGuard{"shardRetryTokenReturnRate", kReturnRate};
        // We consume some tokens in order to be able to observe the return rate.
        for (int i = 0; i < 2; ++i) {
            ASSERT(retryStrategy.recordFailureAndEvaluateShouldRetry(
                error, firstShardHostAndPort, errorLabelsSystemOverloaded, boost::none));
        }

        // We test that the return rate was changed by observing how many tokens were returned by
        // recordSuccess.
        retryStrategy.recordSuccess(firstShardHostAndPort);
        ASSERT_EQ(retryBudget.getBalance_forTest(), initialBalance - 1 + kReturnRate);
    }
}

TEST_F(ShardRemoteTest, ShardRetryStrategy) {
    constexpr auto backoff = Milliseconds{100};
    auto firstShard = kTestShards.front().id;
    auto firstShardHostAndPort = kTestShards.front().hosts.front();

    auto shardState = getShardState(firstShard);
    auto& [retryBudget, stats] = *shardState;

    auto shard = uassertStatusOK(shardRegistry()->getShard(operationContext(), firstShard));
    auto retryStrategy = Shard::RetryStrategy{
        *shard,
        Shard::RetryPolicy::kIdempotent,
        Shard::RetryStrategy::RequestStartTransactionState::kNotStartingTransaction};

    auto initialBalance = retryBudget.getBalance_forTest();
    auto error = Status(ErrorCodes::PrimarySteppedDown, "Interrupted at shutdown");

    ASSERT(retryStrategy.recordFailureAndEvaluateShouldRetry(
        error, firstShardHostAndPort, errorLabelsSystemOverloaded, boost::none));
    ASSERT_LT(retryBudget.getBalance_forTest(), initialBalance);
    ASSERT_NE(std::ranges::find(retryStrategy.getTargetingMetadata().deprioritizedServers,
                                firstShardHostAndPort),
              retryStrategy.getTargetingMetadata().deprioritizedServers.end());

    ASSERT_EQ(stats.numOperationsAttempted.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverload.loadRelaxed(), 0);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.loadRelaxed(), 0);
    ASSERT_EQ(stats.numOverloadErrorsReceived.loadRelaxed(), 1);
    ASSERT_EQ(stats.numRetriesDueToOverloadAttempted.loadRelaxed(), 0);
    ASSERT_EQ(stats.totalBackoffTimeMillis.loadRelaxed(), 0);

    ASSERT(retryStrategy.recordFailureAndEvaluateShouldRetry(
        error, firstShardHostAndPort, errorLabelsSystemOverloaded, boost::none));

    ASSERT_EQ(stats.numOverloadErrorsReceived.loadRelaxed(), 2);
    ASSERT_EQ(stats.numRetriesDueToOverloadAttempted.loadRelaxed(), 1);

    retryStrategy.recordBackoff(backoff);
    retryStrategy.recordSuccess(firstShardHostAndPort);

    ASSERT_EQ(stats.numOperationsAttempted.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverload.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOverloadErrorsReceived.loadRelaxed(), 2);
    ASSERT_EQ(stats.numRetriesDueToOverloadAttempted.loadRelaxed(), 2);
    ASSERT_EQ(stats.totalBackoffTimeMillis.loadRelaxed(), backoff.count());
}

TEST_F(ShardRemoteTest, ShardRetryStrategyZeroBudgetNoRetries) {
    auto attemptsGuard = unittest::ServerParameterGuard{"defaultClientMaxRetryAttempts", 0};

    auto firstShard = kTestShards.front().id;
    auto firstShardHostAndPort = kTestShards.front().hosts.front();

    auto shardState = getShardState(firstShard);
    auto& [retryBudget, stats] = *shardState;

    auto shard = uassertStatusOK(shardRegistry()->getShard(operationContext(), firstShard));
    auto retryStrategy = Shard::RetryStrategy{
        *shard,
        Shard::RetryPolicy::kIdempotent,
        Shard::RetryStrategy::RequestStartTransactionState::kNotStartingTransaction};

    auto error = Status(kSystemOverloadedErrorCode, "System overloaded");

    ASSERT_FALSE(retryStrategy.recordFailureAndEvaluateShouldRetry(
        error, firstShardHostAndPort, errorLabelsSystemOverloaded, boost::none));

    ASSERT_EQ(stats.numOperationsAttempted.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOverloadErrorsReceived.loadRelaxed(), 1);
    ASSERT_EQ(stats.numRetriesDueToOverloadAttempted.loadRelaxed(), 0);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverload.loadRelaxed(), 0);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.loadRelaxed(), 0);
}

TEST_F(ShardRemoteTest, ShardRetryStrategyCapExhaustedTwoRetries) {
    constexpr int kRetryAttempts = 2;
    auto attemptsGuard =
        unittest::ServerParameterGuard{"defaultClientMaxRetryAttempts", kRetryAttempts};

    auto firstShard = kTestShards.front().id;
    auto firstShardHostAndPort = kTestShards.front().hosts.front();

    auto shardState = getShardState(firstShard);
    auto& [retryBudget, stats] = *shardState;

    auto shard = uassertStatusOK(shardRegistry()->getShard(operationContext(), firstShard));
    auto retryStrategy = Shard::RetryStrategy{
        *shard,
        Shard::RetryPolicy::kIdempotent,
        Shard::RetryStrategy::RequestStartTransactionState::kNotStartingTransaction};

    auto error = Status(kSystemOverloadedErrorCode, "System overloaded");

    // First kRetryAttempts (2) calls succeed
    for (int i = 0; i < kRetryAttempts; ++i) {
        ASSERT_TRUE(retryStrategy.recordFailureAndEvaluateShouldRetry(
            error, firstShardHostAndPort, errorLabelsSystemOverloaded, boost::none));
    }
    // Cap exhausted, no retry occurs
    ASSERT_FALSE(retryStrategy.recordFailureAndEvaluateShouldRetry(
        error, firstShardHostAndPort, errorLabelsSystemOverloaded, boost::none));

    ASSERT_EQ(stats.numOperationsAttempted.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOverloadErrorsReceived.loadRelaxed(), kRetryAttempts + 1);
    ASSERT_EQ(stats.numRetriesDueToOverloadAttempted.loadRelaxed(), kRetryAttempts);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverload.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.loadRelaxed(), 0);
}

TEST_F(ShardRemoteTest, ShardRetryStrategyInterleavedNonOverloadError) {
    auto firstShard = kTestShards.front().id;
    auto firstShardHostAndPort = kTestShards.front().hosts.front();

    auto shardState = getShardState(firstShard);
    auto& [retryBudget, stats] = *shardState;

    auto shard = uassertStatusOK(shardRegistry()->getShard(operationContext(), firstShard));
    auto retryStrategy = Shard::RetryStrategy{
        *shard,
        Shard::RetryPolicy::kIdempotent,
        Shard::RetryStrategy::RequestStartTransactionState::kNotStartingTransaction};

    auto overloadError = Status(kSystemOverloadedErrorCode, "System overloaded");
    auto connectionError = Status(ErrorCodes::HostUnreachable, "Connection refused");

    // First attempt: fails with SystemOverloadedError — no retry metrics yet.
    ASSERT_TRUE(retryStrategy.recordFailureAndEvaluateShouldRetry(
        overloadError, firstShardHostAndPort, errorLabelsSystemOverloaded, boost::none));

    ASSERT_EQ(stats.numOperationsAttempted.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOverloadErrorsReceived.loadRelaxed(), 1);
    ASSERT_EQ(stats.numRetriesDueToOverloadAttempted.loadRelaxed(), 0);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverload.loadRelaxed(), 0);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.loadRelaxed(), 0);

    // Second attempt: fails with a non-overload connection error.
    // numRetriesDueToOverloadAttempted incremented to 1 — this is the first retry after overload.
    // AndSucceeded stays 0 because no command success has occurred yet.
    ASSERT_TRUE(retryStrategy.recordFailureAndEvaluateShouldRetry(
        connectionError, firstShardHostAndPort, {}, boost::none));

    ASSERT_EQ(stats.numOperationsAttempted.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOverloadErrorsReceived.loadRelaxed(), 1);
    ASSERT_EQ(stats.numRetriesDueToOverloadAttempted.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverload.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.loadRelaxed(), 0);

    // Third attempt: succeeds.
    // numRetriesDueToOverloadAttempted stays at 1 because the previous attempt was not an overload.
    // AndSucceeded increments to 1 now that the operation has succeeded.
    retryStrategy.recordSuccess(firstShardHostAndPort);

    ASSERT_EQ(stats.numOperationsAttempted.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOverloadErrorsReceived.loadRelaxed(), 1);
    ASSERT_EQ(stats.numRetriesDueToOverloadAttempted.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverload.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.loadRelaxed(), 1);
}

TEST_F(ShardRemoteTest, ShardRetryStrategyInterleavedNonOverloadErrorThenOverloadError) {
    auto firstShard = kTestShards.front().id;
    auto firstShardHostAndPort = kTestShards.front().hosts.front();

    auto shardState = getShardState(firstShard);
    auto& [retryBudget, stats] = *shardState;

    auto shard = uassertStatusOK(shardRegistry()->getShard(operationContext(), firstShard));
    auto retryStrategy = Shard::RetryStrategy{
        *shard,
        Shard::RetryPolicy::kIdempotent,
        Shard::RetryStrategy::RequestStartTransactionState::kNotStartingTransaction};

    auto overloadError = Status(kSystemOverloadedErrorCode, "System overloaded");
    auto connectionError = Status(ErrorCodes::HostUnreachable, "Connection refused");

    // First attempt: fails with SystemOverloadedError — no retry metrics yet.
    ASSERT_TRUE(retryStrategy.recordFailureAndEvaluateShouldRetry(
        overloadError, firstShardHostAndPort, errorLabelsSystemOverloaded, boost::none));

    ASSERT_EQ(stats.numOperationsAttempted.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOverloadErrorsReceived.loadRelaxed(), 1);
    ASSERT_EQ(stats.numRetriesDueToOverloadAttempted.loadRelaxed(), 0);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverload.loadRelaxed(), 0);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.loadRelaxed(), 0);

    // Second attempt: fails with a non-overload connection error.
    // numRetriesDueToOverloadAttempted incremented to 1 — this is the first retry after overload.
    // AndSucceeded stays 0 because no command success has occurred yet.
    ASSERT_TRUE(retryStrategy.recordFailureAndEvaluateShouldRetry(
        connectionError, firstShardHostAndPort, {}, boost::none));

    ASSERT_EQ(stats.numOperationsAttempted.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOverloadErrorsReceived.loadRelaxed(), 1);
    ASSERT_EQ(stats.numRetriesDueToOverloadAttempted.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverload.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.loadRelaxed(), 0);

    // Third attempt: fails with SystemOverloadedError again.
    // numRetriesDueToOverloadAttempted stays at 1 because the previous attempt was not an overload.
    // numOperationsRetriedAtLeastOnceDueToOverload stays at 1 — counted at most once per operation.
    ASSERT_TRUE(retryStrategy.recordFailureAndEvaluateShouldRetry(
        overloadError, firstShardHostAndPort, errorLabelsSystemOverloaded, boost::none));

    ASSERT_EQ(stats.numOperationsAttempted.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOverloadErrorsReceived.loadRelaxed(), 2);
    ASSERT_EQ(stats.numRetriesDueToOverloadAttempted.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverload.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.loadRelaxed(), 0);

    // Fourth attempt: succeeds.
    // numRetriesDueToOverloadAttempted increments to 2 because the previous attempt was an
    // overload. AndSucceeded increments to 1 now that the operation has succeeded — counted once.
    retryStrategy.recordSuccess(firstShardHostAndPort);

    ASSERT_EQ(stats.numOperationsAttempted.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOverloadErrorsReceived.loadRelaxed(), 2);
    ASSERT_EQ(stats.numRetriesDueToOverloadAttempted.loadRelaxed(), 2);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverload.loadRelaxed(), 1);
    ASSERT_EQ(stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.loadRelaxed(), 1);
}

TEST_F(ShardRemoteTest, RunCommandResponseErrorOverloaded) {
    auto future =
        launchAsync([&] { runDummyCommandOnShard(kConfigShard, Shard::RetryPolicy::kIdempotent); });

    runExhaustiveRetryBackoffTest([](const executor::RemoteCommandRequest&) {
        return createErrorSystemOverloaded(kSystemOverloadedErrorCode);
    });

    ASSERT_THROWS_CODE(future.default_timed_get(), DBException, kSystemOverloadedErrorCode);
}

TEST_F(ShardRemoteTest, RunCommandHonorsServerBaseBackoffMS) {
    constexpr auto kBaseBackoffMS = Milliseconds{500};

    auto future =
        launchAsync([&] { runDummyCommandOnShard(kConfigShard, Shard::RetryPolicy::kIdempotent); });

    runRetryBackoffTestExpectingExponentialDelay(
        [kBaseBackoffMS](const executor::RemoteCommandRequest&) {
            return createErrorSystemOverloaded(kSystemOverloadedErrorCode, kBaseBackoffMS);
        },
        kBaseBackoffMS);

    ASSERT_THROWS_CODE(future.default_timed_get(), DBException, kSystemOverloadedErrorCode);
}

TEST_F(ShardRemoteTest, RunCommandResponseErrorOverloadedWithDeadline) {
    auto _ = Interruptible::DeadlineGuard{*operationContext(),
                                          clockSource()->now() + Milliseconds{200},
                                          ErrorCodes::ExceededTimeLimit};

    auto future =
        launchAsync([&] { runDummyCommandOnShard(kConfigShard, Shard::RetryPolicy::kIdempotent); });

    ASSERT_THROWS_CODE((runExhaustiveRetryBackoffTest([](const executor::RemoteCommandRequest&) {
                           return createErrorSystemOverloaded(kSystemOverloadedErrorCode);
                       })),
                       DBException,
                       ErrorCodes::ExceededTimeLimit);

    ASSERT_THROWS_CODE(future.default_timed_get(), DBException, ErrorCodes::ExceededTimeLimit);
}

TEST_F(ShardRemoteTest, RunExhaustiveCursorCommandErrorOverloadedRetry) {
    auto future = launchAsync([&] {
        auto shard =
            unittest::assertGet(shardRegistry()->getShard(operationContext(), kConfigShard));
        auto result = uassertStatusOK(shard->runExhaustiveCursorCommand(
            operationContext(),
            ReadPreferenceSetting{ReadPreference::PrimaryOnly},
            DatabaseName::createDatabaseName_forTest(boost::none, "unusedDb"),
            BSON("unused" << "cmd"),
            Minutes{1}));
    });

    runExhaustiveRetryBackoffTest([](const executor::RemoteCommandRequest&) {
        return createErrorSystemOverloaded(kSystemOverloadedErrorCode);
    });

    ASSERT_THROWS_CODE(future.default_timed_get(), DBException, kSystemOverloadedErrorCode);
}

TEST_F(ShardRemoteTest, RunExhaustiveCursorCommandHonorsServerBaseBackoffMS) {
    constexpr auto kBaseBackoffMS = Milliseconds{500};

    auto future = launchAsync([&] {
        auto shard =
            unittest::assertGet(shardRegistry()->getShard(operationContext(), kConfigShard));
        auto result = uassertStatusOK(shard->runExhaustiveCursorCommand(
            operationContext(),
            ReadPreferenceSetting{ReadPreference::PrimaryOnly},
            DatabaseName::createDatabaseName_forTest(boost::none, "unusedDb"),
            BSON("unused" << "cmd"),
            Minutes{1}));
    });

    runRetryBackoffTestExpectingExponentialDelay(
        [kBaseBackoffMS](const executor::RemoteCommandRequest&) {
            return createErrorSystemOverloaded(kSystemOverloadedErrorCode, kBaseBackoffMS);
        },
        kBaseBackoffMS);

    ASSERT_THROWS_CODE(future.default_timed_get(), DBException, kSystemOverloadedErrorCode);
}

TEST_F(ShardRemoteTest, RunAggregationWithResultErrorOverloadedRetry) {
    auto future = launchAsync([&] {
        auto shard =
            unittest::assertGet(shardRegistry()->getShard(operationContext(), kConfigShard));
        auto result = uassertStatusOK(shard->runAggregationWithResult(
            operationContext(),
            AggregateCommandRequest(NamespaceString::createNamespaceString_forTest(kNamespaceName),
                                    std::vector<mongo::BSONObj>()),
            Shard::RetryPolicy::kIdempotent));
    });

    runExhaustiveRetryBackoffTest([](const executor::RemoteCommandRequest&) {
        return createErrorSystemOverloaded(kSystemOverloadedErrorCode);
    });

    ASSERT_THROWS_CODE(future.default_timed_get(), DBException, kSystemOverloadedErrorCode);
}

TEST_F(ShardRemoteTest, RunAggregationHonorsServerBaseBackoffMS) {
    constexpr auto kBaseBackoffMS = Milliseconds{500};

    auto future = launchAsync([&] {
        auto shard =
            unittest::assertGet(shardRegistry()->getShard(operationContext(), kConfigShard));
        auto result = uassertStatusOK(shard->runAggregationWithResult(
            operationContext(),
            AggregateCommandRequest(NamespaceString::createNamespaceString_forTest(kNamespaceName),
                                    std::vector<mongo::BSONObj>()),
            Shard::RetryPolicy::kIdempotent));
    });


    runRetryBackoffTestExpectingExponentialDelay(
        [kBaseBackoffMS](const executor::RemoteCommandRequest&) {
            return createErrorSystemOverloaded(kSystemOverloadedErrorCode, kBaseBackoffMS);
        },
        kBaseBackoffMS);

    ASSERT_THROWS_CODE(future.default_timed_get(), DBException, kSystemOverloadedErrorCode);
}

class ShardRemoteAggregationBatchInfoTest : public ShardRemoteTest {
protected:
    Shard::AggregationBatchInfo runAggregationAndGetBatchInfo(
        const BSONObj& cursorBatch, boost::optional<Timestamp> operationTime) {
        auto future = launchAsync([&] {
            auto shard =
                unittest::assertGet(shardRegistry()->getShard(operationContext(), kConfigShard));
            Shard::AggregationBatchInfo batchInfo;
            uassertStatusOK(shard->runAggregation(
                operationContext(),
                AggregateCommandRequest(
                    NamespaceString::createNamespaceString_forTest(kNamespaceName),
                    std::vector<BSONObj>()),
                Shard::RetryPolicy::kIdempotent,
                [&](const std::vector<BSONObj>&, const Shard::AggregationBatchInfo& info) {
                    batchInfo = info;
                    return true;
                },
                [](const Status&) {}));
            return batchInfo;
        });

        onCommand([&](const executor::RemoteCommandRequest&) {
            BSONObjBuilder response;
            response.append("cursor", cursorBatch);
            if (operationTime) {
                response.append("operationTime", *operationTime);
            }
            response.append("ok", 1);
            return response.obj();
        });

        return future.default_timed_get();
    }
};

TEST_F(ShardRemoteAggregationBatchInfoTest, EmptyBatchReportsResumeTokenAndOperationTime) {
    const auto resumeToken = BSON("ts" << Timestamp(10, 1));
    const auto operationTime = Timestamp(12, 3);

    auto info = runAggregationAndGetBatchInfo(
        BSON("firstBatch" << BSONArray() << "id" << 0LL << "ns" << kNamespaceName
                          << "postBatchResumeToken" << resumeToken),
        operationTime);

    ASSERT_BSONOBJ_EQ(resumeToken, *info.postBatchResumeToken);
    ASSERT_EQ(operationTime, *info.operationTime);
}

TEST_F(ShardRemoteAggregationBatchInfoTest, NonEmptyBatchOmitsResumeToken) {
    const auto operationTime = Timestamp(12, 3);

    auto info = runAggregationAndGetBatchInfo(
        BSON("firstBatch" << BSON_ARRAY(BSON("_id" << 1)) << "id" << 0LL << "ns" << kNamespaceName
                          << "postBatchResumeToken" << BSON("ts" << Timestamp(10, 1))),
        operationTime);

    ASSERT_FALSE(info.postBatchResumeToken);
    ASSERT_EQ(operationTime, *info.operationTime);
}

TEST_F(ShardRemoteAggregationBatchInfoTest, MissingOperationTimeIsNone) {
    auto info = runAggregationAndGetBatchInfo(
        BSON("firstBatch" << BSONArray() << "id" << 0LL << "ns" << kNamespaceName), boost::none);

    ASSERT_FALSE(info.operationTime);
}

TEST_F(ShardRemoteTest, RunExhaustiveCursorCommandErrorOverloadedRetryTimeLimited) {
    constexpr auto shortButSignificantDeadline = Milliseconds{200};
    auto _ = Interruptible::DeadlineGuard{*operationContext(),
                                          clockSource()->now() + shortButSignificantDeadline,
                                          ErrorCodes::ExceededTimeLimit};

    auto future = launchAsync([&] {
        auto shard =
            unittest::assertGet(shardRegistry()->getShard(operationContext(), kConfigShard));
        auto result = uassertStatusOK(shard->runExhaustiveCursorCommand(
            operationContext(),
            ReadPreferenceSetting{ReadPreference::PrimaryOnly},
            DatabaseName::createDatabaseName_forTest(boost::none, "unusedDb"),
            BSON("unused" << "cmd"),
            Minutes{1}));
    });

    ASSERT_THROWS_CODE((runExhaustiveRetryBackoffTest([](const executor::RemoteCommandRequest&) {
                           return createErrorSystemOverloaded(kSystemOverloadedErrorCode);
                       })),
                       DBException,
                       ErrorCodes::ExceededTimeLimit);

    ASSERT_THROWS_CODE(future.default_timed_get(), DBException, ErrorCodes::ExceededTimeLimit);
}

TEST_F(ShardRemoteTest, RunCommandResponseIndefiniteErrorOverloaded) {
    auto future = launchAsync([&] {
        auto shard =
            unittest::assertGet(shardRegistry()->getShard(operationContext(), kConfigShard));
        auto result = uassertStatusOK(shard->runCommandWithIndefiniteRetries(
            operationContext(),
            ReadPreferenceSetting{ReadPreference::PrimaryOnly},
            DatabaseName::createDatabaseName_forTest(boost::none, "unusedDb"),
            BSON("unused" << "cmd"),
            Shard::RetryPolicy::kIdempotent));
        uassertStatusOK(result.commandStatus);
    });

    for (int i = 0; i < kMaxCommandExecutions * 4; ++i) {
        onCommand([](const executor::RemoteCommandRequest&) {
            return createErrorSystemOverloaded(kSystemOverloadedErrorCode);
        });

        ASSERT_GT(advanceUntilReadyRequest(), Milliseconds{0});
    }

    onCommand([](const executor::RemoteCommandRequest&) {
        return Status{ErrorCodes::CommandFailed, "command failed"};
    });

    ASSERT_THROWS_CODE(future.default_timed_get(), DBException, ErrorCodes::CommandFailed);
}

TEST_F(ShardRemoteTest, TargeterMarksHostAsDownWhenConfigShuttingDown) {
    ASSERT_EQ(0UL, configTargeter()->getAndClearMarkedDownHosts().size());
    auto future = launchAsync([&] { runDummyCommandOnShard(kConfigShard); });

    auto error = Status(ErrorCodes::InterruptedAtShutdown, "Interrupted at shutdown");
    onCommand([&](const executor::RemoteCommandRequest& request) { return error; });

    ASSERT_THROWS_CODE(future.default_timed_get(), DBException, ErrorCodes::InterruptedAtShutdown);
    ASSERT_EQ(1UL, configTargeter()->getAndClearMarkedDownHosts().size());
}

TEST_F(ShardRemoteTest, FindOnConfigFromShardRespectsDefaultConfigCommandTimeout) {
    serverGlobalParams.clusterRole = ClusterRole::ShardServer;
    // Set the timeout for config commands to 1 second.
    auto timeoutMs = 1000;
    unittest::ServerParameterGuard configCommandTimeout{"defaultConfigCommandTimeoutMS", timeoutMs};

    auto kConfigShard = ShardId("config");
    auto shard = unittest::assertGet(shardRegistry()->getShard(operationContext(), kConfigShard));
    auto future = launchAsync([&] {
        uassertStatusOK(shard->exhaustiveFindOnConfig(
            operationContext(),
            ReadPreferenceSetting{ReadPreference::PrimaryOnly},
            repl::ReadConcernArgs::kMajority,
            NamespaceString::createNamespaceString_forTest("admin.bar"),
            {},
            {},
            {}));
    });

    // Assert that maxTimeMS is set to defaultConfigCommandTimeoutMS. We don't actually care about
    // the response here, so use a dummy error.
    auto error = Status(ErrorCodes::CommandFailed, "Dummy error");
    onCommand([&](const executor::RemoteCommandRequest& request) {
        ASSERT(request.cmdObj.hasField("maxTimeMS")) << request;
        ASSERT_EQ(request.cmdObj["maxTimeMS"].Long(), timeoutMs);
        return error;
    });

    ASSERT_THROWS_CODE(future.default_timed_get(), DBException, ErrorCodes::CommandFailed);
}

TEST_F(ShardRemoteTest, TimeoutCodeSetToMaxTimeMSExpiredWhenMaxTimeMSSet) {
    auto timeoutMs = 100;

    ASSERT_EQ(0UL, configTargeter()->getAndClearMarkedDownHosts().size());
    auto future = launchAsync(
        [&] { runDummyCommandOnShardWithMaxTimeMS(kConfigShard, Milliseconds(timeoutMs)); });

    // Assert that the timeout on the request is set to timeoutMs and the timeoutCode on the request
    // is set to maxTimeMSExpired. We don't actually care about the response here, so use a dummy
    // error.
    auto error = Status(ErrorCodes::CommandFailed, "Dummy error");
    onCommand([&](const executor::RemoteCommandRequest& request) {
        ASSERT_EQ(request.timeout, Milliseconds(timeoutMs));
        ASSERT(request.timeoutCode);
        ASSERT_EQ(*request.timeoutCode, ErrorCodes::MaxTimeMSExpired);
        return error;
    });

    ASSERT_THROWS_CODE(future.default_timed_get(), DBException, ErrorCodes::CommandFailed);
}

TEST_F(ShardRemoteTest, NetworkTimeoutOverrideRetriesOnNewConfigPrimary) {
    constexpr Milliseconds timeout{100};
    const HostAndPort newPrimary("NewConfigHost", 12345);

    auto future = launchAsync([&] {
        runDummyCommandOnShardWithMaxTimeMS(kConfigShard,
                                            timeout,
                                            Shard::RetryPolicy::kIdempotent,
                                            Shard::TimeoutPolicy::kNetworkTimeout);
    });

    onCommand([&](const executor::RemoteCommandRequest& request) {
        ASSERT_EQ(request.target, kTestConfigShardHost);
        ASSERT_EQ(request.timeout, timeout);
        ASSERT(request.timeoutCode);
        ASSERT_EQ(*request.timeoutCode, ErrorCodes::NetworkTimeout);
        configTargeter()->setFindHostReturnValue(newPrimary);
        return Status(*request.timeoutCode, "Timed out waiting for the old config primary");
    });
    onCommand([&](const executor::RemoteCommandRequest& request) {
        ASSERT_EQ(request.target, newPrimary);
        ASSERT_EQ(request.timeout, timeout);
        return BSON("ok" << 1);
    });

    future.default_timed_get();
}

TEST_F(ShardRemoteTest, TimeoutCodeUnsetWhenMaxTimeMSNotSet) {
    ASSERT_EQ(0UL, configTargeter()->getAndClearMarkedDownHosts().size());
    auto future = launchAsync([&] { runDummyCommandOnShard(kConfigShard); });

    // Assert that the timeout on the request is set to kNoTimeout, and the timeoutCode on the
    // request is not set. We don't actually care about the response here, so use a dummy error.
    auto error = Status(ErrorCodes::CommandFailed, "Dummy error");
    onCommand([&](const executor::RemoteCommandRequest& request) {
        ASSERT_EQ(request.timeout, executor::RemoteCommandRequest::kNoTimeout);
        ASSERT(!request.timeoutCode);
        return error;
    });

    ASSERT_THROWS_CODE(future.default_timed_get(), DBException, ErrorCodes::CommandFailed);
}

TEST_F(ShardRetryabilityTest, RetryableErrorRemoteNoRetry) {
    ASSERT_FALSE(_shard->remoteIsRetriableError(
        Status{ErrorCodes::CommandFailed, "error"}, {}, Shard::RetryPolicy::kNoRetry));

    ASSERT_FALSE(_shard->remoteIsRetriableError(
        Status{ErrorCodes::WriteConcernTimeout, "error"}, {}, Shard::RetryPolicy::kNoRetry));

    ASSERT_FALSE(_shard->remoteIsRetriableError(Status{ErrorCodes::CommandFailed, "error"},
                                                retryableErrorLabel,
                                                Shard::RetryPolicy::kNoRetry));

    ASSERT_FALSE(_shard->remoteIsRetriableError(Status{ErrorCodes::WriteConcernTimeout, "error"},
                                                retryableWriteLabel,
                                                Shard::RetryPolicy::kNoRetry));
}

TEST_F(ShardRetryabilityTest, RetryableErrorRemoteIdempotent) {
    ASSERT(_shard->remoteIsRetriableError(Status{ErrorCodes::CommandFailed, "error"},
                                          retryableErrorLabel,
                                          Shard::RetryPolicy::kIdempotent));

    ASSERT(_shard->remoteIsRetriableError(Status{ErrorCodes::CommandFailed, "error"},
                                          retryableWriteLabel,
                                          Shard::RetryPolicy::kIdempotent));

    ASSERT(_shard->remoteIsRetriableError(Status{ErrorCodes::WriteConcernTimeout, "error"},
                                          retryableWriteLabel,
                                          Shard::RetryPolicy::kIdempotent));

    ASSERT_FALSE(_shard->remoteIsRetriableError(
        Status{ErrorCodes::CommandFailed, "error"}, {}, Shard::RetryPolicy::kIdempotent));

    ASSERT_FALSE(_shard->remoteIsRetriableError(
        Status{ErrorCodes::WriteConcernTimeout, "error"}, {}, Shard::RetryPolicy::kIdempotent));

    ASSERT(_shard->remoteIsRetriableError(
        Status{ErrorCodes::BalancerInterrupted, "error"}, {}, Shard::RetryPolicy::kIdempotent));
}

TEST_F(ShardRetryabilityTest, RetryableErrorRemoteIdempotentOrCursorInvalidated) {
    ASSERT(_shard->remoteIsRetriableError(Status{ErrorCodes::CommandFailed, "error"},
                                          retryableErrorLabel,
                                          Shard::RetryPolicy::kIdempotentOrCursorInvalidated));

    ASSERT(_shard->remoteIsRetriableError(Status{ErrorCodes::WriteConcernTimeout, "error"},
                                          retryableWriteLabel,
                                          Shard::RetryPolicy::kIdempotentOrCursorInvalidated));

    ASSERT_FALSE(
        _shard->remoteIsRetriableError(Status{ErrorCodes::CommandFailed, "error"},
                                       {},
                                       Shard::RetryPolicy::kIdempotentOrCursorInvalidated));

    ASSERT_FALSE(
        _shard->remoteIsRetriableError(Status{ErrorCodes::WriteConcernTimeout, "error"},
                                       {},
                                       Shard::RetryPolicy::kIdempotentOrCursorInvalidated));

    ASSERT(_shard->remoteIsRetriableError(Status{ErrorCodes::CursorNotFound, "error"},
                                          {},
                                          Shard::RetryPolicy::kIdempotentOrCursorInvalidated));

    ASSERT(_shard->remoteIsRetriableError(Status{ErrorCodes::BalancerInterrupted, "error"},
                                          {},
                                          Shard::RetryPolicy::kIdempotentOrCursorInvalidated));
}

TEST_F(ShardRetryabilityTest, RetryableErrorRemoteNotIdempotent) {
    ASSERT_FALSE(_shard->remoteIsRetriableError(
        Status{ErrorCodes::CommandFailed, "error"}, {}, Shard::RetryPolicy::kNotIdempotent));

    ASSERT(_shard->remoteIsRetriableError(Status{ErrorCodes::CommandFailed, "error"},
                                          retryableErrorLabel,
                                          Shard::RetryPolicy::kNotIdempotent));

    ASSERT_FALSE(_shard->remoteIsRetriableError(Status{ErrorCodes::CommandFailed, "error"},
                                                retryableWriteLabel,
                                                Shard::RetryPolicy::kNotIdempotent));

    ASSERT(_shard->remoteIsRetriableError(
        Status{ErrorCodes::PrimarySteppedDown, "error"}, {}, Shard::RetryPolicy::kNotIdempotent));
}

TEST_F(ShardRetryabilityTest, RetryableErrorRemoteStrictlyNotIdempotent) {
    ASSERT_FALSE(_shard->remoteIsRetriableError(Status{ErrorCodes::CommandFailed, "error"},
                                                {},
                                                Shard::RetryPolicy::kStrictlyNotIdempotent));

    ASSERT(_shard->remoteIsRetriableError(Status{ErrorCodes::CommandFailed, "error"},
                                          retryableErrorLabel,
                                          Shard::RetryPolicy::kStrictlyNotIdempotent));

    ASSERT_FALSE(_shard->remoteIsRetriableError(Status{ErrorCodes::CommandFailed, "error"},
                                                retryableWriteLabel,
                                                Shard::RetryPolicy::kStrictlyNotIdempotent));

    ASSERT_FALSE(_shard->remoteIsRetriableError(Status{ErrorCodes::PrimarySteppedDown, "error"},
                                                {},
                                                Shard::RetryPolicy::kStrictlyNotIdempotent));
}

TEST_F(ShardRetryabilityTest, RetryableErrorLocalNoRetry) {
    ASSERT_FALSE(_shard->localIsRetriableError(
        Status{ErrorCodes::CommandFailed, "error"}, {}, Shard::RetryPolicy::kNoRetry));

    ASSERT_FALSE(_shard->localIsRetriableError(
        Status{ErrorCodes::WriteConcernTimeout, "error"}, {}, Shard::RetryPolicy::kNoRetry));

    ASSERT_FALSE(_shard->localIsRetriableError(Status{ErrorCodes::CommandFailed, "error"},
                                               retryableErrorLabel,
                                               Shard::RetryPolicy::kNoRetry));

    ASSERT_FALSE(_shard->localIsRetriableError(Status{ErrorCodes::WriteConcernTimeout, "error"},
                                               retryableWriteLabel,
                                               Shard::RetryPolicy::kNoRetry));
}

TEST_F(ShardRetryabilityTest, RetryableErrorLocalIdempotent) {
    ASSERT(_shard->localIsRetriableError(Status{ErrorCodes::CommandFailed, "error"},
                                         retryableErrorLabel,
                                         Shard::RetryPolicy::kIdempotent));

    ASSERT(_shard->localIsRetriableError(Status{ErrorCodes::WriteConcernTimeout, "error"},
                                         retryableWriteLabel,
                                         Shard::RetryPolicy::kIdempotent));

    ASSERT(_shard->localIsRetriableError(Status{ErrorCodes::CommandFailed, "error"},
                                         retryableWriteLabel,
                                         Shard::RetryPolicy::kIdempotent));

    ASSERT_FALSE(_shard->localIsRetriableError(
        Status{ErrorCodes::CommandFailed, "error"}, {}, Shard::RetryPolicy::kIdempotent));

    ASSERT(_shard->localIsRetriableError(
        Status{ErrorCodes::WriteConcernTimeout, "error"}, {}, Shard::RetryPolicy::kIdempotent));
}

TEST_F(ShardRetryabilityTest, RetryableErrorLocalIdempotentOrCursorInvalidated) {
    ASSERT(_shard->localIsRetriableError(Status{ErrorCodes::CommandFailed, "error"},
                                         retryableErrorLabel,
                                         Shard::RetryPolicy::kIdempotentOrCursorInvalidated));

    ASSERT(_shard->localIsRetriableError(Status{ErrorCodes::WriteConcernTimeout, "error"},
                                         retryableWriteLabel,
                                         Shard::RetryPolicy::kIdempotentOrCursorInvalidated));

    ASSERT_FALSE(_shard->localIsRetriableError(Status{ErrorCodes::CommandFailed, "error"},
                                               {},
                                               Shard::RetryPolicy::kIdempotentOrCursorInvalidated));

    ASSERT(_shard->localIsRetriableError(Status{ErrorCodes::WriteConcernTimeout, "error"},
                                         {},
                                         Shard::RetryPolicy::kIdempotentOrCursorInvalidated));

    ASSERT(_shard->localIsRetriableError(Status{ErrorCodes::CursorNotFound, "error"},
                                         {},
                                         Shard::RetryPolicy::kIdempotentOrCursorInvalidated));
}

TEST_F(ShardRetryabilityTest, RetryableErrorLocalNotIdempotent) {
    ASSERT_FALSE(_shard->localIsRetriableError(
        Status{ErrorCodes::CommandFailed, "error"}, {}, Shard::RetryPolicy::kNotIdempotent));

    ASSERT_FALSE(_shard->localIsRetriableError(Status{ErrorCodes::CommandFailed, "error"},
                                               retryableWriteLabel,
                                               Shard::RetryPolicy::kNotIdempotent));

    ASSERT(_shard->localIsRetriableError(Status{ErrorCodes::CommandFailed, "error"},
                                         retryableErrorLabel,
                                         Shard::RetryPolicy::kNotIdempotent));

    ASSERT_FALSE(_shard->localIsRetriableError(
        Status{ErrorCodes::PrimarySteppedDown, "error"}, {}, Shard::RetryPolicy::kNotIdempotent));
}

TEST_F(ShardRetryabilityTest, RetryableErrorLocalStrictlyNotIdempotent) {
    ASSERT_FALSE(_shard->localIsRetriableError(Status{ErrorCodes::CommandFailed, "error"},
                                               {},
                                               Shard::RetryPolicy::kStrictlyNotIdempotent));

    ASSERT_FALSE(_shard->localIsRetriableError(Status{ErrorCodes::CommandFailed, "error"},
                                               retryableWriteLabel,
                                               Shard::RetryPolicy::kStrictlyNotIdempotent));

    ASSERT(_shard->localIsRetriableError(Status{ErrorCodes::CommandFailed, "error"},
                                         retryableErrorLabel,
                                         Shard::RetryPolicy::kStrictlyNotIdempotent));

    ASSERT_FALSE(_shard->localIsRetriableError(Status{ErrorCodes::PrimarySteppedDown, "error"},
                                               {},
                                               Shard::RetryPolicy::kStrictlyNotIdempotent));
}

}  // namespace
}  // namespace mongo
