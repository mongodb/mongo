// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/s/query/planner/cluster_aggregate.h"

#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/db/auth/privilege.h"
#include "mongo/db/client.h"
#include "mongo/db/dbmessage.h"
#include "mongo/db/feature_flag.h"
#include "mongo/db/incremental_feature_rollout.h"
#include "mongo/db/memory_tracking/operation_memory_usage_tracker.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/aggregation_request_helper.h"
#include "mongo/db/pipeline/change_stream_helpers.h"
#include "mongo/db/query/client_cursor/cursor_id.h"
#include "mongo/db/query/client_cursor/cursor_response.h"
#include "mongo/db/query/util/retry.h"
#include "mongo/db/service_context.h"
#include "mongo/db/sharding_environment/cluster_command_test_fixture.h"
#include "mongo/db/sharding_environment/grid.h"
#include "mongo/executor/remote_command_request.h"
#include "mongo/rpc/factory.h"
#include "mongo/rpc/get_status_from_command_result.h"
#include "mongo/s/query/exec/cluster_cursor_manager.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

#include <boost/move/utility_core.hpp>
#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest

namespace mongo {
namespace {

/**
 * A test-only IFR flag, registered on first use, that a mocked shard can ask the router to disable.
 */
IncrementalRolloutFeatureFlag& testIFRFlag() {
    static IncrementalRolloutFeatureFlag flag{
        "featureFlagClusterAggregateTestIfrRetry", RolloutPhase::inDevelopment, true};
    // The global flag registry does not support re-registration, so register exactly once even
    // though each test's setUp() runs again.
    static std::once_flag registered;
    std::call_once(registered, [] { flag.registerFlag(); });
    return flag;
}

/**
 * Builds the reply a shard sends when it wants the router to disable an IFR flag and re-plan the
 * request: an IFRFlagRetry error whose extra info names the flag.
 */
BSONObj makeIFRFlagRetryResponse(std::string_view disabledFlagName) {
    BSONObjBuilder bob;
    bob.append("ok", 0.0);
    bob.append("code", static_cast<int>(ErrorCodes::IFRFlagRetry));
    bob.append("codeName", ErrorCodes::errorString(ErrorCodes::IFRFlagRetry));
    bob.append("errmsg", "forced IFR flag kickback for testing");
    bob.append("disabledFlagName", disabledFlagName);
    return bob.obj();
}

class ClusterAggregateTest : public ClusterCommandTestFixture {
protected:
    const BSONObj kAggregateCmdTargeted{
        fromjson("{aggregate: 'coll', pipeline: [{$match: {_id: 0}}], explain: false, "
                 "allowDiskUse: false, cursor: {batchSize: 10}, maxTimeMS: 100}")};

    const BSONObj kAggregateCmdScatterGather{
        fromjson("{aggregate: 'coll', pipeline: [], explain: false, allowDiskUse: false, cursor: "
                 "{batchSize: 10}}")};

    // The index of the shard expected to receive the response is used to prevent different shards
    // from returning documents with the same shard key. This is expected to be 0 for queries
    // targeting one shard.
    void expectReturnsSuccess(int shardIndex) override {
        onCommandForPoolExecutor([this, shardIndex](const executor::RemoteCommandRequest& request) {
            ASSERT_EQ(kNss.coll(), request.cmdObj.firstElement().valueStringData());

            std::vector<BSONObj> batch = {BSON("_id" << shardIndex)};
            CursorResponse cursorResponse(kNss, CursorId(0), batch);

            BSONObjBuilder bob;
            const auto cursorResponseObj =
                cursorResponse.toBSON(CursorResponse::ResponseType::InitialResponse);
            bob.appendElementsUnique(cursorResponseObj);
            appendTxnResponseMetadata(bob);
            return bob.obj();
        });
    }

    void expectInspectRequest(int shardIndex, InspectionCallback cb) override {
        onCommandForPoolExecutor([&](const executor::RemoteCommandRequest& request) {
            ASSERT_EQ(kNss.coll(), request.cmdObj.firstElement().valueStringData());

            cb(request);

            std::vector<BSONObj> batch = {BSON("_id" << shardIndex)};
            CursorResponse cursorResponse(kNss, CursorId(0), batch);

            BSONObjBuilder bob;
            const auto cursorResponseObj =
                cursorResponse.toBSON(CursorResponse::ResponseType::InitialResponse);
            bob.appendElementsUnique(cursorResponseObj);
            appendTxnResponseMetadata(bob);
            return bob.obj();
        });
    }

