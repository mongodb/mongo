// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/client/async_client.h"
#include "mongo/db/commands/kill_operations_gen.h"
#include "mongo/db/database_name.h"
#include "mongo/db/query/client_cursor/cursor_response_gen.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/query/getmore_command_gen.h"
#include "mongo/db/query/write_ops/write_ops_gen.h"
#include "mongo/db/service_context.h"
#include "mongo/executor/async_client_factory.h"
#include "mongo/executor/connection_pool.h"
#include "mongo/executor/connection_pool_stats.h"
#include "mongo/executor/connection_pool_tl.h"
#include "mongo/executor/executor_integration_test_connection_stats.h"
#include "mongo/executor/exhaust_response_reader_tl.h"
#include "mongo/executor/pooled_async_client_factory.h"
#include "mongo/executor/remote_command_request.h"
#include "mongo/idl/generic_argument_gen.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/logv2/log.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/rpc/get_status_from_command_result.h"
#include "mongo/rpc/topology_version_gen.h"
#include "mongo/transport/grpc_connection_stats_gen.h"
#include "mongo/transport/transport_layer.h"
#include "mongo/transport/transport_layer_manager.h"
#include "mongo/unittest/integration_test.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/duration.h"
#include "mongo/util/time_support.h"

#include <memory>

#ifdef MONGO_CONFIG_GRPC
#include "mongo/transport/grpc/async_client_factory.h"
#endif

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest

namespace mongo::executor {
namespace {

using namespace std::literals::string_view_literals;

class ExhaustResponseReaderIntegrationFixture : public unittest::Test {
public:
    void setUp() override {
        const auto instanceName = "ExhaustResponseReader";
        auto connectionString = unittest::getFixtureConnectionString();
        auto server = connectionString.getServers().front();

        auto sc = getGlobalServiceContext();
        auto tl = sc->getTransportLayerManager()->getDefaultEgressLayer();
        _reactor = tl->getReactor(transport::TransportLayer::kNewReactor);
        _reactorThread = stdx::thread([&] {
            _reactor->run();
            _reactor->drain();
        });

        if (!unittest::shouldUseGRPCEgress()) {
            ConnectionPool::Options connPoolOptions;
            connPoolOptions.minConnections = 0;
            _pool =
                std::make_shared<PooledAsyncClientFactory>(instanceName, connPoolOptions, nullptr);
        } else {
#ifdef MONGO_CONFIG_GRPC
            _pool = std::make_shared<transport::grpc::GRPCAsyncClientFactory>(instanceName);
#else
            MONGO_UNREACHABLE;
#endif
        }
        _pool->startup(sc, tl, _reactor);
    }

    void tearDown() override {
        _pool->shutdown();
        _reactor->stop();
        _reactorThread.join();
    }

    RemoteCommandResponse assertOK(StatusWith<RemoteCommandResponse> swResp) {
        ASSERT_OK(swResp);
        ASSERT_OK(swResp.getValue().status);
        ASSERT_OK(getStatusFromCommandResult(swResp.getValue().data));
        return swResp.getValue();
    }

    HostAndPort getServer() {
        return unittest::getFixtureConnectionString().getServers().front();
    }

    std::shared_ptr<AsyncClientFactory::AsyncClientHandle> getConnection() {
        return _pool->get(getServer(), transport::ConnectSSLMode::kGlobalSSLMode, Seconds(30))
            .get();
    }

    AsyncClientFactory& getPool() {
        return *_pool;
    }

    AsyncDBClient* getClient(const ConnectionPool::ConnectionHandle& conn) {
        return checked_cast<connection_pool_tl::TLConnection*>(conn.get())->client();
    }

    RemoteCommandRequest makeTestRequest(DatabaseName dbName,
                                         BSONObj cmdObj,
                                         boost::optional<UUID> clientOperationKey = boost::none,
                                         Milliseconds timeout = RemoteCommandRequest::kNoTimeout) {
        if (clientOperationKey) {
            cmdObj = cmdObj.addField(
                BSON(GenericArguments::kClientOperationKeyFieldName << *clientOperationKey)
                    .firstElement());
        }

        return RemoteCommandRequest(getServer(),
                                    std::move(dbName),
                                    std::move(cmdObj),
                                    BSONObj(),
                                    nullptr,
                                    timeout,
                                    {},
                                    clientOperationKey);
    }

