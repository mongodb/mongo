// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/s/query/planner/cluster_find.h"

#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/change_stream_end_of_transaction_backfill_required_info.h"
#include "mongo/db/pipeline/end_of_transaction_rebuild_state.h"
#include "mongo/db/query/client_cursor/cursor_id.h"
#include "mongo/db/query/client_cursor/cursor_response.h"
#include "mongo/db/query/getmore_command_gen.h"
#include "mongo/db/sharding_environment/cluster_command_test_fixture.h"
#include "mongo/db/sharding_environment/grid.h"
#include "mongo/executor/remote_command_request.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/s/query/exec/cluster_client_cursor_mock.h"
#include "mongo/s/query/exec/cluster_cursor_manager.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"

#include <functional>
#include <vector>

#include <boost/move/utility_core.hpp>

namespace mongo {
namespace {

class ClusterFindTest : public ClusterCommandTestFixture {
protected:
    const BSONObj kFindCmdScatterGather = BSON("find" << "coll");
    const BSONObj kFindCmdTargeted = BSON("find" << "coll"
                                                 << "filter" << BSON("_id" << 0));

    // The index of the shard expected to receive the response is used to prevent different shards
    // from returning documents with the same shard key. This is expected to be 0 for queries
    // targeting one shard.
    void expectReturnsSuccess(int shardIndex) override {
        onCommandForPoolExecutor([&](const executor::RemoteCommandRequest& request) {
            ASSERT_EQ(kNss.coll(), request.cmdObj.firstElement().valueStringData());

            std::vector<BSONObj> batch = {BSON("_id" << shardIndex)};
            CursorResponse cursorResponse(kNss, CursorId(0), batch);

            BSONObjBuilder bob;
            bob.appendElementsUnique(
                cursorResponse.toBSON(CursorResponse::ResponseType::InitialResponse));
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
            bob.appendElementsUnique(
                cursorResponse.toBSON(CursorResponse::ResponseType::InitialResponse));
            appendTxnResponseMetadata(bob);
            return bob.obj();
        });
    }
};

TEST_F(ClusterFindTest, NoErrors) {
    testNoErrors(kFindCmdTargeted, kFindCmdScatterGather);
}

TEST_F(ClusterFindTest, RetryOnSnapshotError) {
    testRetryOnSnapshotError(kFindCmdTargeted, kFindCmdScatterGather);
}

TEST_F(ClusterFindTest, MaxRetriesSnapshotErrors) {
    testMaxRetriesSnapshotErrors(kFindCmdTargeted, kFindCmdScatterGather);
}

TEST_F(ClusterFindTest, AttachesAtClusterTimeForSnapshotReadConcern) {
    testAttachesAtClusterTimeForSnapshotReadConcern(kFindCmdTargeted, kFindCmdScatterGather);
}

TEST_F(ClusterFindTest, SnapshotReadConcernWithAfterClusterTime) {
    testSnapshotReadConcernWithAfterClusterTime(kFindCmdTargeted, kFindCmdScatterGather);
}

TEST_F(ClusterFindTest, IncludeQueryStatsMetrics) {
    testIncludeQueryStatsMetrics(kFindCmdTargeted, /*isTargeted=*/true);
    testIncludeQueryStatsMetrics(kFindCmdScatterGather, /*isTargeted=*/false);
}

// The number of in-place end-of-transaction rebuilds is bounded over the stream's lifetime by
// 'changeStreamEndOfTransactionMaxRebuilds', counted on the cursor. A getMore must read that count
// and fail once the budget is reached rather than restarting it per getMore.
TEST_F(ClusterFindTest, GetMoreEnforcesEndOfTransactionRebuildBudgetFromCursorLifetimeCount) {
    otel::metrics::OtelMetricsCapturer capturer;
    const bool canReadMetrics = capturer.canReadMetrics();
    const int64_t rebuildsFailedBefore = canReadMetrics
        ? capturer.readInt64Counter(
              otel::metrics::MetricNames::kChangeStreamEndOfTransactionRebuildsFailed)
        : 0;

    const int budget = 25;
    unittest::ServerParameterGuard maxRebuilds("internalChangeStreamEndOfTransactionMaxRebuilds",
                                               budget);

    auto client = getServiceContext()->getService()->makeClient("ClusterFindTestClient");
    auto opCtx = client->makeOperationContext();
    auto cursorManager = Grid::get(opCtx.get())->getCursorManager();

    // A change stream cursor that has already spent its whole rebuild budget.
    auto cursor = std::make_unique<ClusterClientCursorMock>(
        boost::none, boost::none, /*killCallback=*/[] {}, /*isChangeStreamCursor=*/true);
    cursor->getChangeStreamState().rebuildCount = budget;

    // The synthesis stage raises the kickback as an exception, which the getMore must reject
    // because the budget is spent.
    cursor->queueThrownError(
        Status(ChangeStreamEndOfTransactionBackfillRequiredInfo(Timestamp(1, 1), BSONObj()),
               "forced end-of-transaction lookback"));

    const auto cursorId = unittest::assertGet(
        cursorManager->registerCursor(opCtx.get(),
                                      std::move(cursor),
                                      kNss,
                                      ClusterCursorManager::CursorType::SingleTarget,
                                      ClusterCursorManager::CursorLifetime::Mortal,
                                      boost::none));

    GetMoreCommandRequest cmd(cursorId, std::string{kNss.coll()});
    cmd.setDbName(kNss.dbName());

    Status failure = Status::OK();
    try {
        failure = ClusterFind::runGetMore(opCtx.get(), cmd).getStatus();
    } catch (const DBException& ex) {
        failure = ex.toStatus();
    }
    ASSERT_NOT_OK(failure) << "expected the getMore to fail once the rebuild budget was exhausted";
    ASSERT_EQ(ErrorCodes::ChangeStreamFatalError, failure.code()) << failure;
    ASSERT_STRING_CONTAINS(failure.reason(),
                           "changeStreamEndOfTransactionMaxRebuilds' = " + std::to_string(budget));

    // Reaching the cap must count exactly one failed rebuild.
    if (canReadMetrics) {
        ASSERT_EQ(rebuildsFailedBefore + 1,
                  capturer.readInt64Counter(
                      otel::metrics::MetricNames::kChangeStreamEndOfTransactionRebuildsFailed));
    }
}

// A getMore that rebuilds must count it towards the per-stream lifetime budget: the count it
// records on the operation context is what 'establishMergingMongosCursor' seeds the replacement
// cursor from.
TEST_F(ClusterFindTest, GetMoreCountsTheRebuildTowardsTheStreamLifetimeBudget) {
    otel::metrics::OtelMetricsCapturer capturer;
    const bool canReadMetrics = capturer.canReadMetrics();

    unittest::ServerParameterGuard maxRebuilds("internalChangeStreamEndOfTransactionMaxRebuilds",
                                               10);

    auto client = getServiceContext()->getService()->makeClient("ClusterFindTestClient");
    auto opCtx = client->makeOperationContext();
    auto cursorManager = Grid::get(opCtx.get())->getCursorManager();

    // A change stream cursor that has not rebuilt yet, below the budget.
    auto cursor = std::make_unique<ClusterClientCursorMock>(
        boost::none, boost::none, /*killCallback=*/[] {}, /*isChangeStreamCursor=*/true);
    cursor->getChangeStreamState().rebuildCount = 0;
    cursor->queueThrownError(
        Status(ChangeStreamEndOfTransactionBackfillRequiredInfo(Timestamp(1, 1), BSONObj()),
               "forced end-of-transaction lookback"));

    const auto cursorId = unittest::assertGet(
        cursorManager->registerCursor(opCtx.get(),
                                      std::move(cursor),
                                      kNss,
                                      ClusterCursorManager::CursorType::SingleTarget,
                                      ClusterCursorManager::CursorLifetime::Mortal,
                                      boost::none));

    GetMoreCommandRequest cmd(cursorId, std::string{kNss.coll()});
    cmd.setDbName(kNss.dbName());

    Status failure = Status::OK();
    try {
        failure = ClusterFind::runGetMore(opCtx.get(), cmd).getStatus();
    } catch (const DBException& ex) {
        failure = ex.toStatus();
    }
    // The getMore counted the rebuild before attempting it; the rebuild then fails because the mock
    // cursor has no originating command to re-run.
    ASSERT_NOT_OK(failure);
    ASSERT_NE(ErrorCodes::ChangeStreamFatalError, failure.code()) << failure;
    ASSERT_EQ(1, change_stream::kEndOfTransactionRebuildState(opCtx.get()).rebuildCount);

    // The rebuild's catch block marks the error as having happened during a rebuild attempt.
    ASSERT_STRING_CONTAINS(failure.reason(),
                           "During an end-of-transaction change stream backfill rebuild")
        << failure;

    // The attempt started but failed, so it is not a success, yet its latency is still sampled.
    if (canReadMetrics) {
        ASSERT_EQ(0,
                  capturer.readInt64Counter(
                      otel::metrics::MetricNames::kChangeStreamEndOfTransactionRebuildsSucceeded));
        const auto histogram = capturer.readInt64Histogram(
            otel::metrics::MetricNames::kChangeStreamEndOfTransactionRebuildTimeMicros);
        ASSERT_EQ(uint64_t{1}, histogram.count);
    }
}

}  // namespace
}  // namespace mongo