    /**
     * This method should only be used to test early exits from Cluster::runAggregate, before
     * a request is sent to the shards. Otherwise the call would get blocked as no expect* hooks
     * are provided in this method.
     */
    Status testRunAggregateEarlyExit(const BSONObj& inputBson) {
        BSONObjBuilder result;
        auto client = getServiceContext()->getService()->makeClient("ClusterCmdClient");
        auto opCtx = client->makeOperationContext();
        auto request = aggregation_request_helper::parseFromBSONForTests(inputBson);
        if (request.getStatus() != Status::OK()) {
            return request.getStatus();
        }

        auto nss = request.getValue().getNamespace();
        return ClusterAggregate::runAggregate(opCtx.get(),
                                              ClusterAggregate::Namespaces{nss, nss},
                                              request.getValue(),
                                              {request.getValue()},
                                              PrivilegeVector(),
                                              boost::none, /* verbosity */
                                              &result);
    }
};

TEST_F(ClusterAggregateTest, NoErrors) {
    testNoErrors(kAggregateCmdTargeted, kAggregateCmdScatterGather);
}

TEST_F(ClusterAggregateTest, RetryOnSnapshotError) {
    testRetryOnSnapshotError(kAggregateCmdTargeted, kAggregateCmdScatterGather);
}

TEST_F(ClusterAggregateTest, MaxRetriesSnapshotErrors) {
    testMaxRetriesSnapshotErrors(kAggregateCmdTargeted, kAggregateCmdScatterGather);
}

TEST_F(ClusterAggregateTest, AttachesAtClusterTimeForSnapshotReadConcern) {
    testAttachesAtClusterTimeForSnapshotReadConcern(kAggregateCmdTargeted,
                                                    kAggregateCmdScatterGather);
}

TEST_F(ClusterAggregateTest, SnapshotReadConcernWithAfterClusterTime) {
    testSnapshotReadConcernWithAfterClusterTime(kAggregateCmdTargeted, kAggregateCmdScatterGather);
}

TEST_F(ClusterAggregateTest, ShouldFailWhenFromRouterIsTrue) {
    const BSONObj inputBson =
        fromjson("{aggregate: 'coll', pipeline: [], cursor: {}, fromRouter: true, $db: 'test'}");
    const Status& res = testRunAggregateEarlyExit(inputBson);
    ASSERT_EQ(51089, res.code());
}

TEST_F(ClusterAggregateTest, ShouldFailWhenNeedsMergeIstrueAndFromRouterIsFalse) {
    const BSONObj inputBson = fromjson(
        "{aggregate: 'coll', pipeline: [], cursor: {}, needsMerge: true, fromRouter: false, $db: "
        "'test'}");
    const Status& res = testRunAggregateEarlyExit(inputBson);
    ASSERT_EQ(51089, res.code());
}

TEST_F(ClusterAggregateTest, ShouldFailWhenNeedsMergeIstrueAndFromRouterIsTrue) {
    const BSONObj inputBson = fromjson(
        "{aggregate: 'coll', pipeline: [], cursor: {}, needsMerge: true, fromRouter: true, $db: "
        "'test'}");
    const Status& res = testRunAggregateEarlyExit(inputBson);
    ASSERT_EQ(51089, res.code());
}

TEST_F(ClusterAggregateTest, ShouldFailWhenExchengeIsPresent) {
    const BSONObj inputBson = fromjson(
        "{aggregate: 'coll', pipeline: [], cursor: {}, exchange: {policy: 'roundrobin', consumers: "
        "NumberInt(2)}, $db: 'test'}");
    const Status& res = testRunAggregateEarlyExit(inputBson);
    ASSERT_EQ(51028, res.code());
}

TEST_F(ClusterAggregateTest, ShouldFailWhenAllowPartialResultsIsUsedWithWriteStage) {
    const BSONObj inputBson = fromjson(
        "{aggregate: 'coll', pipeline: [{$out: 'out'}], cursor: {}, allowPartialResults: true, "
        "$db: 'test'}");
    const Status& res = testRunAggregateEarlyExit(inputBson);
    ASSERT_EQ(ErrorCodes::InvalidOptions, res.code());
}

TEST_F(ClusterAggregateTest, ShouldFailWhenAllowPartialResultsIsUsedWithChangeStream) {
    const BSONObj inputBson = fromjson(
        "{aggregate: 'coll', pipeline: [{$changeStream: {}}], cursor: {}, allowPartialResults: "
        "true, $db: 'test'}");
    const Status& res = testRunAggregateEarlyExit(inputBson);
    ASSERT_EQ(ErrorCodes::InvalidOptions, res.code());
}

TEST_F(ClusterAggregateTest, ShouldFailWhenAllowPartialResultsIsUsedWithSearch) {
    const BSONObj inputBson = fromjson(
        "{aggregate: 'coll', pipeline: [{$search: {text: {query: 'abc', path: 'a'}}}], cursor: {}, "
        "allowPartialResults: true, $db: 'test'}");
    const Status& res = testRunAggregateEarlyExit(inputBson);
    ASSERT_EQ(ErrorCodes::InvalidOptions, res.code());
}

TEST_F(ClusterAggregateTest, AllowPartialResultsIsNotForwardedToShardAggregateCommand) {
    const BSONObj inputBson = fromjson(
        "{aggregate: 'coll', pipeline: [{$match: {_id: 0}}], explain: false, allowPartialResults: "
        "true, cursor: {batchSize: 10}}");
    runCommandInspectRequests(
        inputBson,
        [](const executor::RemoteCommandRequest& request) {
            ASSERT_FALSE(request.cmdObj.hasField("allowPartialResults"));
        },
        /*isTargeted=*/true);
}

// When a shard asks for an IFR flag to be disabled, the router disables it and re-dispatches the
// user's original request rather than failing the command.
TEST_F(ClusterAggregateTest, RetriesOriginalRequestOnIFRFlagKickback) {
    const auto flagName = testIFRFlag().getName();

    auto future = launchAsync([&] { return runCommand(kAggregateCmdTargeted); });

    // The shard asks for the flag to be disabled instead of answering the aggregate.
    // 'request.cmdObj' is only valid for the duration of the callback, so take an owned copy of the
    // pipeline to compare the retry against.
    BSONObj firstAttemptPipeline;
    onCommandForPoolExecutor([&](const executor::RemoteCommandRequest& request) {
        ASSERT_EQ("aggregate", request.cmdObj.firstElement().fieldNameStringData());
        firstAttemptPipeline = request.cmdObj["pipeline"].wrap().getOwned();
        return makeIFRFlagRetryResponse(flagName);
    });

    // The router has to disable the flag and re-run this same aggregate.
    const std::vector<BSONObj> batch = {BSON("_id" << 0)};
    bool sawRetry = false;
    onCommandForPoolExecutor([&](const executor::RemoteCommandRequest& request) {
        ASSERT_EQ("aggregate", request.cmdObj.firstElement().fieldNameStringData());

        // Assert the flag is disabled in the retry.
        auto ifrCtx = IncrementalFeatureRolloutContext::tryGet(request.opCtx);
        ASSERT(ifrCtx) << "expected an IFR context on the dispatching opCtx";
        ASSERT_FALSE(ifrCtx->getSavedFlagValue(testIFRFlag()));

        ASSERT_BSONOBJ_EQ(firstAttemptPipeline, request.cmdObj["pipeline"].wrap());
        sawRetry = true;

        BSONObjBuilder bob(CursorResponse(kNss, CursorId(0), batch)
                               .toBSON(CursorResponse::ResponseType::InitialResponse));
        appendTxnResponseMetadata(bob);
        return bob.obj();
    });

    auto response = future.default_timed_get();
    ASSERT(sawRetry);

    // The retry's results must reach the client.
    const auto replyBody = OpMsgRequest::parse(response.response).body;
    ASSERT_OK(getStatusFromCommandResult(replyBody));
    const auto firstBatch = replyBody["cursor"].Obj()["firstBatch"].Array();
    ASSERT_EQ(1u, firstBatch.size()) << replyBody;
    ASSERT_BSONOBJ_EQ(BSON("_id" << 0), firstBatch[0].Obj());
}

TEST_F(ClusterAggregateTest, SeedsEndOfTransactionRebuildCountIntoRegisteredCursor) {
    // A small batch leaves the cursor open with buffered documents and exhausted remotes.
    const BSONObj cmdObj = fromjson(
        "{aggregate: 'coll', pipeline: [], explain: false, allowDiskUse: false, "
        "cursor: {batchSize: 1}}");
    auto future = launchAsync([&] { return runCommand(cmdObj); });

    // Stand in for two rebuilds already performed: the router must seed the registered cursor with
    // that count so a later getMore continues the lifetime budget rather than restarting it.
    for (int shard = 0; shard < 2; ++shard) {
        onCommandForPoolExecutor([&](const executor::RemoteCommandRequest& request) {
            change_stream::kEndOfTransactionRebuildState(request.opCtx).rebuildCount = 2;

            std::vector<BSONObj> batch = {BSON("_id" << 0), BSON("_id" << 1), BSON("_id" << 2)};
            BSONObjBuilder bob(CursorResponse(kNss, CursorId(0), batch)
                                   .toBSON(CursorResponse::ResponseType::InitialResponse));
            appendTxnResponseMetadata(bob);
            return bob.obj();
        });
    }

    auto response = future.default_timed_get();
    const auto replyBody = OpMsgRequest::parse(response.response).body;
    ASSERT_OK(getStatusFromCommandResult(replyBody));
    const CursorId cursorId{replyBody["cursor"].Obj()["id"].Long()};
    ASSERT_NE(CursorId(0), cursorId);

    auto client = getServiceContext()->getService()->makeClient("ClusterCmdClient");
    auto opCtx = client->makeOperationContext();
    auto cursorManager = Grid::get(opCtx.get())->getCursorManager();
    auto pinnedCursor =
        unittest::assertGet(cursorManager->checkOutCursorNoAuthCheck(cursorId, opCtx.get()));

    ASSERT_EQ(2, pinnedCursor->getEndOfTransactionRebuildCount());
    pinnedCursor.returnCursor(ClusterCursorManager::CursorState::Exhausted);
}

// If the rebuilt namespace or shard is gone, the nested aggregate returns an empty, already-closed
// result (cursor id 0, no resume token, no status) that the getMore treats as a closed cursor.
TEST_F(ClusterAggregateTest,
       ParseChangeStreamRebuildResponseAcceptsEmptyResultWithoutCommandStatus) {
    const BSONObj emptyResult =
        fromjson("{cursor: {id: NumberLong(0), ns: \"test.coll\", firstBatch: []}}");

    auto response = ClusterAggregate::parseChangeStreamRebuildResponse(kNss, emptyResult);
    ASSERT_OK(response.getStatus()) << response.getStatus();
    ASSERT_EQ(CursorId(0), response.getValue().getCursorId());
    ASSERT_FALSE(response.getValue().getPostBatchResumeToken().has_value());
    ASSERT_TRUE(response.getValue().getBatch().empty());
}

// A normal rebuild reply carries the command status and is parsed as usual.
TEST_F(ClusterAggregateTest, ParseChangeStreamRebuildResponseParsesNormalResult) {
    const BSONObj okResult =
        fromjson("{ok: 1, cursor: {id: NumberLong(0), ns: \"test.coll\", firstBatch: []}}");

    auto response = ClusterAggregate::parseChangeStreamRebuildResponse(kNss, okResult);
    ASSERT_OK(response.getStatus()) << response.getStatus();
    ASSERT_EQ(CursorId(0), response.getValue().getCursorId());
}

TEST_F(ClusterAggregateTest, ExhaustsRetriesOnRepeatedIFRFlagKickbacks) {
    const auto flagName = testIFRFlag().getName();

    auto future = launchAsync([&] { return runCommand(kAggregateCmdTargeted); });

    // 'retryOn()' runs the command once and then retries it 'kDefaultMaxRetries' times, so the
    // kickback has to be answered one more time than 'kDefaultMaxRetries'.
    for (size_t attempt = 0; attempt < kDefaultMaxRetries + 1; ++attempt) {
        onCommandForPoolExecutor([&](const executor::RemoteCommandRequest& request) {
            ASSERT_EQ("aggregate", request.cmdObj.firstElement().fieldNameStringData());
            return makeIFRFlagRetryResponse(flagName);
        });
    }

    auto response = future.default_timed_get();
    const auto replyBody = OpMsgRequest::parse(response.response).body;
    const auto status = getStatusFromCommandResult(replyBody);
    ASSERT_EQ(ErrorCodes::IFRFlagRetry, status.code()) << replyBody;
    ASSERT_STRING_CONTAINS(status.reason(), "Exhausted max retries");
}

}  // namespace

/**
 * A test fixture for making aggregate() requests followed by getMore()s, where we can examine
 * memory metrics between requests.
 *
 * Not in a nameless namespace so it can be a friend of OperationMemoryUsageTracker.
 */
class ClusterAggregateMemoryTrackingTest : public ClusterCommandTestFixture {
public:
    void setUp() override {
        ClusterCommandTestFixture::setUp();
        // Use the same logical session ID for all requests.
        _lsid = makeLogicalSessionIdForTest();
    }