    RemoteCommandRequest makeExhaustHello(Milliseconds maxAwaitTime,
                                          boost::optional<UUID> clientOperationKey = boost::none) {
        auto helloCmd =
            BSON("hello" << 1 << "maxAwaitTimeMS" << maxAwaitTime.count() << "topologyVersion"
                         << TopologyVersion(OID::max(), 0).toBSON());
        return makeTestRequest(DatabaseName::kAdmin, std::move(helloCmd), clientOperationKey);
    }

    std::shared_ptr<transport::Reactor> getReactor() {
        return _reactor;
    }

    RemoteCommandResponse assertReadOK(NetworkInterface::ExhaustResponseReader& rdr) {
        auto resp = rdr.next().get();
        LOGV2(9311390, "Received exhaust response", "response"_attr = resp.toString());
        return assertOK(resp);
    }

private:
    std::shared_ptr<AsyncClientFactory> _pool;
    stdx::thread _reactorThread;
    std::shared_ptr<transport::Reactor> _reactor;
};

TEST_F(ExhaustResponseReaderIntegrationFixture, CompletedReadsDoNotAccumulateCancellationState) {
    CancellationSource cancelSource;
    auto conn = getConnection();
    auto& client = conn->getClient();
    auto request = makeExhaustHello(Milliseconds(25));
    auto rdr = std::make_shared<ExhaustResponseReaderTL>(
        request,
        assertOK(client.beginExhaustCommandRequest(request).getNoThrow()),
        std::move(conn),
        nullptr,
        getReactor(),
        cancelSource.token());

    const auto initialCallbacks = rdr->getNumCancellationCallbacks_forTest();
    for (int i = 0; i < 4; ++i) {
        ASSERT_TRUE(assertReadOK(*rdr).moreToCome);
        // Reading responses does not add callbacks to the cancellation source.
        ASSERT_EQ(rdr->getNumCancellationCallbacks_forTest(), initialCallbacks)
            << "Cancellation state accumulated after exhaust read " << i;
    }

    cancelSource.cancel();
    ASSERT_EQ(rdr->next().get().status, ErrorCodes::CallbackCanceled);
}

TEST_F(ExhaustResponseReaderIntegrationFixture, ReceiveMultipleResponses) {
    otel::metrics::OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        GTEST_SKIP() << "Requires OTel metrics";
    }
    CancellationSource cancelSource;

    auto conn = getConnection();
    auto& client = conn->getClient();

    auto request = makeExhaustHello(Milliseconds(150));
    auto rdr = std::make_shared<ExhaustResponseReaderTL>(
        request,
        assertOK(client.beginExhaustCommandRequest(request).getNoThrow()),
        std::move(conn),
        nullptr,
        getReactor(),
        cancelSource.token());

    // The first next() returns the already-received initial reply and records no
    // exhaust_continuation observation, so take the baseline after the first continuation read.
    ASSERT_TRUE(assertReadOK(*rdr).moreToCome);
    ASSERT_TRUE(assertReadOK(*rdr).moreToCome);
    const auto before =
        capturer.readInt64Histogram(otel::metrics::MetricNames::kNetworkRpcLocalLatency,
                                    std::tuple{"exhaust_continuation"sv, "async"sv});

    ASSERT_TRUE(assertReadOK(*rdr).moreToCome);
    ASSERT_TRUE(assertReadOK(*rdr).moreToCome);

    const auto after =
        capturer.readInt64Histogram(otel::metrics::MetricNames::kNetworkRpcLocalLatency,
                                    std::tuple{"exhaust_continuation"sv, "async"sv});
    ASSERT_EQ(after.count, before.count + 2);

    cancelSource.cancel();

    ASSERT_EQ(rdr->next().get().status, ErrorCodes::CallbackCanceled);
    ASSERT_EQ(rdr->next().get().status, ErrorCodes::ExhaustCommandFinished);