    void tearDown() override {
        _lsid = boost::none;
        ClusterCommandTestFixture::tearDown();
    }

protected:
    /**
     * Queue up a response that the router will receive if it makes a request to a shard.
     */
    void expectReturnsSuccess(int shardIndex) override {
        onCommandForPoolExecutor([this, shardIndex](const executor::RemoteCommandRequest& request) {
            return makeShardResponse(shardIndex, request);
        });
    }

    /**
     * This method is very similar to the above but requires a callback to be supplied. It's not
     * used for this test, but an implementation is required by the base class.
     */
    void expectInspectRequest(int shardIndex, InspectionCallback cb) override {
        onCommandForPoolExecutor(
            [this, cb, shardIndex](const executor::RemoteCommandRequest& request) {
                cb(request);
                return makeShardResponse(shardIndex, request);
            });
    }

    /**
     * Run a command against a router that invokes a request against all shards. Return the result
     * as BSON. Code in the base class will run expectReturnsSuccess() to queue up the responses.
     */
    BSONObj runScatterGatherCmd(BSONObj cmdObj) {
        const bool isTargeted = false;
        auto response = runCommandSuccessful(_makeCmd(cmdObj), isTargeted);
        return rpc::makeReply(&response.response)->getCommandReply().getOwned();
    }

    /**
     * Run a command that doesn't cause the router to contact any shards. Note: the test will hang
     * if the router issues a request to a shard when no responses are queued, or if the test queues
     * a shard response that is never consumed.
     */
    BSONObj runRouterOnlyCmd(BSONObj cmdObj) {
        DbResponse response = runCommand(_makeCmd(cmdObj));
        return rpc::makeReply(&response.response)->getCommandReply().getOwned();
    }

    /**
     * After an aggregate() request has been issued but its cursor hasn't been exhausted, get the
     * memory tracker stashed on the cursor and return the metrics that it contains.
     *
     * Returns a tuple of (inUseTrackedMemoryBytes, maxMemoryBytes).
     */
    std::pair<int64_t, int64_t> getRouterMemoryUsage(int64_t cursorId) {
        auto client = getServiceContext()->getService()->makeClient("ClusterCmdClient");
        auto opCtx = client->makeOperationContext();
        auto cursorManager = Grid::get(&*opCtx)->getCursorManager();
        auto pinnedCursor =
            unittest::assertGet(cursorManager->checkOutCursorNoAuthCheck(cursorId, &*opCtx));
        // Make sure to return the tracker and the cursor when we're done.
        std::shared_ptr<OperationMemoryUsageTracker> memoryUsageTracker;
        ScopeGuard guard{[&] {
            OperationMemoryUsageTracker::attachToOpCtxIfAvailable(opCtx.get(),
                                                                  std::move(memoryUsageTracker));
            pinnedCursor.returnCursor(ClusterCursorManager::CursorState::NotExhausted);
        }};
        // The tracker should be on the opCtx now.
        memoryUsageTracker = OperationMemoryUsageTracker::detachFromOpCtxIfAvailable(opCtx.get());
        ASSERT_NE(nullptr, memoryUsageTracker);
        // Since we took the tracker off of the opCtx, the tracker's opCtx pointer will be null.
        ASSERT_EQ(nullptr, memoryUsageTracker->_opCtx);
        return std::make_pair(memoryUsageTracker->inUseTrackedMemoryBytes(),
                              memoryUsageTracker->peakTrackedMemoryBytes());
    }

private:
    /**
     * Make a response that the router will receive when it makes a request to a shard.
     */
    BSONObj makeShardResponse(int shardIndex, const executor::RemoteCommandRequest& request) {
        // There will be commands issued from the router to the shards with the shard part of the
        // split pipeline.
        ASSERT_EQ(request.cmdObj.firstElementFieldNameStringData(), "aggregate");
        ASSERT_EQ(request.cmdObj.firstElement().String(), "coll");
        BSONObjBuilder bob;
        // Shard 0 will have _ids:
        //   [0, 1, 2, 6, 7, 8]
        // Shard 1 will have _ids:
        //   [3, 4, 5, 9, 10, 11]
        int32_t v0 = shardIndex * 3, v1 = (shardIndex + 2) * 3;
        std::vector<BSONObj> batch = {BSON("_id" << 0 << "pushed" << BSON_ARRAY(v0 << v1)),
                                      BSON("_id" << 1 << "pushed" << BSON_ARRAY(v0 + 1 << v1 + 1)),
                                      BSON("_id" << 2 << "pushed" << BSON_ARRAY(v0 + 2 << v1 + 2))};
        // CursorId of zero means that there is no more data from this shard.
        CursorResponse cursorResponse(kNss, CursorId(0), batch);

        const auto cursorResponseObj =
            cursorResponse.toBSON(CursorResponse::ResponseType::InitialResponse);
        bob.appendElementsUnique(cursorResponseObj);

        appendTxnResponseMetadata(bob);
        return bob.obj();
    }