    rdr.reset();
    assertConnectionStatsSoon(
        getPool(),
        getServer(),
        [](const ConnectionStatsPer& stats) {
            return stats.inUse + stats.available + stats.leased == 0;
        },
        [&](const GRPCConnectionStats& stats) {
            return stats.getTotalInUseStreams() + stats.getTotalLeasedStreams() == 0;
        },
        "ReceiveMultipleResponses test timed out while waiting for connection count to drop to 0.");
}

TEST_F(ExhaustResponseReaderIntegrationFixture, CancelBeforeReaderConstruction) {
    CancellationSource cancelSource;
    auto conn = getConnection();
    auto& client = conn->getClient();
    auto request = makeExhaustHello(Milliseconds(100));
    auto initialResponse = assertOK(client.beginExhaustCommandRequest(request).getNoThrow());

    cancelSource.cancel();
    auto rdr = std::make_shared<ExhaustResponseReaderTL>(request,
                                                         std::move(initialResponse),
                                                         std::move(conn),
                                                         nullptr,
                                                         getReactor(),
                                                         cancelSource.token());

    // Cancellation does not discard the response that has already been received.
    ASSERT_TRUE(assertReadOK(*rdr).moreToCome);
    ASSERT_EQ(rdr->next().get().status, ErrorCodes::CallbackCanceled);
    ASSERT_EQ(rdr->next().get().status, ErrorCodes::ExhaustCommandFinished);
}

TEST_F(ExhaustResponseReaderIntegrationFixture, CancelRead) {
    CancellationSource cancelSource;

    auto conn = getConnection();
    auto& client = conn->getClient();

    // Use longer maxAwaitTimeMS to ensure we start waiting.
    auto request = makeExhaustHello(Seconds(30));
    request.timeout = Seconds(15);

    auto rdr = std::make_shared<ExhaustResponseReaderTL>(
        request,
        assertOK(client.beginExhaustCommandRequest(request).getNoThrow()),
        std::move(conn),
        nullptr,
        getReactor(),
        cancelSource.token());

    // First response is retrieved from the initial command.
    assertReadOK(*rdr);

    // Subsequent responses will come every maxAwaitTimeMS.
    auto respFut = rdr->next();
    cancelSource.cancel();

    // next() always returns an OK future, but the interior status may be non-OK.
    auto cancelled = respFut.get();
    ASSERT_EQ(cancelled.status, ErrorCodes::CallbackCanceled);

    rdr.reset();
    assertConnectionStatsSoon(
        getPool(),
        getServer(),
        [](const ConnectionStatsPer& stats) {
            return stats.inUse + stats.available + stats.leased == 0;
        },
        [&](const GRPCConnectionStats& stats) {
            return stats.getTotalInUseStreams() + stats.getTotalLeasedStreams() == 0;
        },
        "CancelRead test timed out while waiting for connection count to drop to 0.");
}

TEST_F(ExhaustResponseReaderIntegrationFixture, CommandSucceeds) {
    std::vector<BSONObj> documents = {
        BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3), BSON("_id" << 4)};

    const auto nss = NamespaceStringUtil::deserialize(DatabaseName::kMdbTesting, "CommandSucceeds");

    auto conn = getConnection();
    auto& client = conn->getClient();

    assertOK(client.runCommandRequest(makeTestRequest(nss.dbName(), BSON("drop" << nss.coll())))
                 .getNoThrow());

    write_ops::InsertCommandRequest insert(nss);
    insert.setDocuments(documents);
    assertOK(client.runCommandRequest(makeTestRequest(nss.dbName(), insert.toBSON())).getNoThrow());

    FindCommandRequest find(nss);
    find.setSort(BSON("_id" << 1));
    find.setBatchSize(0);
    auto findResp = assertOK(
        client.runCommandRequest(makeTestRequest(nss.dbName(), find.toBSON())).getNoThrow());
    auto cursorReply = CursorInitialReply::parse(findResp.data, IDLParserContext("findReply"));

    GetMoreCommandRequest getMore(cursorReply.getCursor()->getCursorId(), std::string{nss.coll()});
    getMore.setDbName(nss.dbName());
    getMore.setBatchSize(1);
    auto getMoreRequest = makeTestRequest(nss.dbName(), getMore.toBSON());
    auto rdr = std::make_shared<ExhaustResponseReaderTL>(
        getMoreRequest,
        assertOK(client.beginExhaustCommandRequest(getMoreRequest).getNoThrow()),
        std::move(conn),
        nullptr,
        getReactor());

    bool lastBatchHadMoreToCome = true;
    for (size_t i = 0; i < documents.size(); i++) {
        auto& expected = documents[i];

        auto resp = assertReadOK(*rdr);
        auto parsed = CursorGetMoreReply::parse(resp.data, IDLParserContext("CursorGetMoreReply"));
        auto batch = parsed.getCursor().getNextBatch();
        ASSERT_EQ(batch.size(), 1);
        ASSERT_BSONOBJ_EQ(batch[0], expected);

        if (i + 1 < documents.size()) {
            ASSERT(resp.moreToCome);
        } else {
            // Depending on configuration, a query may eagerly check for EOF and close the cursor
            // immediately after returning the last document.
            lastBatchHadMoreToCome = resp.moreToCome;
        }
    }

    if (lastBatchHadMoreToCome) {
        // We should receive a final empty batch confirming the cursor is exhausted.
        auto last = assertReadOK(*rdr);
        auto parsed = CursorGetMoreReply::parse(last.data, IDLParserContext("CursorGetMoreReply"));
        auto batch = parsed.getCursor().getNextBatch();
        ASSERT_EQ(batch.size(), 0);
        ASSERT_FALSE(last.moreToCome);
    }