    BSONObj _makeCmd(BSONObj cmdObj) {
        BSONObjBuilder bob(cmdObj);
        bob.append("lsid", _lsid->toBSON());
        // All requests must use the same transaction number. The cursor created by the aggregate()
        // command is only accessible from the same transaction.
        bob.append("txnNumber", TxnNumber(1));
        bob.append("autocommit", false);
        if (cmdObj.firstElementFieldNameStringData() != "getMore") {
            bob.append("startTransaction", true);
            BSONObjBuilder readConcernBob =
                bob.subobjStart(repl::ReadConcernArgs::kReadConcernFieldName);
            readConcernBob.append("level", "snapshot");
            readConcernBob.doneFast();
        }

        return bob.obj();
    }

    boost::optional<LogicalSessionId> _lsid;
};

namespace {

TEST_F(ClusterAggregateMemoryTrackingTest, MemoryTrackingWorksOnRouter) {
    unittest::ServerParameterGuard featureFlagController("featureFlagQueryMemoryTracking", true);
    unittest::ServerParameterGuard curOpWriteBytes("internalQueryMaxWriteToCurOpMemoryUsageBytes",
                                                   64);
    // Force the classic engine so we can use the classic $group stage.
    unittest::ServerParameterGuard paramController("internalQueryFrameworkControl",
                                                   "forceClassicEngine");
    // Run a query that will produce three documents, with a batch size of 1, so that we will need
    // to call getMore().
    BSONObj groupCmdObj = fromjson(R"({
        aggregate: 'coll', 
        pipeline: [
            {$group: {_id: {$mod: ["$_id", 3]}, pushed: {$push: "$_id"}}}
        ],
        allowDiskUse: false, 
        cursor: {batchSize: 1}
    })");