    auto after = rdr->next().get();
    ASSERT_EQ(after.status, ErrorCodes::ExhaustCommandFinished);
    ASSERT_FALSE(after.moreToCome);

    rdr.reset();

    assertConnectionStatsSoon(
        getPool(),
        getServer(),
        [](const ConnectionStatsPer& stats) {
            // Once command has completed, the connection should be returned to the pool
            return stats.inUse == 0 && stats.available == 1;
        },
        [&](const GRPCConnectionStats& stats) {
            // There should still be one open channel.
            return stats.getTotalInUseStreams() == 0 && stats.getTotalOpenChannels() == 1;
        },
        "CommandSucceeds test timed out while waiting for 0 inUse connections and 1 available/open "
        "connection.");
}

TEST_F(ExhaustResponseReaderIntegrationFixture, RemoteCancel) {
    auto conn = getConnection();
    auto& client = conn->getClient();

    // Use long maxAwaitTimeMS to ensure we start waiting.
    auto clientOperationKey = UUID::gen();
    auto request = makeExhaustHello(Seconds(60), clientOperationKey);
    request.timeout = Seconds(30);
    auto rdr = std::make_shared<ExhaustResponseReaderTL>(
        request,
        assertOK(client.beginExhaustCommandRequest(request).getNoThrow()),
        std::move(conn),
        nullptr,
        getReactor());

    // First response will be available immediately from the initial command.
    assertReadOK(*rdr);

    // The next one will not be received until maxAwaitTimeMS is hit.
    auto respFut = rdr->next();

    LOGV2(9311391,
          "Killing exhaust command remotely",
          "clientOperationKey"_attr = clientOperationKey);
    auto cancelConn = getConnection();
    auto& cancelClient = cancelConn->getClient();
    KillOperationsRequest killOps({clientOperationKey});
    killOps.setDbName(DatabaseName::kAdmin);
    assertOK(cancelClient.runCommandRequest(makeTestRequest(DatabaseName::kAdmin, killOps.toBSON()))
                 .getNoThrow());
    cancelConn->indicateUsed();
    cancelConn->indicateSuccess();
    cancelConn.reset();

    auto resp = respFut.get();
    LOGV2(9311392, "Received response after cancellation", "response"_attr = resp.toString());
    ASSERT_OK(resp.status);
    ASSERT_NOT_OK(getStatusFromCommandResult(resp.data));

    rdr.reset();
    assertConnectionStatsSoon(
        getPool(),
        getServer(),
        [](const ConnectionStatsPer& stats) {
            // connection should be returned to the pool after graceful cancellation
            return stats.inUse == 0 && stats.available == 2;
        },
        [&](const GRPCConnectionStats& stats) {
            // There should still be one open channel.
            return stats.getTotalInUseStreams() == 0 && stats.getTotalOpenChannels() == 1;
        },
        "RemoteCancel test timed out while waiting for 0 inUse connections and the correct number "
        "of available/open connections");
}

TEST_F(ExhaustResponseReaderIntegrationFixture, LocalTimeout) {
    auto conn = getConnection();
    auto& client = conn->getClient();

    // Use a maxAwaitTimeMS longer than the local timeout.
    auto request = makeExhaustHello(Milliseconds(60000));
    request.timeout = Milliseconds(500);

    auto rdr = std::make_shared<ExhaustResponseReaderTL>(
        request,
        assertOK(client.beginExhaustCommandRequest(request).getNoThrow()),
        std::move(conn),
        nullptr,
        getReactor());

    // The initial response wil be available immediately.
    assertReadOK(*rdr);

    // The next one will not be received until maxAwaitTimeMS is hit, so the 500ms local timeout
    // will cancel the operation early.
    auto resp = rdr->next().get();
    ASSERT_EQ(resp.status, ErrorCodes::CallbackCanceled);
    rdr.reset();
    assertConnectionStatsSoon(
        getPool(),
        getServer(),
        [](const ConnectionStatsPer& stats) { return stats.inUse == 0 && stats.available == 0; },
        [&](const GRPCConnectionStats& stats) {
            // There should still be one open channel.
            return stats.getTotalInUseStreams() == 0 && stats.getTotalOpenChannels() == 1;
        },
        "LocalTimeout test timed out while waiting for 0 inUse connections and the correct number "
        "of available/open connections.");
}

}  // namespace
}  // namespace mongo::executor