    BSONObj res = runScatterGatherCmd(groupCmdObj);
    ASSERT_EQ(res["ok"].Number(), 1.0);
    int64_t cursorId = res["cursor"].Obj()["id"].Long();
    int64_t prevMaxMemoryInUse = 0;

    while (cursorId != 0) {
        // The max memory used thus far should only increase.
        int64_t currentMemoryInUse, currentMaxMemoryInUse;
        std::tie(currentMemoryInUse, currentMaxMemoryInUse) = getRouterMemoryUsage(cursorId);
        ASSERT_GT(currentMemoryInUse, 0);
        ASSERT_GTE(currentMaxMemoryInUse, prevMaxMemoryInUse);
        ASSERT_GTE(currentMaxMemoryInUse, currentMemoryInUse);
        prevMaxMemoryInUse = currentMaxMemoryInUse;

        // There is still a valid cursor, so get the next batch. The mocked shards return all their
        // data during the initial request, so this command runs only on the router.
        BSONObj getMoreCmdObj = fromjson(fmt::format(
            R"({{
                getMore: {},
                collection: "coll",
                batchSize: 1
            }})",
            cursorId));
        res = runRouterOnlyCmd(getMoreCmdObj);
        ASSERT_EQ(res["ok"].Number(), 1.0);
        cursorId = res["cursor"].Obj()["id"].Long();
    }
}

}  // namespace
}  // namespace mongo
