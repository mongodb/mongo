// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/s/query/exec/async_results_merger.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/json.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/baton.h"
#include "mongo/db/client.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/global_catalog/type_shard.h"
#include "mongo/db/pipeline/change_stream_constants.h"
#include "mongo/db/pipeline/resume_token.h"
#include "mongo/db/query/client_cursor/cursor_response.h"
#include "mongo/db/query/getmore_command_gen.h"
#include "mongo/db/query/query_stats/plan_shape_counters/plan_shape_counts.h"
#include "mongo/db/service_context.h"
#include "mongo/db/session/logical_session_id.h"
#include "mongo/db/session/logical_session_id_gen.h"
#include "mongo/executor/network_test_env.h"
#include "mongo/executor/remote_command_request.h"
#include "mongo/executor/task_executor.h"
#include "mongo/s/query/exec/cluster_client_cursor_params.h"
#include "mongo/s/query/exec/next_high_watermark_determining_strategy.h"
#include "mongo/s/query/exec/results_merger_test_fixture.h"
#include "mongo/s/query/exec/shard_tag.h"
#include "mongo/s/session_catalog_router.h"
#include "mongo/s/transaction_router.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/out_of_line_executor.h"
#include "mongo/util/str.h"
#include "mongo/util/uuid.h"

#include <memory>
#include <string>
#include <string_view>

#include <boost/cstdint.hpp>
#include <boost/none.hpp>
#include <boost/optional/optional.hpp>

namespace mongo {

using AsyncResultsMergerTest = ResultsMergerTestFixture;

namespace {
using namespace std::literals::string_view_literals;

LogicalSessionId parseSessionIdFromCmd(BSONObj cmdObj) {
    return LogicalSessionId::parse(cmdObj["lsid"].Obj(), IDLParserContext("lsid"));
}

BSONObj makeResumeToken(Timestamp clusterTime, UUID uuid, BSONObj docKey) {
    ResumeTokenData data(clusterTime,
                         ResumeTokenData::kDefaultTokenVersion,
                         /* txnOpIndex */ 0,
                         uuid,
                         /* eventIdentifier */ Value(Document{docKey}));
    return ResumeToken(data).toDocument().toBson();
}

BSONObj makeHighWaterMarkToken(Timestamp ts) {
    return BSON("_id" << AsyncResultsMergerTest::makePostBatchResumeToken(ts));
}

// Returns true if the high watermark token t1 is greater or equal compared to the high watermark
// token t0.
bool isMonotonicallyIncreasing(const BSONObj& highWaterMarkTokenT0,
                               const BSONObj& highWaterMarkTokenT1) {
    return AsyncResultsMerger::checkHighWaterMarkIsMonotonicallyIncreasing(
        highWaterMarkTokenT0, highWaterMarkTokenT1, change_stream_constants::kSortSpec);
}

// Returns true if the high watermark token for timestamp t1 is greater or equal compared to the
// high watermark token for timestamp t0.
bool isMonotonicallyIncreasing(Timestamp timestampT0, Timestamp timestampT1) {
    return isMonotonicallyIncreasing(makeHighWaterMarkToken(timestampT0),
                                     makeHighWaterMarkToken(timestampT1));
}

NextHighWaterMarkDeterminingStrategyPtr buildNextHighWaterMarkDeterminingStrategy(
    bool recognizeControlEvents) {
    return NextHighWaterMarkDeterminingStrategyFactory::createForChangeStream(
        AsyncResultsMergerTest::buildARMParamsForChangeStream().getCompareWholeSortKey(),
        recognizeControlEvents);
}

BSONObj makeResponseObjWithErrorLabels(int errorCode,
                                       std::string_view reason,
                                       std::vector<std::string_view> errorLabels,
                                       boost::optional<Milliseconds> baseBackoffMS = boost::none) {
    BSONObjBuilder responseBuilder;
    responseBuilder.append("ok", 0);
    responseBuilder.append("code", errorCode);
    responseBuilder.append("errmsg", reason);

    BSONArrayBuilder arr(responseBuilder.subarrayStart("errorLabels"));
    for (const auto& label : errorLabels) {
        arr.append(label);
    }
    arr.done();

    if (baseBackoffMS) {
        responseBuilder.append("baseBackoffMS", static_cast<long long>(baseBackoffMS->count()));
    }

    return responseBuilder.obj();
}

using AsyncResultsMergerTestDeathTest = AsyncResultsMergerTest;
DEATH_TEST_REGEX_F(AsyncResultsMergerTestDeathTest,
                   CreateWithInvalidOperationContextPointer,
                   "Tripwire assertion.*10373300") {
    ASSERT_THROWS_CODE(AsyncResultsMerger::create(nullptr, executor(), AsyncResultsMergerParams{}),
                       AssertionException,
                       10373300);
}

TEST_F(AsyncResultsMergerTest, ResponseReceivedWhileDetachedFromOperationContext) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 5, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    // Schedule requests.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {fromjson("{_id: 1}"), fromjson("{_id: 2}")};
    responses.emplace_back(kTestNss, CursorId(0), batch);

    arm->detachFromOperationContext();
    ASSERT_EQ(0, arm->numberOfBufferedRemoteResponses_forTest());

    scheduleNetworkResponses(std::move(responses));

    // As the ARM is detached from the OperationContext, it cannot immediately process the recceived
    // response. IT must instead buffer it, so it can process it later when it is attached to an
    // OperationContext again.
    ASSERT_EQ(1, arm->numberOfBufferedRemoteResponses_forTest());

    arm->reattachToOperationContext(operationContext());

    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(arm->remotesExhausted());

    ASSERT_EQ(1, arm->numberOfBufferedRemoteResponses_forTest());

    // ARM returns the correct results.
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());

    // Buffered remote response must have been processes as part of 'nextReady()' call.
    ASSERT_EQ(0, arm->numberOfBufferedRemoteResponses_forTest());

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 2}"), *unittest::assertGet(arm->nextReady()).getResult());

    // Number of buffered remote responses must remain at zero.
    ASSERT_EQ(0, arm->numberOfBufferedRemoteResponses_forTest());

    // After returning all the buffered results, ARM returns EOF immediately because the cursor was
    // exhausted.
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
}

TEST_F(AsyncResultsMergerTest, SingleShardUnsorted) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 5, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    // Before any requests are scheduled, ARM is not ready to return results.
    ASSERT_FALSE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    // Schedule requests.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // Before any responses are delivered, ARM is not ready to return results.
    ASSERT_FALSE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    // Shard responds; the handleBatchResponse callbacks are run and ARM's remotes get updated.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {fromjson("{_id: 1}"), fromjson("{_id: 2}"), fromjson("{_id: 3}")};
    responses.emplace_back(kTestNss, CursorId(0), batch);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Now that the responses have been delivered, ARM is ready to return results.
    ASSERT_TRUE(arm->ready());

    // Because the response contained a cursorId of 0, ARM marked the remote as exhausted.
    ASSERT_TRUE(arm->remotesExhausted());

    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());

    // ARM returns the correct results.
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 2}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 3}"), *unittest::assertGet(arm->nextReady()).getResult());

    // After returning all the buffered results, ARM returns EOF immediately because the cursor was
    // exhausted.
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());
}

TEST_F(AsyncResultsMergerTest, SingleShardSorted) {
    BSONObj findCmd = fromjson("{find: 'testcoll', sort: {_id: 1}}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 5, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    // Before any requests are scheduled, ARM is not ready to return results.
    ASSERT_FALSE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    // Schedule requests.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // Before any responses are delivered, ARM is not ready to return results.
    ASSERT_FALSE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    // Shard responds; the handleBatchResponse callbacks are run and ARM's remotes get updated.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {fromjson("{$sortKey: [5]}"), fromjson("{$sortKey: [6]}")};
    responses.emplace_back(kTestNss, CursorId(0), batch);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Now that the responses have been delivered, ARM is ready to return results.
    ASSERT_TRUE(arm->ready());

    // Because the response contained a cursorId of 0, ARM marked the remote as exhausted.
    ASSERT_TRUE(arm->remotesExhausted());

    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());

    // ARM returns all results in order.
    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [5]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [6]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());

    // After returning all the buffered results, ARM returns EOF immediately because the cursor was
    // exhausted.
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());
}

TEST_F(AsyncResultsMergerTest, MultiShardUnsorted) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 5, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 6, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    // Before any requests are scheduled, ARM is not ready to return results.
    ASSERT_FALSE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    // Schedule requests.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // Before any responses are delivered, ARM is not ready to return results.
    ASSERT_FALSE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    // First shard responds; the handleBatchResponse callback is run and ARM's remote gets updated.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1 = {
        fromjson("{_id: 1}"), fromjson("{_id: 2}"), fromjson("{_id: 3}")};
    responses.emplace_back(kTestNss, CursorId(0), batch1);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // ARM returns results from first shard immediately.
    ASSERT_TRUE(arm->ready());
    // ARM is not exhausted, because second shard has yet to respond.
    ASSERT_FALSE(arm->remotesExhausted());

    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());

    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 2}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 3}"), *unittest::assertGet(arm->nextReady()).getResult());

    // There are no further buffered results, so ARM is not ready.
    ASSERT_FALSE(arm->ready());

    // Make next event to be signaled.
    readyEvent = unittest::assertGet(arm->nextEvent());

    // Second shard responds; the handleBatchResponse callback is run and ARM's remote gets updated.
    responses.clear();
    std::vector<BSONObj> batch2 = {
        fromjson("{_id: 4}"), fromjson("{_id: 5}"), fromjson("{_id: 6}")};
    responses.emplace_back(kTestNss, CursorId(0), batch2);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // ARM is ready to return remaining results.
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(arm->remotesExhausted());

    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());

    // ARM returns results from second shard immediately.
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 4}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 5}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 6}"), *unittest::assertGet(arm->nextReady()).getResult());

    // After returning all the buffered results, the ARM returns EOF immediately because both shards
    // cursors were exhausted.
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());
}

TEST_F(AsyncResultsMergerTest, MultiShardSorted) {
    BSONObj findCmd = fromjson("{find: 'testcoll', sort: {_id: 1}}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 5, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 6, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    // Before any requests are scheduled, ARM is not ready to return results.
    ASSERT_FALSE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());

    // Schedule requests.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // Before any responses are delivered, ARM is not ready to return results.
    ASSERT_FALSE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    // First shard responds; the handleBatchResponse callback is run and ARM's remote gets updated.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1 = {fromjson("{$sortKey: [5]}"), fromjson("{$sortKey: [6]}")};
    responses.emplace_back(kTestNss, CursorId(0), batch1);
    scheduleNetworkResponses(std::move(responses));

    // ARM is not ready to return results until receiving responses from all remotes.
    ASSERT_FALSE(arm->ready());

    // ARM is not exhausted, because second shard has yet to respond.
    ASSERT_FALSE(arm->remotesExhausted());

    // Second shard responds; the handleBatchResponse callback is run and ARM's remote gets updated.
    responses.clear();
    std::vector<BSONObj> batch2 = {fromjson("{$sortKey: [3]}"), fromjson("{$sortKey: [9]}")};
    responses.emplace_back(kTestNss, CursorId(0), batch2);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Now that all remotes have responded, ARM is ready to return results.
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(arm->remotesExhausted());
    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());

    // ARM returns all results in sorted order.
    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [3]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [5]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [6]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [9]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());

    // After returning all the buffered results, the ARM returns EOF immediately because both shards
    // cursors were exhausted.
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());
}

TEST_F(AsyncResultsMergerTest, MultiShardUnsortedShardReceivesError) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 5, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 6, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());

    // Schedule request.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // First shard responds; the handleBatchResponse callback is run and ARM's remote gets updated.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1 = {fromjson("{_id: 1}")};
    responses.emplace_back(kTestNss, CursorId(5), batch1);
    std::vector<BSONObj> batch2 = {fromjson("{_id: 2}")};
    responses.emplace_back(kTestNss, CursorId(6), batch2);

    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // ARM returns first results immediately.
    ASSERT_TRUE(arm->ready());
    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());

    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 2}"), *unittest::assertGet(arm->nextReady()).getResult());

    readyEvent = unittest::assertGet(arm->nextEvent());

    // Make another shard return an error response. This sets this remote's status to an error
    // internally.
    scheduleErrorResponse(executor::RemoteCommandResponse::make_forTest(
        Status(ErrorCodes::BadValue, "bad thing happened")));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());

    // Fetching the next event should fail with that error, instead of causing invariant failures or
    // tasserts.
    auto statusWithNext = arm->nextReady();
    ASSERT_FALSE(statusWithNext.isOK());
    ASSERT_EQ(statusWithNext.getStatus().code(), ErrorCodes::BadValue);
    ASSERT_EQ(statusWithNext.getStatus().reason(), "bad thing happened");
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());

    // Required to kill the 'arm' on error before destruction.
    auto killFuture = arm->kill(operationContext());
    shutdownExecutor();
    killFuture.wait();
}

TEST_F(AsyncResultsMergerTest, SingleShardUnsortedCloseAfterReceivingAllResults) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 5, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());
    ASSERT_EQ(1, arm->getNumRemotes());
    ASSERT_TRUE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kDefault));
    ASSERT_FALSE(arm->ready());

    // Schedule requests.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // Shard responds; the handleBatchResponse callbacks are run and ARM's remotes get updated.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {fromjson("{_id: 1}")};

    // Respond with a cursorId of 0, meaning the remote cursor is already closed.
    responses.emplace_back(kTestNss, CursorId(0), batch);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());

    // ARM returns the correct result.
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(arm->remotesExhausted());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
    ASSERT_FALSE(networkHasReadyRequests());

    // Remove the only shard.
    arm->closeShardCursors({kTestShardIds[0]}, ShardTag::kDefault);

    // No killCursors command is supposed to be executed here, as the remote cursor was already
    // closed before.
    ASSERT_FALSE(networkHasReadyRequests());

    ASSERT_EQ(0, arm->getNumRemotes());
    ASSERT_FALSE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kDefault));
    ASSERT_TRUE(arm->remotesExhausted());
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());
}

TEST_F(AsyncResultsMergerTest, MultipleShardsUnsortedCloseWhileRequestsInFlight) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 5, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 6, {})));

    auto arm = makeARMFromExistingCursors(std::move(cursors));
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());
    ASSERT_EQ(2, arm->getNumRemotes());
    ASSERT_FALSE(arm->ready());

    // Shared_ptr should be used exactly once.
    ASSERT_EQ(1, arm.use_count());

    // Schedule requests.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // This will send two getMore requests, so the use_count for the shared_ptr will increase to 3.
    arm->scheduleGetMores().ignore();

    ASSERT_EQ(3, arm.use_count());

    // Shard responds; the handleBatchResponse callbacks are run and ARM's remotes get updated.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {fromjson("{_id: 1}")};

    // Respond with two batches.
    responses.emplace_back(kTestNss, CursorId(5), batch);
    responses.emplace_back(kTestNss, CursorId(6), batch);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());

    // All pending network responses have been processed, so the use_count should be down to 1
    // again.
    ASSERT_EQ(1, arm.use_count());

    // Discard all outstanding unconsumed results.
    arm->kill(operationContext()).wait();
}

TEST_F(AsyncResultsMergerTest, SingleShardUnsortedCloseWithMoreResultsPending) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 5, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());
    ASSERT_EQ(1, arm->getNumRemotes());
    ASSERT_TRUE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kDefault));
    ASSERT_FALSE(arm->ready());

    // Schedule requests.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // Shard responds; the handleBatchResponse callbacks are run and ARM's remotes get updated.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {fromjson("{_id: 1}")};

    // Respond with a non-zero cursorId, meaning the remote cursor remains open.
    responses.emplace_back(kTestNss, CursorId(5), batch);

    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());

    // ARM returns the correct result.
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_FALSE(arm->ready());

    arm->closeShardCursors({kTestShardIds[0]}, ShardTag::kDefault);

    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());

    // We expect to see one killCursors command call for the remote cursor.
    ASSERT_TRUE(networkHasReadyRequests());
    ASSERT_EQ(1, getNumPendingRequests());
    assertKillCursorsCmdHasCursorId(getNthPendingRequest(0u).cmdObj, 5);
    blackHoleNextRequest();

    ASSERT_EQ(0, arm->getNumRemotes());
    ASSERT_FALSE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kDefault));
    ASSERT_TRUE(arm->remotesExhausted());
}

TEST_F(AsyncResultsMergerTest, MultiShardSortedClose) {
    BSONObj findCmd = fromjson("{find: 'testcoll', sort: {_id: 1}}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 5, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 6, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());
    ASSERT_EQ(2, arm->getNumRemotes());
    ASSERT_TRUE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kDefault));
    ASSERT_TRUE(arm->hasCursorForShard_forTest(kTestShardIds[1], ShardTag::kDefault));
    ASSERT_FALSE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    // Schedule requests.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // First shard responds; the handleBatchResponse callback is run and ARM's remote gets updated.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1 = {fromjson("{$sortKey: [5]}"), fromjson("{$sortKey: [6]}")};
    responses.emplace_back(kTestNss, CursorId(5), batch1);
    scheduleNetworkResponses(std::move(responses));

    // ARM is not ready to return results until receiving responses from all remotes.
    ASSERT_FALSE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    // Second shard responds; the handleBatchResponse callback is run and ARM's remote gets updated.
    responses.clear();
    std::vector<BSONObj> batch2 = {fromjson("{$sortKey: [3]}"), fromjson("{$sortKey: [9]}")};

    // Respond with a cursorId of 0, meaning the remote cursor is closed.
    responses.emplace_back(kTestNss, CursorId(0), batch2);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());

    // ARM returns all results in sorted order.
    ASSERT_TRUE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [3]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [5]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [6]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());

    // First shard has only responded up to '6', we cannot move forward to '9' already because the
    // first shard may return further values between '6' and '9' in the future.
    ASSERT_FALSE(arm->ready());

    // Close shard 1. This drops the document '{$sortKey: [9]}' from the result.
    arm->closeShardCursors({kTestShardIds[1]}, ShardTag::kDefault);

    // No killCursors command is supposed to be executed here, as the remote cursor was already
    // closed.
    ASSERT_FALSE(networkHasReadyRequests());

    ASSERT_EQ(1, arm->getNumRemotes());
    ASSERT_TRUE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kDefault));
    ASSERT_FALSE(arm->hasCursorForShard_forTest(kTestShardIds[1], ShardTag::kDefault));
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());

    readyEvent = unittest::assertGet(arm->nextEvent());

    // First shard responds with more data.
    responses.clear();
    std::vector<BSONObj> batch3 = {
        fromjson("{$sortKey: [7]}"), fromjson("{$sortKey: [11]}"), fromjson("{$sortKey: [12]}")};

    // Respond with a cursorId of 5, meaning the remote cursor remains open.
    responses.emplace_back(kTestNss, CursorId(5), batch3);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_TRUE(arm->ready());
    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());

    // We can now process all responses. We should not see the not-yet consumed document from the
    // shard that we already closed.
    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [7]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [11]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());

    // Close shard 0.
    arm->closeShardCursors({kTestShardIds[0]}, ShardTag::kDefault);

    // We expect to see one killCursors command call for the remote cursor.
    ASSERT_TRUE(networkHasReadyRequests());
    assertKillCursorsCmdHasCursorId(getNthPendingRequest(0u).cmdObj, 5);
    blackHoleNextRequest();

    ASSERT_EQ(0, arm->getNumRemotes());
    ASSERT_FALSE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kDefault));

    // Now everything is fully consumed.
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(arm->remotesExhausted());
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());
}

TEST_F(AsyncResultsMergerTest, MultiShardSortedCloseAndReopen) {
    BSONObj findCmd = fromjson("{find: 'testcoll', sort: {_id: 1}}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 5, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 6, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);
    ASSERT_EQ(2, arm->getNumRemotes());
    ASSERT_TRUE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kDefault));
    ASSERT_TRUE(arm->hasCursorForShard_forTest(kTestShardIds[1], ShardTag::kDefault));
    ASSERT_FALSE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    // Schedule requests.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // First responses from the shards; the handleBatchResponse callback is run and ARM's remote
    // gets updated.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1 = {fromjson("{$sortKey: [1]}")};
    responses.emplace_back(kTestNss, CursorId(5), batch1);
    std::vector<BSONObj> batch2 = {fromjson("{$sortKey: [2]}")};
    responses.emplace_back(kTestNss, CursorId(6), batch2);

    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_TRUE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [1]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());

    // Close shard 1. This removes the document '{$sortKey: [2]}' from the result.
    arm->closeShardCursors({kTestShardIds[1]}, ShardTag::kDefault);

    // We expect to see one killCursors command call for the remote cursor.
    ASSERT_TRUE(networkHasReadyRequests());
    ASSERT_EQ(1, getNumPendingRequests());
    assertKillCursorsCmdHasCursorId(getNthPendingRequest(0u).cmdObj, 6);
    blackHoleNextRequest();

    ASSERT_EQ(1, arm->getNumRemotes());
    ASSERT_TRUE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kDefault));
    ASSERT_FALSE(arm->hasCursorForShard_forTest(kTestShardIds[1], ShardTag::kDefault));

    ASSERT_FALSE(arm->ready());

    readyEvent = unittest::assertGet(arm->nextEvent());

    // First shard responds with more data.
    responses.clear();
    std::vector<BSONObj> batch3 = {fromjson("{$sortKey: [3]}")};
    responses.emplace_back(kTestNss, CursorId(5), batch3);

    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [3]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());

    // Re-add shard 1
    cursors.clear();
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 7, {})));
    arm->addNewShardCursors(std::move(cursors), ShardTag::kDefault);

    ASSERT_EQ(2, arm->getNumRemotes());
    ASSERT_TRUE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kDefault));
    ASSERT_TRUE(arm->hasCursorForShard_forTest(kTestShardIds[1], ShardTag::kDefault));

    // After returning all the buffered results, the ARM returns EOF immediately because both shards
    // cursors were exhausted.
    ASSERT_FALSE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    readyEvent = unittest::assertGet(arm->nextEvent());

    // Shards respond with more data.
    responses.clear();
    std::vector<BSONObj> batch4 = {fromjson("{$sortKey: [4]}"), fromjson("{$sortKey: [6]}")};
    responses.emplace_back(kTestNss, CursorId(5), batch4);
    std::vector<BSONObj> batch5 = {fromjson("{$sortKey: [5]}"), fromjson("{$sortKey: [6]}")};
    responses.emplace_back(kTestNss, CursorId(7), batch5);

    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_TRUE(arm->ready());

    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [4]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [5]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [6]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());

    arm->closeShardCursors({kTestShardIds[0], kTestShardIds[1]}, ShardTag::kDefault);

    // We expect to see two killCursors command calls for the remote cursors.
    ASSERT_EQ(2, getNumPendingRequests());
    assertKillCursorsCmdHasCursorId(getNthPendingRequest(0u).cmdObj, 5);
    assertKillCursorsCmdHasCursorId(getNthPendingRequest(1u).cmdObj, 7);
    blackHoleNextRequest();
    blackHoleNextRequest();

    ASSERT_EQ(0, arm->getNumRemotes());
    ASSERT_FALSE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kDefault));
    ASSERT_FALSE(arm->hasCursorForShard_forTest(kTestShardIds[1], ShardTag::kDefault));
}

TEST_F(AsyncResultsMergerTest, ShardTags) {
    BSONObj findCmd = fromjson("{find: 'testcoll', sort: {_id: 1}}");
    std::vector<RemoteCursor> cursors;
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);
    ASSERT_EQ(0, arm->getNumRemotes());

    // Add shard 0 with data shard shard tag.
    cursors.clear();
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    arm->addNewShardCursors(std::move(cursors), ShardTag::kDataShard);
    ASSERT_EQ(1, arm->getNumRemotes());
    ASSERT_TRUE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kDataShard));

    // Add shard 0, but with config shard tag.
    cursors.clear();
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    arm->addNewShardCursors(std::move(cursors), ShardTag::kConfigServer);
    ASSERT_EQ(2, arm->getNumRemotes());
    ASSERT_TRUE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kDataShard));
    ASSERT_TRUE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kConfigServer));

    // Close the cursor on the data shard.
    arm->closeShardCursors({kTestShardIds[0]}, ShardTag::kDataShard);
    ASSERT_EQ(1, arm->getNumRemotes());
    ASSERT_FALSE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kDataShard));
    ASSERT_TRUE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kConfigServer));

    // Try to close the only remaining cursor, but using a wrong shard tag. The cursor must remain
    // open.
    arm->closeShardCursors({kTestShardIds[0]}, ShardTag{.tag = "does-not-exist"});
    ASSERT_EQ(1, arm->getNumRemotes());
    ASSERT_TRUE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kConfigServer));

    // Close the cursor on the config shard.
    arm->closeShardCursors({kTestShardIds[0]}, ShardTag::kConfigServer);
    ASSERT_EQ(0, arm->getNumRemotes());
    ASSERT_FALSE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kDataShard));
    ASSERT_FALSE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kConfigServer));

    // Add shard 1, but without specifying a shard tag. The cursor must be associated with the
    // default shard tag.
    cursors.clear();
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 1, {})));
    arm->addNewShardCursors(std::move(cursors));
    ASSERT_EQ(1, arm->getNumRemotes());
    ASSERT_TRUE(arm->hasCursorForShard_forTest(kTestShardIds[1], ShardTag::kDefault));

    // Try to close the only remaining cursor, but using a wrong shard tag. The cursor must remain
    // open.
    arm->closeShardCursors({kTestShardIds[1]}, ShardTag{.tag = "does-not-exist"});
    ASSERT_EQ(1, arm->getNumRemotes());
    ASSERT_TRUE(arm->hasCursorForShard_forTest(kTestShardIds[1], ShardTag::kDefault));

    // Close it using the correct shard tag.
    arm->closeShardCursors({kTestShardIds[1]}, ShardTag::kDefault);
    ASSERT_EQ(0, arm->getNumRemotes());
    ASSERT_FALSE(arm->hasCursorForShard_forTest(kTestShardIds[1], ShardTag::kDefault));
}

TEST_F(AsyncResultsMergerTest, CloseCursorWithUnconsumedInitialBatch) {
    BSONObj findCmd = fromjson("{find: 'testcoll', sort: {_id: 1}}");
    std::vector<BSONObj> batch = {BSON("$sortKey" << BSON_ARRAY(23)),
                                  BSON("$sortKey" << BSON_ARRAY(42))};

    std::vector<RemoteCursor> cursors;
    cursors.push_back(makeRemoteCursor(
        kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 42, batch)));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);
    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());
    ASSERT_EQ(1, arm->getNumRemotes());
    ASSERT_TRUE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kDefault));

    ASSERT_TRUE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    // Close cursor immediately, without consuming any results. This drops the documents '{$sortKey:
    // [23]}' and '{$sortKey: [42]}' from the result.
    arm->closeShardCursors({kTestShardIds[0]}, ShardTag::kDefault);
    ASSERT_EQ(0, arm->getNumRemotes());
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());

    // We expect to see one killCursors command call for the remote cursor.
    ASSERT_TRUE(networkHasReadyRequests());
    assertKillCursorsCmdHasCursorId(getNthPendingRequest(0u).cmdObj, 42);
    blackHoleNextRequest();

    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(arm->remotesExhausted());

    // Re-add the same shard, but with different documents.
    batch = {BSON("$sortKey" << BSON_ARRAY(123)), BSON("$sortKey" << BSON_ARRAY(456))};

    cursors.clear();
    cursors.push_back(makeRemoteCursor(
        kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 99, batch)));
    arm->addNewShardCursors(std::move(cursors), ShardTag::kDefault);
    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());

    ASSERT_TRUE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());
    ASSERT_BSONOBJ_EQ(BSON("$sortKey" << BSON_ARRAY(123)),
                      *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_BSONOBJ_EQ(BSON("$sortKey" << BSON_ARRAY(456)),
                      *unittest::assertGet(arm->nextReady()).getResult());

    // Close cursor again.
    arm->closeShardCursors({kTestShardIds[0]}, ShardTag::kDefault);
    ASSERT_EQ(0, arm->getNumRemotes());

    // We expect to see one killCursors command call for the remote cursor.
    ASSERT_TRUE(networkHasReadyRequests());
    assertKillCursorsCmdHasCursorId(getNthPendingRequest(0u).cmdObj, 99);
    blackHoleNextRequest();

    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(arm->remotesExhausted());
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());
}

TEST_F(AsyncResultsMergerTest, MultiShardSortedCloseWhileWaitingForShardResult) {
    BSONObj findCmd = fromjson("{find: 'testcoll', sort: {_id: 1}}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 23, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 42, {})));

    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);
    ASSERT_EQ(2, arm->getNumRemotes());
    ASSERT_TRUE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kDefault));
    ASSERT_TRUE(arm->hasCursorForShard_forTest(kTestShardIds[1], ShardTag::kDefault));
    ASSERT_FALSE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    // Schedule requests.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // One schedule a response from one of the shards.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {BSON("$sortKey" << BSON_ARRAY(1)),
                                  BSON("$sortKey" << BSON_ARRAY(10))};
    responses.emplace_back(kTestNss, CursorId(23), batch);

    scheduleNetworkResponses(std::move(responses));

    // Results are not ready because only one of the shards has responded.
    ASSERT_FALSE(arm->ready());

    // Close the cursor for the shard for which we have not scheduled a response yet. That
    // immediately makes results available.
    arm->closeShardCursors({kTestShardIds[1]}, ShardTag::kDefault);

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_TRUE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    ASSERT_TRUE(arm->hasCursorForShard_forTest(kTestShardIds[0], ShardTag::kDefault));
    ASSERT_FALSE(arm->hasCursorForShard_forTest(kTestShardIds[1], ShardTag::kDefault));
    ASSERT_EQ(1, arm->getNumRemotes());

    // We expect to see one killCursors command call for the remote cursor.
    ASSERT_TRUE(networkHasReadyRequests());
    assertKillCursorsCmdHasCursorId(getNthPendingRequest(0u).cmdObj, 42);
    blackHoleNextRequest();

    ASSERT_BSONOBJ_EQ(BSON("$sortKey" << BSON_ARRAY(1)),
                      *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(BSON("$sortKey" << BSON_ARRAY(10)),
                      *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_FALSE(arm->ready());
}

TEST_F(AsyncResultsMergerTest, MultiShardMultipleGets) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 5, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 6, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());

    // Before any requests are scheduled, ARM is not ready to return results.
    ASSERT_FALSE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    // Schedule requests.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // First shard responds; the handleBatchResponse callback is run and ARM's remote gets updated.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1 = {
        fromjson("{_id: 1}"), fromjson("{_id: 2}"), fromjson("{_id: 3}")};
    responses.emplace_back(kTestNss, CursorId(5), batch1);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());

    // ARM is ready to return first result.
    ASSERT_TRUE(arm->ready());

    // ARM is not exhausted, because second shard has yet to respond and first shard's response did
    // not contain cursorId=0.
    ASSERT_FALSE(arm->remotesExhausted());

    // ARM returns results from first shard immediately.
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 2}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 3}"), *unittest::assertGet(arm->nextReady()).getResult());

    // There are no further buffered results, so ARM is not ready.
    ASSERT_FALSE(arm->ready());

    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());

    // Make next event to be signaled.
    readyEvent = unittest::assertGet(arm->nextEvent());

    // Second shard responds; the handleBatchResponse callback is run and ARM's remote gets updated.
    responses.clear();
    std::vector<BSONObj> batch2 = {
        fromjson("{_id: 4}"), fromjson("{_id: 5}"), fromjson("{_id: 6}")};
    responses.emplace_back(kTestNss, CursorId(0), batch2);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());

    // ARM is ready to return second shard's results.
    ASSERT_TRUE(arm->ready());

    // ARM is not exhausted, because first shard's response did not contain cursorId=0.
    ASSERT_FALSE(arm->remotesExhausted());

    // ARM returns results from second shard immediately.
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 4}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 5}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 6}"), *unittest::assertGet(arm->nextReady()).getResult());

    // ARM is not ready to return results until further results are obtained from first shard.
    ASSERT_FALSE(arm->ready());

    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());

    // Make next event to be signaled.
    readyEvent = unittest::assertGet(arm->nextEvent());

    // First shard returns remainder of results.
    responses.clear();
    std::vector<BSONObj> batch3 = {
        fromjson("{_id: 7}"), fromjson("{_id: 8}"), fromjson("{_id: 9}")};
    responses.emplace_back(kTestNss, CursorId(0), batch3);
    scheduleNetworkResponses(std::move(responses));

    // ARM is ready to return remaining results.
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(arm->remotesExhausted());

    // ARM returns remaining results immediately.
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 7}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 8}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 9}"), *unittest::assertGet(arm->nextReady()).getResult());

    // After returning all the buffered results, the ARM returns EOF immediately because both shards
    // cursors were exhausted.
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());
}

TEST_F(AsyncResultsMergerTest, HighWaterMarkTestChangeStreamV1) {
    runHighWaterMarkTest(/*recognizeControlEvents=*/false);
}

TEST_F(AsyncResultsMergerTest, HighWaterMarkTestRecognizeControlEvents) {
    runHighWaterMarkTest(/*recognizeControlEvents=*/true);
}

TEST_F(AsyncResultsMergerTest, SetHighWaterMark) {
    AsyncResultsMergerParams params = AsyncResultsMergerTest::buildARMParamsForChangeStream();
    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

    // No high water mark set initially.
    ASSERT_BSONOBJ_EQ(BSONObj(), arm->getHighWaterMark());

    // Inject a high water mark.
    auto highWaterMark = makePostBatchResumeToken(Timestamp(23, 99));
    arm->setHighWaterMark(highWaterMark);
    ASSERT_BSONOBJ_EQ(highWaterMark, arm->getHighWaterMark());

    // Set same high water mark again.
    highWaterMark = makePostBatchResumeToken(Timestamp(23, 99));
    arm->setHighWaterMark(highWaterMark);
    ASSERT_BSONOBJ_EQ(highWaterMark, arm->getHighWaterMark());

    // Set a higher high water mark.
    highWaterMark = makePostBatchResumeToken(Timestamp(23, 100));
    arm->setHighWaterMark(highWaterMark);
    ASSERT_BSONOBJ_EQ(highWaterMark, arm->getHighWaterMark());

    // Set another higher high water mark.
    highWaterMark = makePostBatchResumeToken(Timestamp(24, 0));
    arm->setHighWaterMark(highWaterMark);
    ASSERT_BSONOBJ_EQ(highWaterMark, arm->getHighWaterMark());
}

// The high water mark getters must return a sub-object view that shares the merger's own
// (immutable, ref-counted) BSON buffer rather than deep-copying it. Repeated calls therefore expose
// the exact same 'objdata()' pointer. The previous 'getOwned()' implementation allocated a fresh
// buffer on every call, so it returned a different address each time and would fail this test.
TEST_F(AsyncResultsMergerTest, HighWaterMarkGettersReuseExistingBuffer) {
    auto arm = buildARM(buildARMParamsForChangeStream(), false /* recognizeControlEvents */);

    auto highWaterMark = makePostBatchResumeToken(Timestamp(42, 5));
    arm->setHighWaterMark(highWaterMark);

    const auto internalToken = arm->getHighWaterMark();
    const auto internalTokenAgain = arm->getHighWaterMark();
    ASSERT_BSONOBJ_EQ(highWaterMark, internalToken);
    ASSERT_EQ(internalToken.objdata(), internalTokenAgain.objdata());

    const auto clientToken = arm->getHighWaterMarkForClient();
    const auto clientTokenAgain = arm->getHighWaterMarkForClient();
    ASSERT_BSONOBJ_EQ(highWaterMark, clientToken);
    ASSERT_EQ(clientToken.objdata(), clientTokenAgain.objdata());
}

// A token handed out by a getter must keep its buffer alive independently of the merger: it must
// stay readable after the merger's high water mark is advanced (which reassigns and drops the old
// buffer) and after the merger itself is destroyed. Without 'shareOwnershipWith()' the getter would
// return an unowned view and these reads would be a use-after-free.
TEST_F(AsyncResultsMergerTest, HighWaterMarkTokenOutlivesMerger) {
    auto highWaterMark = makePostBatchResumeToken(Timestamp(42, 5));

    BSONObj tokenAfterAdvance;
    {
        auto arm = buildARM(buildARMParamsForChangeStream(), false /* recognizeControlEvents */);
        arm->setHighWaterMark(highWaterMark);
        tokenAfterAdvance = arm->getHighWaterMark();

        // Advance the high water mark, freeing the buffer the token was carved out of.
        arm->setHighWaterMark(makePostBatchResumeToken(Timestamp(43, 1)));
    }
    ASSERT_BSONOBJ_EQ(highWaterMark, tokenAfterAdvance);

    BSONObj internalToken;
    BSONObj clientToken;
    {
        auto arm = buildARM(buildARMParamsForChangeStream(), false /* recognizeControlEvents */);
        arm->setHighWaterMark(highWaterMark);
        internalToken = arm->getHighWaterMark();
        clientToken = arm->getHighWaterMarkForClient();
    }
    ASSERT_BSONOBJ_EQ(highWaterMark, internalToken);
    ASSERT_BSONOBJ_EQ(highWaterMark, clientToken);
}

TEST_F(AsyncResultsMergerTest, GetHighWaterMarkDoesNotRegressBelowSetResumeToken) {
    AsyncResultsMergerParams params = AsyncResultsMergerTest::buildARMParamsForChangeStream();

    // Create a single remote whose promised minimum sort key (from its PBRT) is lower than the
    // resume token we are about to set.
    std::vector<RemoteCursor> cursors;
    auto lowPromisedMinSortKey = makePostBatchResumeToken(Timestamp(42, 1));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0],
                         kTestShardHosts[0],
                         CursorResponse(kTestNss, 1, {}, boost::none, lowPromisedMinSortKey)));
    params.setRemotes(std::move(cursors));
    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

    // Set a full event resume token at the same cluster time as the remote's promised sort key.
    // A full resume token sorts after a high-water-mark token at the same cluster time, so the
    // remote's promised minimum must not be allowed to pull the high water mark backward.
    auto resumeToken = makeResumeToken(Timestamp(42, 1), UUID::gen(), BSON("_id" << 1));
    arm->setHighWaterMark(resumeToken);

    ASSERT_FALSE(arm->ready());
    ASSERT_BSONOBJ_EQ(resumeToken, arm->getHighWaterMark());
}

TEST_F(AsyncResultsMergerTest, GetHighWaterMarkDoesNotRegressOnAddNewShardCursors) {
    AsyncResultsMergerParams params = AsyncResultsMergerTest::buildARMParamsForChangeStream();

    // Create an ARM with a remote whose promised min sort key is behind the HWM we will set.
    std::vector<RemoteCursor> cursors;
    auto lowKey = makePostBatchResumeToken(Timestamp(42, 1));
    cursors.push_back(makeRemoteCursor(kTestShardIds[0],
                                       kTestShardHosts[0],
                                       CursorResponse(kTestNss, 1, {}, boost::none, lowKey)));
    params.setRemotes(std::move(cursors));
    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

    // Set HWM to an event resume token at (42, 5) — strictly above the remote's promised key.
    auto resumeToken = makeResumeToken(Timestamp(42, 5), UUID::gen(), BSON("_id" << 1));
    arm->setHighWaterMark(resumeToken);
    ASSERT_BSONOBJ_EQ(resumeToken, arm->getHighWaterMark());

    // Add a new remote whose promised key is behind the current HWM — must NOT regress it.
    std::vector<RemoteCursor> cursors2;
    auto behindKey = makePostBatchResumeToken(Timestamp(42, 1));
    cursors2.push_back(makeRemoteCursor(kTestShardIds[1],
                                        kTestShardHosts[1],
                                        CursorResponse(kTestNss, 2, {}, boost::none, behindKey)));
    arm->addNewShardCursors(std::move(cursors2), ShardTag::kDefault);
    ASSERT_BSONOBJ_EQ(resumeToken, arm->getHighWaterMark());
}

TEST_F(AsyncResultsMergerTest,
       GetHighWaterMarkForClientIgnoresPromisedSortKeysAtOrAfterUpperBound) {
    AsyncResultsMergerParams params = AsyncResultsMergerTest::buildARMParamsForChangeStream();

    std::vector<RemoteCursor> cursors;
    auto initialPBRT = makePostBatchResumeToken(Timestamp(42, 1));
    cursors.push_back(makeRemoteCursor(kTestShardIds[0],
                                       kTestShardHosts[0],
                                       CursorResponse(kTestNss, 1, {}, boost::none, initialPBRT)));
    params.setRemotes(std::move(cursors));
    params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
    params.setSort(change_stream_constants::kSortSpec);

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

    auto clientToken = makePostBatchResumeToken(Timestamp(42, 5));
    arm->setHighWaterMark(clientToken);
    ASSERT_BSONOBJ_EQ(clientToken, arm->getHighWaterMarkForClient());

    // Bound promise-based advancement at the segment end, which equals the promise below.
    arm->setPromisedSortKeyHighWaterMarkUpperBound(Timestamp(42, 9));

    // Schedule an empty response whose PBRT advances the remote's promised min sort key.
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    auto advancedPBRT = makePostBatchResumeToken(Timestamp(42, 9));
    std::vector<CursorResponse> responses;
    responses.emplace_back(
        kTestNss, CursorId(1), std::vector<BSONObj>{}, boost::none, advancedPBRT);
    scheduleNetworkResponses(std::move(responses));
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // The internal high water mark may advance from the promised sort key.
    ASSERT_BSONOBJ_EQ(advancedPBRT, arm->getHighWaterMark());

    // The client-visible high water mark must stay at the last concrete value.
    ASSERT_BSONOBJ_EQ(clientToken, arm->getHighWaterMarkForClient());
}

// When a promised sort key is below the configured upper bound (as promises are for
// ignore-removed-shards change streams reading an unbounded segment), an idle stream must keep
// advancing its post-batch resume token from the minimum promised sort key of the shards.
TEST_F(AsyncResultsMergerTest,
       GetHighWaterMarkForClientAdvancesFromPromisedSortKeysBeforeUpperBound) {
    AsyncResultsMergerParams params = AsyncResultsMergerTest::buildARMParamsForChangeStream();

    std::vector<RemoteCursor> cursors;
    auto initialPBRT = makePostBatchResumeToken(Timestamp(42, 1));
    cursors.push_back(makeRemoteCursor(kTestShardIds[0],
                                       kTestShardHosts[0],
                                       CursorResponse(kTestNss, 1, {}, boost::none, initialPBRT)));
    params.setRemotes(std::move(cursors));
    params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
    params.setSort(change_stream_constants::kSortSpec);

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

    auto clientToken = makePostBatchResumeToken(Timestamp(42, 5));
    arm->setHighWaterMark(clientToken);
    ASSERT_BSONOBJ_EQ(clientToken, arm->getHighWaterMarkForClient());

    // Promises below the bound may advance the client-visible high water mark.
    arm->setPromisedSortKeyHighWaterMarkUpperBound(Timestamp(42, 10));

    // Promise a sort key that is ahead of the current high water mark without returning any
    // documents, i.e. simulate idle shards.
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    auto advancedPBRT = makePostBatchResumeToken(Timestamp(42, 9));
    std::vector<CursorResponse> responses;
    responses.emplace_back(
        kTestNss, CursorId(1), std::vector<BSONObj>{}, boost::none, advancedPBRT);
    scheduleNetworkResponses(std::move(responses));
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_FALSE(arm->ready());

    // Both the internal and client-visible high water marks advance from the promised sort key.
    ASSERT_BSONOBJ_EQ(advancedPBRT, arm->getHighWaterMark());
    ASSERT_BSONOBJ_EQ(advancedPBRT, arm->getHighWaterMarkForClient());
}

// Raising the upper bound must let the client-visible high water mark catch up to the internal one,
// without ever regressing.
TEST_F(AsyncResultsMergerTest, ClientHighWaterMarkCatchesUpWhenUpperBoundIsRaised) {
    AsyncResultsMergerParams params = AsyncResultsMergerTest::buildARMParamsForChangeStream();

    std::vector<RemoteCursor> cursors;
    auto initialPBRT = makePostBatchResumeToken(Timestamp(42, 1));
    cursors.push_back(makeRemoteCursor(kTestShardIds[0],
                                       kTestShardHosts[0],
                                       CursorResponse(kTestNss, 1, {}, boost::none, initialPBRT)));
    params.setRemotes(std::move(cursors));
    params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
    params.setSort(change_stream_constants::kSortSpec);

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

    auto clientToken = makePostBatchResumeToken(Timestamp(42, 5));
    arm->setHighWaterMark(clientToken);
    arm->setPromisedSortKeyHighWaterMarkUpperBound(Timestamp(42, 8));

    // Idle shards promise a higher sort key. The client-visible value must not move while the
    // promise is at or above the bound.
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    auto advancedPBRT = makePostBatchResumeToken(Timestamp(42, 9));
    std::vector<CursorResponse> responses;
    responses.emplace_back(
        kTestNss, CursorId(1), std::vector<BSONObj>{}, boost::none, advancedPBRT);
    scheduleNetworkResponses(std::move(responses));
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_BSONOBJ_EQ(advancedPBRT, arm->getHighWaterMark());
    ASSERT_BSONOBJ_EQ(clientToken, arm->getHighWaterMarkForClient());

    // Once the bound is raised above the promise, the client-visible value catches up (never
    // regresses).
    arm->setPromisedSortKeyHighWaterMarkUpperBound(Timestamp(42, 10));
    ASSERT_BSONOBJ_EQ(advancedPBRT, arm->getHighWaterMarkForClient());
}

// An event token promised by a shard at exactly the bound must not be exposed, since the event
// itself still belongs to the next segment.
TEST_F(AsyncResultsMergerTest, EventTokenAtUpperBoundIsNotAdopted) {
    auto arm = buildARMWithInitialPromises({makePostBatchResumeToken(Timestamp(42, 1))});
    auto clientToken = makePostBatchResumeToken(Timestamp(42, 5));
    arm->setHighWaterMark(clientToken);
    arm->setPromisedSortKeyHighWaterMarkUpperBound(Timestamp(42, 9));

    auto promisedEventToken = makeResumeToken(Timestamp(42, 9), UUID::gen(), BSON("_id" << 1));
    advanceWithPbrt(arm, promisedEventToken);

    ASSERT_BSONOBJ_EQ(promisedEventToken, arm->getHighWaterMark());
    ASSERT_BSONOBJ_EQ(clientToken, arm->getHighWaterMarkForClient());
}

// A high-water-mark token at exactly the bound is safe in principle, but is excluded so that the
// single comparison rule (cluster time < bound) covers both token types.
TEST_F(AsyncResultsMergerTest, HighWaterMarkTokenAtUpperBoundIsNotAdopted) {
    auto arm = buildARMWithInitialPromises({makePostBatchResumeToken(Timestamp(42, 1))});
    auto clientToken = makePostBatchResumeToken(Timestamp(42, 5));
    arm->setHighWaterMark(clientToken);
    arm->setPromisedSortKeyHighWaterMarkUpperBound(Timestamp(42, 9));

    auto promisedHwmToken = makePostBatchResumeToken(Timestamp(42, 9));
    advanceWithPbrt(arm, promisedHwmToken);

    ASSERT_BSONOBJ_EQ(promisedHwmToken, arm->getHighWaterMark());
    ASSERT_BSONOBJ_EQ(clientToken, arm->getHighWaterMarkForClient());
}

// Both token types are adopted when their cluster time is below the bound. The comparison must be
// on cluster time, not on the sort-key ordering of the token type.
TEST_F(AsyncResultsMergerTest, TokensBeforeUpperBoundAreAdoptedRegardlessOfTokenType) {
    auto arm = buildARMWithInitialPromises({makePostBatchResumeToken(Timestamp(42, 1))});
    arm->setHighWaterMark(makePostBatchResumeToken(Timestamp(42, 2)));
    arm->setPromisedSortKeyHighWaterMarkUpperBound(Timestamp(42, 10));

    auto promisedEventToken = makeResumeToken(Timestamp(42, 8), UUID::gen(), BSON("_id" << 1));
    advanceWithPbrt(arm, promisedEventToken);
    ASSERT_BSONOBJ_EQ(promisedEventToken, arm->getHighWaterMarkForClient());

    auto promisedHwmToken = makePostBatchResumeToken(Timestamp(42, 9));
    advanceWithPbrt(arm, promisedHwmToken);
    ASSERT_BSONOBJ_EQ(promisedHwmToken, arm->getHighWaterMarkForClient());
}

// Lowering the bound below the current client high water mark must not roll it back, and must not
// allow any further promise-based advancement.
TEST_F(AsyncResultsMergerTest, LoweringUpperBoundBelowClientHighWaterMarkDoesNotRegressIt) {
    auto arm = buildARMWithInitialPromises({makePostBatchResumeToken(Timestamp(42, 1))});
    auto clientToken = makePostBatchResumeToken(Timestamp(42, 9));
    arm->setHighWaterMark(clientToken);

    arm->setPromisedSortKeyHighWaterMarkUpperBound(Timestamp(42, 5));
    advanceWithPbrt(arm, makePostBatchResumeToken(Timestamp(42, 20)));

    ASSERT_BSONOBJ_EQ(makePostBatchResumeToken(Timestamp(42, 20)), arm->getHighWaterMark());
    ASSERT_BSONOBJ_EQ(clientToken, arm->getHighWaterMarkForClient());
}

// Clearing the bound restores unbounded adoption and lets the client high water mark catch up.
TEST_F(AsyncResultsMergerTest, ClearingUpperBoundRestoresUnboundedAdoption) {
    auto arm = buildARMWithInitialPromises({makePostBatchResumeToken(Timestamp(42, 1))});
    auto clientToken = makePostBatchResumeToken(Timestamp(42, 5));
    arm->setHighWaterMark(clientToken);
    arm->setPromisedSortKeyHighWaterMarkUpperBound(Timestamp(42, 8));

    auto promisedToken = makePostBatchResumeToken(Timestamp(42, 9));
    advanceWithPbrt(arm, promisedToken);
    ASSERT_BSONOBJ_EQ(clientToken, arm->getHighWaterMarkForClient());

    arm->setPromisedSortKeyHighWaterMarkUpperBound(boost::none);
    ASSERT_BSONOBJ_EQ(promisedToken, arm->getHighWaterMarkForClient());
}

// The client high water mark starts at the minimum promise across remotes and must not regress when
// the bound is moved below that minimum.
TEST_F(AsyncResultsMergerTest, MultipleRemotesHonorMinPromiseAndUpperBound) {
    auto arm = buildARMWithInitialPromises(
        {makePostBatchResumeToken(Timestamp(42, 5)), makePostBatchResumeToken(Timestamp(42, 20))});
    arm->setPromisedSortKeyHighWaterMarkUpperBound(Timestamp(42, 10));

    auto minToken = makePostBatchResumeToken(Timestamp(42, 5));
    ASSERT_BSONOBJ_EQ(minToken, arm->getHighWaterMarkForClient());

    arm->setPromisedSortKeyHighWaterMarkUpperBound(Timestamp(42, 4));
    ASSERT_BSONOBJ_EQ(minToken, arm->getHighWaterMarkForClient());
}

// An internal high water mark that was adopted at or after the bound (needed for segment boundary
// detection) must never leak into the client-visible value.
TEST_F(AsyncResultsMergerTest,
       GetHighWaterMarkForClientDoesNotLeakInternalHighWaterMarkAtOrAfterBound) {
    auto arm = buildARMWithInitialPromises({makePostBatchResumeToken(Timestamp(42, 1))});
    auto clientToken = makePostBatchResumeToken(Timestamp(42, 5));
    arm->setHighWaterMark(clientToken);
    arm->setPromisedSortKeyHighWaterMarkUpperBound(Timestamp(42, 10));

    auto beyondBound = makePostBatchResumeToken(Timestamp(42, 20));
    advanceWithPbrt(arm, beyondBound);

    ASSERT_BSONOBJ_EQ(beyondBound, arm->getHighWaterMark());
    ASSERT_BSONOBJ_EQ(clientToken, arm->getHighWaterMarkForClient());
}

// Repeated empty batches advance the client high water mark stepwise until a promise reaches the
// bound, then stop, while the internal high water mark continues.
TEST_F(AsyncResultsMergerTest, EmptyBatchesAdvanceClientHighWaterMarkStepwiseUntilBound) {
    auto arm = buildARMWithInitialPromises({makePostBatchResumeToken(Timestamp(42, 1))});
    arm->setHighWaterMark(makePostBatchResumeToken(Timestamp(42, 2)));
    arm->setPromisedSortKeyHighWaterMarkUpperBound(Timestamp(42, 10));

    auto p4 = makePostBatchResumeToken(Timestamp(42, 4));
    advanceWithPbrt(arm, p4);
    ASSERT_BSONOBJ_EQ(p4, arm->getHighWaterMark());
    ASSERT_BSONOBJ_EQ(p4, arm->getHighWaterMarkForClient());

    auto p6 = makePostBatchResumeToken(Timestamp(42, 6));
    advanceWithPbrt(arm, p6);
    ASSERT_BSONOBJ_EQ(p6, arm->getHighWaterMark());
    ASSERT_BSONOBJ_EQ(p6, arm->getHighWaterMarkForClient());

    auto p12 = makePostBatchResumeToken(Timestamp(42, 12));
    advanceWithPbrt(arm, p12);
    ASSERT_BSONOBJ_EQ(p12, arm->getHighWaterMark());
    ASSERT_BSONOBJ_EQ(p6, arm->getHighWaterMarkForClient());
}

// Undo must restore promise-derived progress made below the bound, not the value from before the
// bounded segment started.
TEST_F(AsyncResultsMergerTest, UndoNextReadyRestoresPromiseProgressBelowUpperBound) {
    auto arm = buildARMWithInitialPromises({makePostBatchResumeToken(Timestamp(42, 1))});
    arm->setHighWaterMark(makePostBatchResumeToken(Timestamp(42, 5)));
    arm->setPromisedSortKeyHighWaterMarkUpperBound(Timestamp(42, 20));
    arm->enableUndoNextReadyMode();

    auto promiseToken = makePostBatchResumeToken(Timestamp(42, 9));
    advanceWithPbrt(arm, promiseToken);
    ASSERT_BSONOBJ_EQ(promiseToken, arm->getHighWaterMarkForClient());

    auto eventToken = makePostBatchResumeToken(Timestamp(42, 15));
    auto doc = BSON("_id" << eventToken << "$sortKey" << BSON_ARRAY(eventToken) << "value" << 1);
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    std::vector<CursorResponse> responses;
    responses.emplace_back(
        kTestNss, CursorId(1), std::vector<BSONObj>{doc}, boost::none, eventToken);
    scheduleNetworkResponses(std::move(responses));
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(doc, *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_BSONOBJ_EQ(eventToken, arm->getHighWaterMarkForClient());

    arm->undoNextReady();
    ASSERT_BSONOBJ_EQ(promiseToken, arm->getHighWaterMark());
    ASSERT_BSONOBJ_EQ(promiseToken, arm->getHighWaterMarkForClient());
}

// A shard's promised sort key can be the resume token of a control event that the change stream
// swallows internally (e.g. namespacePlacementChanged). Such a token is not resumable by the
// client, so it must never be adopted into the high water mark / PBRT. This is the deterministic
// unit-level reproducer for the destination-cluster-auditor failure.
TEST_F(AsyncResultsMergerTest, PromisedControlEventResumeTokenDoesNotLeakIntoHighWaterMark) {
    AsyncResultsMergerParams params = AsyncResultsMergerTest::buildARMParamsForChangeStream();

    auto initialPBRT = makePostBatchResumeToken(Timestamp(42, 1));
    std::vector<RemoteCursor> cursors;
    cursors.push_back(makeRemoteCursor(kTestShardIds[0],
                                       kTestShardHosts[0],
                                       CursorResponse(kTestNss, 1, {}, boost::none, initialPBRT)));
    params.setRemotes(std::move(cursors));

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/true);

    // An *event* resume token for a control event, also promised by the shard as its PBRT.
    auto controlEventToken = makeResumeToken(Timestamp(42, 5), UUID::gen(), BSON("_id" << 1));
    auto controlEventDoc =
        BSON("_id" << controlEventToken << "$sortKey" << BSON_ARRAY(controlEventToken)
                   << Document::metaFieldChangeStreamControlEvent << 1 << "value" << "control");

    // First response: the control event is the only document and the PBRT is its event token.
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    std::vector<CursorResponse> responses;
    responses.emplace_back(kTestNss,
                           CursorId(1),
                           std::vector<BSONObj>{controlEventDoc},
                           boost::none,
                           controlEventToken);
    scheduleNetworkResponses(std::move(responses));
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Consume the control event. Its token must be degraded to a high-water-mark token.
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(controlEventDoc, *unittest::assertGet(arm->nextReady()).getResult());
    auto expectedHighWaterMark = makePostBatchResumeToken(Timestamp(42, 5));
    ASSERT_BSONOBJ_EQ(expectedHighWaterMark, arm->getHighWaterMark());

    // Second response: empty batch whose PBRT still points at the swallowed control event.
    readyEvent = unittest::assertGet(arm->nextEvent());
    responses.clear();
    responses.emplace_back(
        kTestNss, CursorId(1), std::vector<BSONObj>{}, boost::none, controlEventToken);
    scheduleNetworkResponses(std::move(responses));
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_FALSE(arm->ready());

    // The control-event token must not be adopted from the promised sort key.
    ASSERT_BSONOBJ_EQ(expectedHighWaterMark, arm->getHighWaterMark());
}

TEST_F(AsyncResultsMergerTest, UndoNextReadyRestoresClientHighWaterMark) {
    AsyncResultsMergerParams params = AsyncResultsMergerTest::buildARMParamsForChangeStream();

    auto initialPBRT = makePostBatchResumeToken(Timestamp(1, 1));
    std::vector<RemoteCursor> cursors;
    cursors.push_back(makeRemoteCursor(kTestShardIds[0],
                                       kTestShardHosts[0],
                                       CursorResponse(kTestNss, 1, {}, boost::none, initialPBRT)));
    params.setRemotes(std::move(cursors));
    params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
    params.setSort(change_stream_constants::kSortSpec);

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);
    arm->setHighWaterMark(initialPBRT);
    arm->setPromisedSortKeyHighWaterMarkUpperBound(Timestamp());
    arm->enableUndoNextReadyMode();

    auto readyEvent = unittest::assertGet(arm->nextEvent());

    auto docPBRT = makePostBatchResumeToken(Timestamp(42, 1));
    auto doc = BSON("_id" << docPBRT << "$sortKey" << BSON_ARRAY(docPBRT) << "value" << 1);
    std::vector<CursorResponse> responses;
    responses.emplace_back(kTestNss, CursorId(0), std::vector<BSONObj>{doc}, boost::none, docPBRT);
    scheduleNetworkResponses(std::move(responses));
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(doc, *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_BSONOBJ_EQ(docPBRT, arm->getHighWaterMarkForClient());

    // Undo the last result. Both the internal and client high water marks must revert.
    arm->undoNextReady();
    ASSERT_BSONOBJ_EQ(initialPBRT, arm->getHighWaterMark());
    ASSERT_BSONOBJ_EQ(initialPBRT, arm->getHighWaterMarkForClient());
}

// Two users share the undo mode: one disabling it does not take it away from the other.
TEST_F(AsyncResultsMergerTest, UndoModeStaysOnWhileAnotherUserNeedsIt) {
    AsyncResultsMergerParams params = AsyncResultsMergerTest::buildARMParamsForChangeStream();

    auto initialPBRT = makePostBatchResumeToken(Timestamp(1, 1));
    std::vector<RemoteCursor> cursors;
    cursors.push_back(makeRemoteCursor(kTestShardIds[0],
                                       kTestShardHosts[0],
                                       CursorResponse(kTestNss, 1, {}, boost::none, initialPBRT)));
    params.setRemotes(std::move(cursors));
    params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
    params.setSort(change_stream_constants::kSortSpec);

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);
    arm->setHighWaterMark(initialPBRT);
    arm->setPromisedSortKeyHighWaterMarkUpperBound(Timestamp());
    // Two users of the undo mode.
    arm->enableUndoNextReadyMode();
    arm->enableUndoNextReadyMode();

    auto readyEvent = unittest::assertGet(arm->nextEvent());
    auto docPBRT = makePostBatchResumeToken(Timestamp(42, 1));
    auto doc = BSON("_id" << docPBRT << "$sortKey" << BSON_ARRAY(docPBRT) << "value" << 1);
    std::vector<CursorResponse> responses;
    responses.emplace_back(kTestNss, CursorId(0), std::vector<BSONObj>{doc}, boost::none, docPBRT);
    scheduleNetworkResponses(std::move(responses));
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(doc, *unittest::assertGet(arm->nextReady()).getResult());

    arm->disableUndoNextReadyMode();

    arm->undoNextReady();
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(doc, *unittest::assertGet(arm->nextReady()).getResult());
}

// The undo mode ends with its last user.
DEATH_TEST_REGEX_F(AsyncResultsMergerTestDeathTest,
                   UndoModeEndsWithItsLastUser,
                   "Tripwire assertion.*11057500") {
    AsyncResultsMergerParams params = AsyncResultsMergerTest::buildARMParamsForChangeStream();

    auto initialPBRT = makePostBatchResumeToken(Timestamp(1, 1));
    std::vector<RemoteCursor> cursors;
    cursors.push_back(makeRemoteCursor(kTestShardIds[0],
                                       kTestShardHosts[0],
                                       CursorResponse(kTestNss, 1, {}, boost::none, initialPBRT)));
    params.setRemotes(std::move(cursors));
    params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
    params.setSort(change_stream_constants::kSortSpec);

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);
    arm->setHighWaterMark(initialPBRT);
    arm->setPromisedSortKeyHighWaterMarkUpperBound(Timestamp());
    // Two users of the undo mode.
    arm->enableUndoNextReadyMode();
    arm->enableUndoNextReadyMode();

    auto readyEvent = unittest::assertGet(arm->nextEvent());
    auto docPBRT = makePostBatchResumeToken(Timestamp(42, 1));
    auto doc = BSON("_id" << docPBRT << "$sortKey" << BSON_ARRAY(docPBRT) << "value" << 1);
    std::vector<CursorResponse> responses;
    responses.emplace_back(kTestNss, CursorId(0), std::vector<BSONObj>{doc}, boost::none, docPBRT);
    scheduleNetworkResponses(std::move(responses));
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(doc, *unittest::assertGet(arm->nextReady()).getResult());

    arm->disableUndoNextReadyMode();
    arm->disableUndoNextReadyMode();

    ASSERT_THROWS_CODE(arm->undoNextReady(), AssertionException, 11057500);
}

TEST_F(AsyncResultsMergerTest, SetHighWaterMarkDoesNotRegressClientHighWaterMark) {
    AsyncResultsMergerParams params = AsyncResultsMergerTest::buildARMParamsForChangeStream();

    auto initialPBRT = makePostBatchResumeToken(Timestamp(1, 1));
    std::vector<RemoteCursor> cursors;
    cursors.push_back(makeRemoteCursor(kTestShardIds[0],
                                       kTestShardHosts[0],
                                       CursorResponse(kTestNss, 1, {}, boost::none, initialPBRT)));
    params.setRemotes(std::move(cursors));
    params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
    params.setSort(change_stream_constants::kSortSpec);

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);
    arm->setHighWaterMark(initialPBRT);
    arm->setPromisedSortKeyHighWaterMarkUpperBound(Timestamp());

    // Return a document and advance the client-visible high water mark.
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    auto docPBRT = makePostBatchResumeToken(Timestamp(42, 1));
    auto doc = BSON("_id" << docPBRT << "$sortKey" << BSON_ARRAY(docPBRT) << "value" << 1);
    std::vector<CursorResponse> responses;
    responses.emplace_back(kTestNss, CursorId(0), std::vector<BSONObj>{doc}, boost::none, docPBRT);
    scheduleNetworkResponses(std::move(responses));
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(doc, *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_BSONOBJ_EQ(docPBRT, arm->getHighWaterMarkForClient());

    // Attempt to roll the internal high water mark back below the client-visible value.
    auto lowerToken = makePostBatchResumeToken(Timestamp(2, 1));
    arm->setHighWaterMark(lowerToken);

    // The internal high water mark must be clamped, and the client-visible value must not move.
    ASSERT_BSONOBJ_EQ(docPBRT, arm->getHighWaterMark());
    ASSERT_BSONOBJ_EQ(docPBRT, arm->getHighWaterMarkForClient());
}

TEST_F(AsyncResultsMergerTest, HandleControlEventsWithUniqueTimestamps) {
    AsyncResultsMergerParams params = AsyncResultsMergerTest::buildARMParamsForChangeStream();

    std::vector<RemoteCursor> cursors;
    auto initialPBRT = makePostBatchResumeToken(Timestamp(23, 23));
    cursors.push_back(makeRemoteCursor(kTestShardIds[0],
                                       kTestShardHosts[0],
                                       CursorResponse(kTestNss, 1, {}, boost::none, initialPBRT)));
    params.setRemotes(std::move(cursors));

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/true);

    const std::vector<BSONObj> pbrts = {
        makePostBatchResumeToken(Timestamp(42, 1)),
        makePostBatchResumeToken(Timestamp(42, 2)),
        makePostBatchResumeToken(Timestamp(42, 3)),
        makePostBatchResumeToken(Timestamp(42, 4)),
        makePostBatchResumeToken(Timestamp(42, 5)),
        makePostBatchResumeToken(Timestamp(42, 6)),
        makePostBatchResumeToken(Timestamp(42, 7)),
    };

    // All events following have unique timestamps.
    const std::vector<BSONObj> batch = {
        BSON("_id" << pbrts[0] << "$sortKey" << BSON_ARRAY(pbrts[0]) << "value" << 1),
        BSON("_id" << pbrts[1] << "$sortKey" << BSON_ARRAY(pbrts[1]) << "value" << 2),
        BSON("_id" << pbrts[2] << "$sortKey" << BSON_ARRAY(pbrts[2])
                   << Document::metaFieldChangeStreamControlEvent << 1 << "value"
                   << "control1"),
        BSON("_id" << pbrts[3] << "$sortKey" << BSON_ARRAY(pbrts[3]) << "value" << 3),
        BSON("_id" << pbrts[4] << "$sortKey" << BSON_ARRAY(pbrts[4])
                   << Document::metaFieldChangeStreamControlEvent << 1 << "value"
                   << "control2"),
        BSON("_id" << pbrts[5] << "$sortKey" << BSON_ARRAY(pbrts[5]) << "value" << 4),
        BSON("_id" << pbrts[6] << "$sortKey" << BSON_ARRAY(pbrts[6]) << "value" << 5),
    };

    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // Deliver response.
    std::vector<CursorResponse> responses;
    responses.emplace_back(kTestNss, CursorId(1), batch, boost::none, pbrts.back());

    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Still expect the initial high water mark.
    ASSERT_BSONOBJ_EQ(initialPBRT, arm->getHighWaterMark());

    for (std::size_t i = 0; i < batch.size(); ++i) {
        ASSERT_TRUE(arm->ready());
        ASSERT_BSONOBJ_EQ(batch[i], *unittest::assertGet(arm->nextReady()).getResult());
        ASSERT_BSONOBJ_EQ(pbrts[i], arm->getHighWaterMark());
    }

    ASSERT_FALSE(arm->ready());
    ASSERT_BSONOBJ_EQ(pbrts.back(), arm->getHighWaterMark());
}

TEST_F(AsyncResultsMergerTest, HandleControlEventsWithNonUniqueTimestamps) {
    AsyncResultsMergerParams params = AsyncResultsMergerTest::buildARMParamsForChangeStream();

    std::vector<RemoteCursor> cursors;
    auto initialPBRT = makePostBatchResumeToken(Timestamp(23, 23));
    cursors.push_back(makeRemoteCursor(kTestShardIds[0],
                                       kTestShardHosts[0],
                                       CursorResponse(kTestNss, 1, {}, boost::none, initialPBRT)));
    params.setRemotes(std::move(cursors));

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/true);

    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // The followings events do not have unique timestamps.
    const std::vector<BSONObj> pbrts = {
        makePostBatchResumeToken(Timestamp(42, 1)),
        makePostBatchResumeToken(Timestamp(42, 2)),
        makePostBatchResumeToken(Timestamp(42, 2)),
        makePostBatchResumeToken(Timestamp(42, 3)),
        makePostBatchResumeToken(Timestamp(42, 3)),
        makePostBatchResumeToken(Timestamp(42, 4)),
        makePostBatchResumeToken(Timestamp(42, 5)),
        makePostBatchResumeToken(Timestamp(42, 5)),
        makePostBatchResumeToken(Timestamp(42, 5)),
    };

    // The control events following have timestamps identical to another event.
    const std::vector<BSONObj> batch = {
        BSON("_id" << pbrts[0] << "$sortKey" << BSON_ARRAY(pbrts[0]) << "value" << 1),
        BSON("_id" << pbrts[1] << "$sortKey" << BSON_ARRAY(pbrts[1]) << "value" << 2),
        BSON("_id" << pbrts[2] << "$sortKey" << BSON_ARRAY(pbrts[2])
                   << Document::metaFieldChangeStreamControlEvent << 1 << "value"
                   << "control1"),
        BSON("_id" << pbrts[3] << "$sortKey" << BSON_ARRAY(pbrts[3]) << "value" << 3),
        BSON("_id" << pbrts[4] << "$sortKey" << BSON_ARRAY(pbrts[4])
                   << Document::metaFieldChangeStreamControlEvent << 1 << "value"
                   << "control2"),
        BSON("_id" << pbrts[5] << "$sortKey" << BSON_ARRAY(pbrts[5]) << "value" << 4),
        BSON("_id" << pbrts[6] << "$sortKey" << BSON_ARRAY(pbrts[6]) << "value" << 5),
        BSON("_id" << pbrts[7] << "$sortKey" << BSON_ARRAY(pbrts[7])
                   << Document::metaFieldChangeStreamControlEvent << 1 << "value" << "control3"),
        BSON("_id" << pbrts[8] << "$sortKey" << BSON_ARRAY(pbrts[8])
                   << Document::metaFieldChangeStreamControlEvent << 1 << "value" << "control4"),
    };

    // Deliver response.
    std::vector<CursorResponse> responses;
    responses.emplace_back(kTestNss, CursorId(1), batch, boost::none, pbrts.back());

    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Still expect the initial high water mark.
    ASSERT_BSONOBJ_EQ(initialPBRT, arm->getHighWaterMark());

    ASSERT_TRUE(arm->ready());

    for (std::size_t i = 0; i < batch.size(); ++i) {
        ASSERT_TRUE(arm->ready());
        ASSERT_BSONOBJ_EQ(batch[i], *unittest::assertGet(arm->nextReady()).getResult());
        ASSERT_BSONOBJ_EQ(pbrts[i], arm->getHighWaterMark());
    }

    ASSERT_FALSE(arm->ready());
    ASSERT_BSONOBJ_EQ(pbrts.back(), arm->getHighWaterMark());
}

DEATH_TEST_REGEX_F(AsyncResultsMergerTestDeathTest,
                   MakePBRTGoBackInTime,
                   "Tripwire assertion.*10359104") {
    AsyncResultsMergerParams params = AsyncResultsMergerTest::buildARMParamsForChangeStream();

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    params.setRemotes(std::move(cursors));

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // Deliver response.
    std::vector<CursorResponse> responses;
    auto pbrtLow = makePostBatchResumeToken(Timestamp(42, 1));
    auto pbrtHigh = makePostBatchResumeToken(Timestamp(42, 2));

    std::vector<BSONObj> batch1 = {
        BSON("_id" << pbrtHigh << "$sortKey" << BSON_ARRAY(pbrtHigh) << "value" << 1),
    };
    responses.emplace_back(kTestNss, CursorId(1), batch1, boost::none, pbrtHigh);

    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_TRUE(arm->ready());

    ASSERT_BSONOBJ_EQ(BSON("_id" << pbrtHigh << "$sortKey" << BSON_ARRAY(pbrtHigh) << "value" << 1),
                      *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_BSONOBJ_EQ(pbrtHigh, arm->getHighWaterMark());

    // Intentionally schedule a response with a lower PBRT. This will crash the ARM.
    readyEvent = unittest::assertGet(arm->nextEvent());

    std::vector<BSONObj> batch2 = {
        BSON("_id" << pbrtLow << "$sortKey" << BSON_ARRAY(pbrtLow) << "value" << 1),
    };
    responses.clear();
    responses.emplace_back(kTestNss, CursorId(1), batch2, boost::none, pbrtLow);

    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_TRUE(arm->ready());
    ASSERT_THROWS_CODE(
        *unittest::assertGet(arm->nextReady()).getResult(), AssertionException, 10359104);
}

TEST_F(AsyncResultsMergerTest, CompoundSortKey) {
    BSONObj findCmd = fromjson("{find: 'testcoll', sort: {a: -1, b: 1}}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 5, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 6, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[2], kTestShardHosts[2], CursorResponse(kTestNss, 7, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    // Schedule requests.
    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // Deliver responses.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1 = {fromjson("{$sortKey: [5, 9]}"), fromjson("{$sortKey: [4, 20]}")};
    responses.emplace_back(kTestNss, CursorId(0), batch1);
    std::vector<BSONObj> batch2 = {fromjson("{$sortKey: [10, 11]}"),
                                   fromjson("{$sortKey: [4, 4]}")};
    responses.emplace_back(kTestNss, CursorId(0), batch2);
    std::vector<BSONObj> batch3 = {fromjson("{$sortKey: [10, 12]}"),
                                   fromjson("{$sortKey: [5, 9]}")};
    responses.emplace_back(kTestNss, CursorId(0), batch3);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // ARM returns all results in sorted order.
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(arm->remotesExhausted());
    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [10, 11]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [10, 12]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [5, 9]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [5, 9]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [4, 4]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{$sortKey: [4, 20]}"),
                      *unittest::assertGet(arm->nextReady()).getResult());

    // After returning all the buffered results, the ARM returns EOF immediately because both shards
    // cursors were exhausted.
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
}

TEST_F(AsyncResultsMergerTest, SortedButNoSortKey) {
    BSONObj findCmd = fromjson("{find: 'testcoll', sort: {a: -1, b: 1}}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // Parsing the batch results in an error because the sort key is missing.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1 = {fromjson("{a: 2, b: 1}"), fromjson("{a: 1, b: 2}")};
    responses.emplace_back(kTestNss, CursorId(1), batch1);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_TRUE(arm->ready());
    auto statusWithNext = arm->nextReady();
    ASSERT(!statusWithNext.isOK());
    ASSERT_EQ(statusWithNext.getStatus().code(), ErrorCodes::InternalError);

    // Required to kill the 'arm' on error before destruction.
    arm->kill(operationContext()).wait();
}

TEST_F(AsyncResultsMergerTest, HasFirstBatch) {
    std::vector<BSONObj> firstBatch = {
        fromjson("{_id: 1}"), fromjson("{_id: 2}"), fromjson("{_id: 3}")};
    std::vector<RemoteCursor> cursors;
    cursors.push_back(makeRemoteCursor(
        kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 5, std::move(firstBatch))));
    auto arm = makeARMFromExistingCursors(std::move(cursors));
    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());

    // Because there was firstBatch, ARM is immediately ready to return results.
    ASSERT_TRUE(arm->ready());

    // Because the cursorId was not zero, ARM is not exhausted.
    ASSERT_FALSE(arm->remotesExhausted());

    // ARM returns the correct results.
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 2}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 3}"), *unittest::assertGet(arm->nextReady()).getResult());

    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());

    // Now that the firstBatch results have been returned, ARM must wait for further results.
    ASSERT_FALSE(arm->ready());

    // Schedule requests.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // Before any responses are delivered, ARM is not ready to return results.
    ASSERT_FALSE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    // Shard responds; the handleBatchResponse callbacks are run and ARM's remotes get updated.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {fromjson("{_id: 4}"), fromjson("{_id: 5}"), fromjson("{_id: 6}")};
    responses.emplace_back(kTestNss, CursorId(0), batch);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());

    // Now that the responses have been delivered, ARM is ready to return results.
    ASSERT_TRUE(arm->ready());

    // Because the response contained a cursorId of 0, ARM marked the remote as exhausted.
    ASSERT_TRUE(arm->remotesExhausted());

    // ARM returns the correct results.
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 4}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 5}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 6}"), *unittest::assertGet(arm->nextReady()).getResult());

    // After returning all the buffered results, ARM returns EOF immediately because the cursor was
    // exhausted.
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());
}

TEST_F(AsyncResultsMergerTest, OneShardHasInitialBatchOtherShardExhausted) {
    std::vector<BSONObj> firstBatch = {
        fromjson("{_id: 1}"), fromjson("{_id: 2}"), fromjson("{_id: 3}")};
    std::vector<RemoteCursor> cursors;
    cursors.push_back(makeRemoteCursor(
        kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 5, std::move(firstBatch))));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 0, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));
    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());

    // Because there was firstBatch, ARM is immediately ready to return results.
    ASSERT_TRUE(arm->ready());

    // Because one of the remotes' cursorId was not zero, ARM is not exhausted.
    ASSERT_FALSE(arm->remotesExhausted());

    // ARM returns the correct results.
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 2}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 3}"), *unittest::assertGet(arm->nextReady()).getResult());

    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());

    // Now that the firstBatch results have been returned, ARM must wait for further results.
    ASSERT_FALSE(arm->ready());

    // Schedule requests.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // Before any responses are delivered, ARM is not ready to return results.
    ASSERT_FALSE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    // Shard responds; the handleBatchResponse callbacks are run and ARM's remotes get updated.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {fromjson("{_id: 4}"), fromjson("{_id: 5}"), fromjson("{_id: 6}")};
    responses.emplace_back(kTestNss, CursorId(0), batch);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());

    // Now that the responses have been delivered, ARM is ready to return results.
    ASSERT_TRUE(arm->ready());

    // Because the response contained a cursorId of 0, ARM marked the remote as exhausted.
    ASSERT_TRUE(arm->remotesExhausted());

    // ARM returns the correct results.
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 4}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 5}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 6}"), *unittest::assertGet(arm->nextReady()).getResult());

    // After returning all the buffered results, ARM returns EOF immediately because the cursor was
    // exhausted.
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());
}

TEST_F(AsyncResultsMergerTest, StreamResultsFromOneShardIfOtherDoesntRespond) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 2, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // Both shards respond with the first batch.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1 = {fromjson("{_id: 1}"), fromjson("{_id: 2}")};
    responses.emplace_back(kTestNss, CursorId(1), batch1);
    std::vector<BSONObj> batch2 = {fromjson("{_id: 3}"), fromjson("{_id: 4}")};
    responses.emplace_back(kTestNss, CursorId(2), batch2);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 2}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 3}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 4}"), *unittest::assertGet(arm->nextReady()).getResult());

    ASSERT_FALSE(arm->ready());
    readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // When we ask the shards for their next batch, the first shard responds and the second shard
    // never responds.
    responses.clear();
    std::vector<BSONObj> batch3 = {fromjson("{_id: 5}"), fromjson("{_id: 6}")};
    responses.emplace_back(kTestNss, CursorId(1), batch3);
    scheduleNetworkResponses(std::move(responses));
    blackHoleNextRequest();

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 5}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 6}"), *unittest::assertGet(arm->nextReady()).getResult());

    ASSERT_FALSE(arm->ready());
    readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // We can continue to return results from first shard, while second shard remains unresponsive.
    responses.clear();
    std::vector<BSONObj> batch4 = {fromjson("{_id: 7}"), fromjson("{_id: 8}")};
    responses.emplace_back(kTestNss, CursorId(0), batch4);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 7}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 8}"), *unittest::assertGet(arm->nextReady()).getResult());

    auto killFuture = arm->kill(operationContext());
    shutdownExecutor();
    killFuture.wait();
}

TEST_F(AsyncResultsMergerTest, ErrorOnMismatchedCursorIds) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 123, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {fromjson("{_id: 4}"), fromjson("{_id: 5}"), fromjson("{_id: 6}")};
    responses.emplace_back(kTestNss, CursorId(456), batch);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());

    ASSERT_TRUE(arm->ready());
    auto statusWithNext = arm->nextReady();
    ASSERT(!statusWithNext.isOK());
    ASSERT_EQ(statusWithNext.getStatus().code(), ErrorCodes::BadValue);
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());

    // Required to kill the 'arm' on error before destruction.
    arm->kill(operationContext()).wait();
}

TEST_F(AsyncResultsMergerTest, BadResponseReceivedFromShard) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 123, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 456, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[2], kTestShardHosts[2], CursorResponse(kTestNss, 789, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    std::vector<BSONObj> batch1 = {fromjson("{_id: 1}"), fromjson("{_id: 2}")};
    BSONObj response1 = CursorResponse(kTestNss, CursorId(123), batch1)
                            .toBSON(CursorResponse::ResponseType::SubsequentResponse);
    BSONObj response2 = fromjson("{foo: 'bar'}");
    std::vector<BSONObj> batch3 = {fromjson("{_id: 4}"), fromjson("{_id: 5}")};
    BSONObj response3 = CursorResponse(kTestNss, CursorId(789), batch3)
                            .toBSON(CursorResponse::ResponseType::SubsequentResponse);
    scheduleNetworkResponseObjs({response1, response2, response3});
    runReadyCallbacks();

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    auto statusWithNext = arm->nextReady();
    ASSERT(!statusWithNext.isOK());

    // Required to kill the 'arm' on error before destruction.
    arm->kill(operationContext()).wait();
}

TEST_F(AsyncResultsMergerTest, ErrorReceivedFromShard) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 2, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[2], kTestShardHosts[2], CursorResponse(kTestNss, 3, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1 = {fromjson("{_id: 1}"), fromjson("{_id: 2}")};
    responses.emplace_back(kTestNss, CursorId(1), batch1);
    std::vector<BSONObj> batch2 = {fromjson("{_id: 3}"), fromjson("{_id: 4}")};
    responses.emplace_back(kTestNss, CursorId(2), batch2);
    scheduleNetworkResponses(std::move(responses));

    scheduleErrorResponse(executor::RemoteCommandResponse::make_forTest(
        Status(ErrorCodes::BadValue, "bad thing happened")));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());

    ASSERT_TRUE(arm->ready());
    auto statusWithNext = arm->nextReady();
    ASSERT(!statusWithNext.isOK());
    ASSERT_EQ(statusWithNext.getStatus().code(), ErrorCodes::BadValue);
    ASSERT_EQ(statusWithNext.getStatus().reason(), "bad thing happened");
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());

    // Required to kill the 'arm' on error before destruction.
    arm->kill(operationContext()).wait();
}

TEST_F(AsyncResultsMergerTest, ErrorCantScheduleEventBeforeLastSignaled) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // Error to call nextEvent()() before the previous event is signaled.
    ASSERT_NOT_OK(arm->nextEvent().getStatus());

    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {fromjson("{_id: 1}"), fromjson("{_id: 2}")};
    responses.emplace_back(kTestNss, CursorId(0), batch);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 2}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());

    // Required to kill the 'arm' on error before destruction.
    arm->kill(operationContext()).wait();
}

TEST_F(AsyncResultsMergerTest, NextEventAfterTaskExecutorShutdown) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    shutdownExecutor();
    ASSERT_EQ(ErrorCodes::ShutdownInProgress, arm->nextEvent().getStatus());
    arm->kill(operationContext()).wait();
}

TEST_F(AsyncResultsMergerTest, KillAfterTaskExecutorShutdownWithOutstandingBatches) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    // Make a request to the shard that will never get answered.
    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());
    blackHoleNextRequest();

    // Executor shuts down before a response is received.
    shutdownExecutor();
    auto killFuture = arm->kill(operationContext());
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());
    killFuture.wait();

    // Ensure that the executor finishes all of the outstanding callbacks before the ARM is freed.
    executor()->join();
}

TEST_F(AsyncResultsMergerTest, KillNoBatchesRequested) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    auto killFuture = arm->kill(operationContext());
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());
    assertKillCursorsCmdHasCursorId(getNthPendingRequest(0u).cmdObj, 1);

    // Killed cursors are considered ready, but return an error when you try to receive the next
    // doc.
    ASSERT_TRUE(arm->ready());
    ASSERT_NOT_OK(arm->nextReady().getStatus());

    killFuture.wait();
}

TEST_F(AsyncResultsMergerTest, KillAllRemotesExhausted) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 2, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[2], kTestShardHosts[2], CursorResponse(kTestNss, 3, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1 = {fromjson("{_id: 1}"), fromjson("{_id: 2}")};
    responses.emplace_back(kTestNss, CursorId(0), batch1);
    std::vector<BSONObj> batch2 = {fromjson("{_id: 3}"), fromjson("{_id: 4}")};
    responses.emplace_back(kTestNss, CursorId(0), batch2);
    std::vector<BSONObj> batch3 = {fromjson("{_id: 3}"), fromjson("{_id: 4}")};
    responses.emplace_back(kTestNss, CursorId(0), batch3);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());

    auto killFuture = arm->kill(operationContext());

    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());

    // ARM shouldn't schedule killCursors on anything since all of the remotes are exhausted.
    ASSERT_FALSE(networkHasReadyRequests());

    ASSERT_TRUE(arm->ready());
    ASSERT_NOT_OK(arm->nextReady().getStatus());
    killFuture.wait();
}

TEST_F(AsyncResultsMergerTest, KillNonExhaustedCursorWithoutPendingRequest) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 2, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[2], kTestShardHosts[2], CursorResponse(kTestNss, 123, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));
    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1 = {fromjson("{_id: 1}"), fromjson("{_id: 2}")};
    responses.emplace_back(kTestNss, CursorId(0), batch1);
    std::vector<BSONObj> batch2 = {fromjson("{_id: 3}"), fromjson("{_id: 4}")};
    responses.emplace_back(kTestNss, CursorId(0), batch2);
    // Cursor 3 is not exhausted.
    std::vector<BSONObj> batch3 = {fromjson("{_id: 3}"), fromjson("{_id: 4}")};
    responses.emplace_back(kTestNss, CursorId(123), batch3);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_NE(0, arm->getNumBufferedResponses_forTest());

    auto killFuture = arm->kill(operationContext());

    ASSERT_EQ(0, arm->getNumBufferedResponses_forTest());

    // ARM should schedule killCursors on cursor 123
    assertKillCursorsCmdHasCursorId(getNthPendingRequest(0u).cmdObj, 123);

    ASSERT_TRUE(arm->ready());
    auto statusWithNext = arm->nextReady();
    ASSERT_FALSE(statusWithNext.isOK());
    ASSERT_EQ(statusWithNext.getStatus().code(), ErrorCodes::IllegalOperation);
    killFuture.wait();
}

TEST_F(AsyncResultsMergerTest, KillTwoOutstandingBatches) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 2, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[2], kTestShardHosts[2], CursorResponse(kTestNss, 3, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1 = {fromjson("{_id: 1}"), fromjson("{_id: 2}")};
    responses.emplace_back(kTestNss, CursorId(0), batch1);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    readyEvent = unittest::assertGet(arm->nextEvent());

    // Kill event will only be signalled once the callbacks for the pending batches have run.
    auto killFuture = arm->kill(operationContext());

    // Check that the ARM kills both batches.
    assertKillCursorsCmdHasCursorId(getNthPendingRequest(0u).cmdObj, 2);
    assertKillCursorsCmdHasCursorId(getNthPendingRequest(1u).cmdObj, 3);

    // Run the callbacks which were canceled.
    runReadyCallbacks();

    // Ensure that we properly signal those waiting for more results to be ready.
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    killFuture.wait();
}

TEST_F(AsyncResultsMergerTest, NextEventErrorsAfterKill) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1 = {fromjson("{_id: 1}"), fromjson("{_id: 2}")};
    responses.emplace_back(kTestNss, CursorId(1), batch1);
    scheduleNetworkResponses(std::move(responses));

    auto killFuture = arm->kill(operationContext());

    // Attempting to schedule more network operations on a killed arm is an error.
    ASSERT_NOT_OK(arm->nextEvent().getStatus());

    killFuture.wait();
}

TEST_F(AsyncResultsMergerTest, KillCalledTwice) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));
    auto killFuture1 = arm->kill(operationContext());
    auto killFuture2 = arm->kill(operationContext());
    killFuture1.wait();
    killFuture2.wait();
}

TEST_F(AsyncResultsMergerTest, KillCursorCmdHasNoTimeout) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    auto* opCtx = operationContext();
    opCtx->setDeadlineAfterNowBy(Microseconds::zero(), ErrorCodes::MaxTimeMSExpired);
    auto killFuture = arm->kill(opCtx);
    ASSERT_EQ(executor::RemoteCommandRequest::kNoTimeout, getNthPendingRequest(0u).timeout);
    killFuture.wait();
}

TEST_F(AsyncResultsMergerTest, KillBeforeNext) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    // Mark the OperationContext as killed from this thread.
    {
        std::lock_guard<Client> lk(*operationContext()->getClient());
        operationContext()->markKilled(ErrorCodes::Interrupted);
    }

    // Issue a blocking wait for the next result asynchronously on a different thread.
    auto future = launchAsync([&]() {
        auto nextStatus = arm->nextEvent();
        ASSERT_EQ(nextStatus.getStatus(), ErrorCodes::Interrupted);
    });

    // Wait for the merger to be interrupted.
    future.default_timed_get();

    // Kill should complete.
    arm->kill(operationContext()).wait();
}

TEST_F(AsyncResultsMergerTest, KillBeforeNextWithTwoRemotes) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 2, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    // Mark the OperationContext as killed from this thread.
    {
        std::lock_guard<Client> lk(*operationContext()->getClient());
        operationContext()->markKilled(ErrorCodes::Interrupted);
    }

    // Issue a blocking wait for the next result asynchronously on a different thread.
    auto future = launchAsync([&]() {
        auto nextStatus = arm->nextEvent();
        ASSERT_EQ(nextStatus.getStatus(), ErrorCodes::Interrupted);
    });

    // Wait for the merger to be interrupted.
    future.default_timed_get();

    // Kill should complete.
    arm->kill(operationContext()).wait();
}

TEST_F(AsyncResultsMergerTest, TailableBasic) {
    BSONObj findCmd = fromjson("{find: 'testcoll', tailable: true}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 123, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1 = {fromjson("{_id: 1}"), fromjson("{_id: 2}")};
    responses.emplace_back(kTestNss, CursorId(123), batch1);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 2}"), *unittest::assertGet(arm->nextReady()).getResult());

    // In the tailable case, we expect EOF after every batch.
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
    ASSERT_FALSE(arm->remotesExhausted());

    ASSERT_FALSE(arm->ready());
    readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    responses.clear();
    std::vector<BSONObj> batch2 = {fromjson("{_id: 3}")};
    responses.emplace_back(kTestNss, CursorId(123), batch2);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 3}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
    ASSERT_FALSE(arm->remotesExhausted());

    arm->kill(operationContext()).wait();
}

TEST_F(AsyncResultsMergerTest, TailableEmptyBatch) {
    BSONObj findCmd = fromjson("{find: 'testcoll', tailable: true}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 123, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // Remote responds with an empty batch and a non-zero cursor id.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch;
    responses.emplace_back(kTestNss, CursorId(123), batch);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // After receiving an empty batch, the ARM should return boost::none, but remotes should not be
    // marked as exhausted.
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
    ASSERT_FALSE(arm->remotesExhausted());

    arm->kill(operationContext()).wait();
}

TEST_F(AsyncResultsMergerTest, TailableExhaustedCursor) {
    BSONObj findCmd = fromjson("{find: 'testcoll', tailable: true}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 123, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // Remote responds with an empty batch and a zero cursor id.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch;
    responses.emplace_back(kTestNss, CursorId(0), batch);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Afterwards, the ARM should return boost::none and remote cursors should be marked as
    // exhausted.
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
    ASSERT_TRUE(arm->remotesExhausted());
}

TEST_F(AsyncResultsMergerTest, GetMoreBatchSizes) {
    BSONObj findCmd = fromjson("{find: 'testcoll', batchSize: 3}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1 = {fromjson("{_id: 1}"), fromjson("{_id: 2}")};
    responses.emplace_back(kTestNss, CursorId(1), batch1);

    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 2}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_FALSE(arm->ready());

    responses.clear();

    std::vector<BSONObj> batch2 = {fromjson("{_id: 3}")};
    responses.emplace_back(kTestNss, CursorId(0), batch2);
    readyEvent = unittest::assertGet(arm->nextEvent());

    BSONObj scheduledCmd = getNthPendingRequest(0).cmdObj;
    auto cmd = GetMoreCommandRequest::parse(
        scheduledCmd.addField(BSON("$db" << "anydbname").firstElement()),
        IDLParserContext{"getMore"});
    ASSERT_EQ(*cmd.getBatchSize(), 3LL);
    ASSERT_EQ(cmd.getCommandParameter(), 1LL);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 3}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
}

TEST_F(AsyncResultsMergerTest, AllowPartialResults) {
    BSONObj findCmd = fromjson("{find: 'testcoll', allowPartialResults: true}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 97, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 98, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[2], kTestShardHosts[2], CursorResponse(kTestNss, 99, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    ASSERT_FALSE(arm->partialResultsReturned());

    // An error occurs with the first host.
    scheduleErrorResponse(executor::RemoteCommandResponse::make_forTest(
        Status(ErrorCodes::AuthenticationFailed, "authentication failed")));
    ASSERT_FALSE(arm->ready());

    // Instead of propagating the error, we should be willing to return results from the two
    // remaining shards.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1 = {fromjson("{_id: 1}")};
    responses.emplace_back(kTestNss, CursorId(98), batch1);
    std::vector<BSONObj> batch2 = {fromjson("{_id: 2}")};
    responses.emplace_back(kTestNss, CursorId(99), batch2);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 2}"), *unittest::assertGet(arm->nextReady()).getResult());

    ASSERT_TRUE(arm->partialResultsReturned());

    ASSERT_FALSE(arm->ready());
    readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // Now the second host becomes unreachable. We should still be willing to return results from
    // the third shard.
    scheduleErrorResponse(executor::RemoteCommandResponse::make_forTest(
        Status(ErrorCodes::AuthenticationFailed, "authentication failed")));
    ASSERT_FALSE(arm->ready());

    responses.clear();
    std::vector<BSONObj> batch3 = {fromjson("{_id: 3}")};
    responses.emplace_back(kTestNss, CursorId(99), batch3);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->partialResultsReturned());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 3}"), *unittest::assertGet(arm->nextReady()).getResult());

    ASSERT_FALSE(arm->ready());
    readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // Once the last reachable shard indicates that its cursor is closed, we're done.
    responses.clear();
    std::vector<BSONObj> batch4 = {};
    responses.emplace_back(kTestNss, CursorId(0), batch4);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
}

TEST_F(AsyncResultsMergerTest, AllowPartialResultsSingleNode) {
    BSONObj findCmd = fromjson("{find: 'testcoll', allowPartialResults: true}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 98, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    ASSERT_FALSE(arm->partialResultsReturned());

    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {fromjson("{_id: 1}"), fromjson("{_id: 2}")};
    responses.emplace_back(kTestNss, CursorId(98), batch);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 2}"), *unittest::assertGet(arm->nextReady()).getResult());

    ASSERT_FALSE(arm->ready());
    readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    ASSERT_FALSE(arm->partialResultsReturned());

    // The lone host involved in this query returns an error. This should simply cause us to return
    // EOF.
    scheduleErrorResponse(executor::RemoteCommandResponse::make_forTest(
        Status(ErrorCodes::AuthenticationFailed, "authentication failed")));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
    ASSERT_TRUE(arm->remotesExhausted());
    ASSERT_TRUE(arm->partialResultsReturned());
}

TEST_F(AsyncResultsMergerTest, AllowPartialResultsSingleNodeExchangePassthroughError) {
    BSONObj findCmd = fromjson("{find: 'testcoll', allowPartialResults: true}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 98, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    ASSERT_FALSE(arm->partialResultsReturned());

    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {fromjson("{_id: 1}"), fromjson("{_id: 2}")};
    responses.emplace_back(kTestNss, CursorId(98), batch);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 2}"), *unittest::assertGet(arm->nextReady()).getResult());

    ASSERT_FALSE(arm->ready());
    readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    ASSERT_FALSE(arm->partialResultsReturned());

    // The lone host involved in this query returns an error. This should simply cause us to return
    // EOF. Note that using the special error code 'ExchangePassthrough' drains the cursor, but does
    // not mark the remote as having returned partial results!
    scheduleErrorResponse(executor::RemoteCommandResponse::make_forTest(
        Status(ErrorCodes::ExchangePassthrough, "exchange passthrough error")));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
    ASSERT_TRUE(arm->remotesExhausted());
    ASSERT_FALSE(arm->partialResultsReturned());
}

TEST_F(AsyncResultsMergerTest, AllowPartialResultsOnRetriableErrorNoRetries) {
    BSONObj findCmd = fromjson("{find: 'testcoll', allowPartialResults: true}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[2], kTestShardHosts[2], CursorResponse(kTestNss, 2, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    ASSERT_FALSE(arm->partialResultsReturned());

    // First host returns single result
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {fromjson("{_id: 1}")};
    responses.emplace_back(kTestNss, CursorId(0), batch);
    scheduleNetworkResponses(std::move(responses));

    // From the second host we get a network (retriable) error.
    scheduleErrorResponse(executor::RemoteCommandResponse::make_forTest(
        Status(ErrorCodes::HostUnreachable, "host unreachable")));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_TRUE(arm->ready());

    ASSERT_TRUE(arm->partialResultsReturned());

    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());

    ASSERT_TRUE(arm->remotesExhausted());
    ASSERT_TRUE(arm->ready());
}

TEST_F(AsyncResultsMergerTest, MaxTimeMSExpiredAllowPartialResultsTrue) {
    BSONObj findCmd = BSON("find" << "testcoll"
                                  << "allowPartialResults" << true);
    std::vector<RemoteCursor> cursors;
    // Two shards.
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 2, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    ASSERT_FALSE(arm->partialResultsReturned());

    // First host returns single result.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {fromjson("{_id: 1}")};
    responses.emplace_back(kTestNss, CursorId(0), batch);
    scheduleNetworkResponses(std::move(responses));

    // From the second host we get a MaxTimeMSExpired error.
    scheduleErrorResponse(executor::RemoteCommandResponse::make_forTest(
        Status(ErrorCodes::MaxTimeMSExpired, "MaxTimeMSExpired")));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->partialResultsReturned());
    ASSERT_TRUE(arm->remotesExhausted());
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
}

TEST_F(AsyncResultsMergerTest, MaxTimeMSExpiredAllowPartialResultsFalse) {
    BSONObj findCmd = BSON("find" << "testcoll"
                                  << "allowPartialResults" << false);
    std::vector<RemoteCursor> cursors;
    // two shards
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 2, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // First host returns single result
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {fromjson("{_id: 1}")};
    responses.emplace_back(kTestNss, CursorId(0), batch);
    scheduleNetworkResponses(std::move(responses));

    // From the second host we get a MaxTimeMSExpired error.
    scheduleErrorResponse(executor::RemoteCommandResponse::make_forTest(
        Status(ErrorCodes::MaxTimeMSExpired, "MaxTimeMSExpired")));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_TRUE(arm->ready());
    auto statusWithNext = arm->nextReady();
    ASSERT(!statusWithNext.isOK());
    ASSERT_EQ(statusWithNext.getStatus().code(), ErrorCodes::MaxTimeMSExpired);

    // Required to kill the 'arm' on error before destruction.
    arm->kill(operationContext()).wait();
}

TEST_F(AsyncResultsMergerTest, AllowPartialResultsOnMaxTimeMSExpiredThenLateData) {
    BSONObj findCmd = fromjson("{find: 'testcoll', allowPartialResults: true}");
    std::vector<RemoteCursor> cursors;
    // two shards
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 2, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // From the first host we get a MaxTimeMSExpired error.
    scheduleErrorResponse(executor::RemoteCommandResponse::make_forTest(
        Status(ErrorCodes::MaxTimeMSExpired, "MaxTimeMSExpired")));

    // Second host returns single result *after* first host times out.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {fromjson("{_id: 1}")};
    responses.emplace_back(kTestNss, CursorId(0), batch);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->partialResultsReturned());
    ASSERT_TRUE(arm->remotesExhausted());
    ASSERT_TRUE(arm->ready());
}

TEST_F(AsyncResultsMergerTest, ReturnsErrorOnRetriableError) {
    BSONObj findCmd = fromjson("{find: 'testcoll', sort: {_id: 1}}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[2], kTestShardHosts[2], CursorResponse(kTestNss, 2, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    ASSERT_FALSE(arm->partialResultsReturned());

    // Both hosts return network (retriable) errors.
    scheduleErrorResponse(executor::RemoteCommandResponse::make_forTest(
        Status(ErrorCodes::HostUnreachable, "host unreachable")));
    scheduleErrorResponse(executor::RemoteCommandResponse::make_forTest(
        Status(ErrorCodes::HostUnreachable, "host unreachable")));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_TRUE(arm->ready());

    auto statusWithNext = arm->nextReady();
    ASSERT(!statusWithNext.isOK());
    ASSERT_EQ(statusWithNext.getStatus().code(), ErrorCodes::HostUnreachable);
    ASSERT_EQ(statusWithNext.getStatus().reason(), "host unreachable");

    ASSERT_FALSE(arm->partialResultsReturned());

    // Required to kill the 'arm' on error before destruction.
    arm->kill(operationContext()).wait();
}

TEST_F(AsyncResultsMergerTest, GetMoreCommandRequestIncludesMaxTimeMS) {
    BSONObj findCmd = fromjson("{find: 'testcoll', tailable: true, awaitData: true}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 123, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1 = {fromjson("{_id: 1}")};
    responses.emplace_back(kTestNss, CursorId(123), batch1);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_FALSE(arm->ready());

    readyEvent = unittest::assertGet(arm->nextEvent());

    ASSERT_OK(arm->setAwaitDataTimeout(Milliseconds(789)));
    ASSERT_EQ(Milliseconds(789), arm->getAwaitDataTimeout_forTest());
    ASSERT_EQ(Milliseconds(789), arm->getEffectiveAwaitDataTimeout_forTest());

    // Pending getMore request should already have been scheduled without the maxTimeMS.
    BSONObj expectedCmdObj = BSON("getMore" << CursorId(123) << "collection"
                                            << "testcoll");
    ASSERT_BSONOBJ_EQ(getNthPendingRequest(0).cmdObj, expectedCmdObj);

    ASSERT_FALSE(arm->ready());

    responses.clear();
    std::vector<BSONObj> batch2 = {fromjson("{_id: 2}")};
    responses.emplace_back(kTestNss, CursorId(123), batch2);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 2}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_FALSE(arm->ready());

    readyEvent = unittest::assertGet(arm->nextEvent());

    // The next getMore request should include the maxTimeMS.
    expectedCmdObj = BSON("getMore" << CursorId(123) << "collection"
                                    << "testcoll"
                                    << "maxTimeMS" << 789);
    ASSERT_BSONOBJ_EQ(getNthPendingRequest(0).cmdObj, expectedCmdObj);

    // Clean up.
    responses.clear();
    std::vector<BSONObj> batch3 = {fromjson("{_id: 3}")};
    responses.emplace_back(kTestNss, CursorId(0), batch3);
    scheduleNetworkResponses(std::move(responses));
}

TEST_F(AsyncResultsMergerTest, NoMaxTimeMSSetByDefault) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 123, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 456, {})));

    AsyncResultsMergerParams params;
    params.setNss(kTestNss);
    params.setRemotes(std::move(cursors));
    params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
    params.setSort(change_stream_constants::kSortSpec);
    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

    ASSERT_EQ(boost::none, arm->getAwaitDataTimeout_forTest());
    ASSERT_EQ(boost::none, arm->getEffectiveAwaitDataTimeout_forTest());
}

TEST_F(AsyncResultsMergerTest, MaxTimeMSIsNotCappedAt1000ForSingleRemote) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 123, {})));

    AsyncResultsMergerParams params;
    params.setNss(kTestNss);
    params.setRemotes(std::move(cursors));
    params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
    params.setSort(change_stream_constants::kSortSpec);

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

    ASSERT_OK(arm->setAwaitDataTimeout(Milliseconds(5000)));
    ASSERT_EQ(Milliseconds(5000), arm->getAwaitDataTimeout_forTest());
    ASSERT_EQ(Milliseconds(5000), arm->getEffectiveAwaitDataTimeout_forTest());
}

TEST_F(AsyncResultsMergerTest, MaxTimeMSIsCappedAt1000ForMultipleRemotes) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 123, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 456, {})));

    AsyncResultsMergerParams params;
    params.setNss(kTestNss);
    params.setRemotes(std::move(cursors));
    params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
    params.setSort(change_stream_constants::kSortSpec);

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

    ASSERT_OK(arm->setAwaitDataTimeout(Milliseconds(5000)));
    ASSERT_EQ(Milliseconds(5000), arm->getAwaitDataTimeout_forTest());
    ASSERT_EQ(Milliseconds(1000), arm->getEffectiveAwaitDataTimeout_forTest());
}

TEST_F(AsyncResultsMergerTest, MaxTimeMSGetsCappedIfRemoteGetsAdded) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 123, {})));

    AsyncResultsMergerParams params;
    params.setNss(kTestNss);
    params.setRemotes(std::move(cursors));
    params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
    params.setSort(change_stream_constants::kSortSpec);

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

    ASSERT_EQ(boost::none, arm->getAwaitDataTimeout_forTest());

    ASSERT_OK(arm->setAwaitDataTimeout(Milliseconds(5000)));
    ASSERT_EQ(Milliseconds(5000), arm->getAwaitDataTimeout_forTest());
    ASSERT_EQ(Milliseconds(5000), arm->getEffectiveAwaitDataTimeout_forTest());

    std::vector<RemoteCursor> newCursors;
    newCursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 456, {})));
    arm->addNewShardCursors(std::move(newCursors), ShardTag::kDefault);

    ASSERT_EQ(Milliseconds(5000), arm->getAwaitDataTimeout_forTest());
    ASSERT_EQ(Milliseconds(1000), arm->getEffectiveAwaitDataTimeout_forTest());
}

TEST_F(AsyncResultsMergerTest, MaxTimeMSGetsUncappedIfRemoteGetsClosed) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 123, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 456, {})));

    AsyncResultsMergerParams params;
    params.setNss(kTestNss);
    params.setRemotes(std::move(cursors));
    params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
    params.setSort(change_stream_constants::kSortSpec);

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

    ASSERT_EQ(boost::none, arm->getAwaitDataTimeout_forTest());

    ASSERT_OK(arm->setAwaitDataTimeout(Milliseconds(5000)));
    ASSERT_EQ(Milliseconds(5000), arm->getAwaitDataTimeout_forTest());
    ASSERT_EQ(Milliseconds(1000), arm->getEffectiveAwaitDataTimeout_forTest());

    arm->closeShardCursors({kTestShardIds[0]}, ShardTag::kDefault);

    ASSERT_EQ(Milliseconds(5000), arm->getAwaitDataTimeout_forTest());
    ASSERT_EQ(Milliseconds(5000), arm->getEffectiveAwaitDataTimeout_forTest());
}

DEATH_TEST_REGEX_F(AsyncResultsMergerTestDeathTest,
                   SortedTailableFailsIfInitialBatchHasNoPostBatchResumeToken,
                   "Tripwire assertion.*11052302") {
    AsyncResultsMergerParams params;
    params.setNss(kTestNss);
    UUID uuid = UUID::gen();
    std::vector<RemoteCursor> cursors;
    // Create one cursor whose initial response has a postBatchResumeToken.
    auto pbrtFirstCursor = makePostBatchResumeToken(Timestamp(1, 5));
    auto firstDocSortKey = makeResumeToken(Timestamp(1, 4), uuid, BSON("_id" << 1));
    auto firstCursorResponse = fromjson(
        str::stream() << "{_id: {clusterTime: {ts: Timestamp(1, 4)}, uuid: '" << uuid.toString()
                      << "', documentKey: {_id: 1}}, $sortKey: [{_data: '"
                      << firstDocSortKey.firstElement().String() << "'}]}");
    cursors.push_back(makeRemoteCursor(
        kTestShardIds[0],
        kTestShardHosts[0],
        CursorResponse(kTestNss, 123, {firstCursorResponse}, boost::none, pbrtFirstCursor)));
    // Create a second cursor whose initial batch has no PBRT.
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 456, {})));
    params.setRemotes(std::move(cursors));
    params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
    params.setSort(change_stream_constants::kSortSpec);

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // We should be dead by now.
    MONGO_UNREACHABLE;
}

DEATH_TEST_REGEX_F(AsyncResultsMergerTestDeathTest,
                   SortedTailableCursorFailsIfOneOrMoreRemotesHasEmptyPostBatchResumeToken,
                   "Tripwire assertion.*11052309") {
    AsyncResultsMergerParams params;
    params.setNss(kTestNss);
    UUID uuid = UUID::gen();
    std::vector<RemoteCursor> cursors;
    BSONObj pbrtFirstCursor;
    auto firstDocSortKey = makeResumeToken(Timestamp(1, 4), uuid, BSON("_id" << 1));
    auto firstCursorResponse = fromjson(
        str::stream() << "{_id: {clusterTime: {ts: Timestamp(1, 4)}, uuid: '" << uuid.toString()
                      << "', documentKey: {_id: 1}}, $sortKey: [{_data: '"
                      << firstDocSortKey.firstElement().String() << "'}]}");
    cursors.push_back(makeRemoteCursor(
        kTestShardIds[0],
        kTestShardHosts[0],
        CursorResponse(kTestNss, 123, {firstCursorResponse}, boost::none, pbrtFirstCursor)));
    params.setRemotes(std::move(cursors));
    params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
    params.setSort(change_stream_constants::kSortSpec);

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_TRUE(arm->ready());

    // We should be dead by now.
    MONGO_UNREACHABLE;
}

TEST_F(AsyncResultsMergerTest, SortedTailableCursorNotReadyIfRemoteHasLowerPostBatchResumeToken) {
    AsyncResultsMergerParams params;
    params.setNss(kTestNss);
    UUID uuid = UUID::gen();
    std::vector<RemoteCursor> cursors;
    auto pbrtFirstCursor = makePostBatchResumeToken(Timestamp(1, 5));
    auto firstDocSortKey = makeResumeToken(Timestamp(1, 4), uuid, BSON("_id" << 1));
    auto firstCursorResponse = fromjson(
        str::stream() << "{_id: {clusterTime: {ts: Timestamp(1, 4)}, uuid: '" << uuid.toString()
                      << "', documentKey: {_id: 1}}, $sortKey: [{data: '"
                      << firstDocSortKey.firstElement().String() << "'}]}");
    cursors.push_back(makeRemoteCursor(
        kTestShardIds[0],
        kTestShardHosts[0],
        CursorResponse(kTestNss, 123, {firstCursorResponse}, boost::none, pbrtFirstCursor)));
    auto tooLowPBRT = makePostBatchResumeToken(Timestamp(1, 2));
    cursors.push_back(makeRemoteCursor(kTestShardIds[1],
                                       kTestShardHosts[1],
                                       CursorResponse(kTestNss, 456, {}, boost::none, tooLowPBRT)));
    params.setRemotes(std::move(cursors));
    params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
    params.setSort(change_stream_constants::kSortSpec);

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

    auto readyEvent = unittest::assertGet(arm->nextEvent());

    ASSERT_FALSE(arm->ready());

    // Clean up the cursors.
    std::vector<CursorResponse> responses;
    responses.emplace_back(kTestNss, CursorId(0), std::vector<BSONObj>{});
    scheduleNetworkResponses(std::move(responses));

    arm->kill(operationContext()).wait();
}

TEST_F(AsyncResultsMergerTest, SortedTailableCursorNewShardOrderedAfterExisting) {
    AsyncResultsMergerParams params;
    params.setNss(kTestNss);
    UUID uuid = UUID::gen();
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 123, {})));
    params.setRemotes(std::move(cursors));
    params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
    params.setSort(change_stream_constants::kSortSpec);

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

    auto readyEvent = unittest::assertGet(arm->nextEvent());

    ASSERT_FALSE(arm->ready());

    // Schedule one response with an oplog timestamp in it.
    std::vector<CursorResponse> responses;
    auto firstDocSortKey = makeResumeToken(Timestamp(1, 4), uuid, BSON("_id" << 1));
    auto pbrtFirstCursor = makePostBatchResumeToken(Timestamp(1, 6));
    auto firstCursorResponse = fromjson(
        str::stream() << "{_id: {clusterTime: {ts: Timestamp(1, 4)}, uuid: '" << uuid.toString()
                      << "', documentKey: {_id: 1}}, $sortKey: [{_data: '"
                      << firstDocSortKey.firstElement().String() << "'}]}");
    std::vector<BSONObj> batch1 = {firstCursorResponse};
    auto firstDoc = batch1.front();
    responses.emplace_back(kTestNss, CursorId(123), batch1, boost::none, pbrtFirstCursor);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Should be ready now.
    ASSERT_TRUE(arm->ready());

    // Add the new shard.
    auto tooLowPBRT = makePostBatchResumeToken(Timestamp(1, 3));
    std::vector<RemoteCursor> newCursors;
    newCursors.push_back(
        makeRemoteCursor(kTestShardIds[1],
                         kTestShardHosts[1],
                         CursorResponse(kTestNss, 456, {}, boost::none, tooLowPBRT)));
    arm->addNewShardCursors(std::move(newCursors), ShardTag::kDefault);

    // Now shouldn't be ready, our guarantee from the new shard isn't sufficiently advanced.
    ASSERT_FALSE(arm->ready());
    readyEvent = unittest::assertGet(arm->nextEvent());

    // Schedule another response from the other shard.
    responses.clear();
    auto secondDocSortKey = makeResumeToken(Timestamp(1, 5), uuid, BSON("_id" << 2));
    auto pbrtSecondCursor = makePostBatchResumeToken(Timestamp(1, 6));
    auto secondCursorResponse = fromjson(
        str::stream() << "{_id: {clusterTime: {ts: Timestamp(1, 5)}, uuid: '" << uuid.toString()
                      << "', documentKey: {_id: 2}}, $sortKey: [{_data: '"
                      << secondDocSortKey.firstElement().String() << "'}]}");
    std::vector<BSONObj> batch2 = {secondCursorResponse};
    auto secondDoc = batch2.front();
    responses.emplace_back(kTestNss, CursorId(456), batch2, boost::none, pbrtSecondCursor);
    scheduleNetworkResponses(std::move(responses));
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(firstCursorResponse, *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(secondCursorResponse, *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_FALSE(arm->ready());

    readyEvent = unittest::assertGet(arm->nextEvent());

    // Clean up the cursors.
    responses.clear();
    std::vector<BSONObj> batch3 = {};
    responses.emplace_back(kTestNss, CursorId(0), batch3);
    scheduleNetworkResponses(std::move(responses));
    responses.clear();
    std::vector<BSONObj> batch4 = {};
    responses.emplace_back(kTestNss, CursorId(0), batch4);
    scheduleNetworkResponses(std::move(responses));
}

TEST_F(AsyncResultsMergerTest, SortedTailableCursorNewShardOrderedBeforeExisting) {
    AsyncResultsMergerParams params;
    params.setNss(kTestNss);
    UUID uuid = UUID::gen();
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 123, {})));
    params.setRemotes(std::move(cursors));
    params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
    params.setSort(change_stream_constants::kSortSpec);

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

    auto readyEvent = unittest::assertGet(arm->nextEvent());

    ASSERT_FALSE(arm->ready());

    // Schedule one response with an oplog timestamp in it.
    std::vector<CursorResponse> responses;
    auto firstDocSortKey = makeResumeToken(Timestamp(1, 4), uuid, BSON("_id" << 1));
    auto pbrtFirstCursor = makePostBatchResumeToken(Timestamp(1, 5));
    auto firstCursorResponse = fromjson(
        str::stream() << "{_id: {clusterTime: {ts: Timestamp(1, 4)}, uuid: '" << uuid.toString()
                      << "', documentKey: {_id: 1}}, $sortKey: [{_data: '"
                      << firstDocSortKey.firstElement().String() << "'}]}");
    std::vector<BSONObj> batch1 = {firstCursorResponse};
    responses.emplace_back(kTestNss, CursorId(123), batch1, boost::none, pbrtFirstCursor);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Should be ready now.
    ASSERT_TRUE(arm->ready());

    // Add the new shard.
    auto tooLowPBRT = makePostBatchResumeToken(Timestamp(1, 3));
    std::vector<RemoteCursor> newCursors;
    newCursors.push_back(
        makeRemoteCursor(kTestShardIds[1],
                         kTestShardHosts[1],
                         CursorResponse(kTestNss, 456, {}, boost::none, tooLowPBRT)));
    arm->addNewShardCursors(std::move(newCursors), ShardTag::kDefault);

    // Now shouldn't be ready, our guarantee from the new shard isn't sufficiently advanced.
    ASSERT_FALSE(arm->ready());
    readyEvent = unittest::assertGet(arm->nextEvent());

    // Schedule another response from the other shard.
    responses.clear();
    auto secondDocSortKey = makeResumeToken(Timestamp(1, 3), uuid, BSON("_id" << 2));
    auto pbrtSecondCursor = makePostBatchResumeToken(Timestamp(1, 5));
    auto secondCursorResponse = fromjson(
        str::stream() << "{_id: {clusterTime: {ts: Timestamp(1, 3)}, uuid: '" << uuid.toString()
                      << "', documentKey: {_id: 2}}, $sortKey: [{_data: '"
                      << secondDocSortKey.firstElement().String() << "'}]}");
    std::vector<BSONObj> batch2 = {secondCursorResponse};
    // The last observed time should still be later than the first shard, so we can get the data
    // from it.
    responses.emplace_back(kTestNss, CursorId(456), batch2, boost::none, pbrtSecondCursor);
    scheduleNetworkResponses(std::move(responses));
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(secondCursorResponse, *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(firstCursorResponse, *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_FALSE(arm->ready());

    readyEvent = unittest::assertGet(arm->nextEvent());

    // Clean up the cursors.
    responses.clear();
    std::vector<BSONObj> batch3 = {};
    responses.emplace_back(kTestNss, CursorId(0), batch3);
    scheduleNetworkResponses(std::move(responses));
    responses.clear();
    std::vector<BSONObj> batch4 = {};
    responses.emplace_back(kTestNss, CursorId(0), batch4);
    scheduleNetworkResponses(std::move(responses));
}

TEST_F(AsyncResultsMergerTest, SortedTailableCursorReturnsHighWaterMarkSortKey) {
    AsyncResultsMergerParams params;
    params.setNss(kTestNss);
    std::vector<RemoteCursor> cursors;
    // Create three cursors with empty initial batches. Each batch has a PBRT.
    auto pbrtFirstCursor = makePostBatchResumeToken(Timestamp(1, 5));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0],
                         kTestShardHosts[0],
                         CursorResponse(kTestNss, 123, {}, boost::none, pbrtFirstCursor)));
    auto pbrtSecondCursor = makePostBatchResumeToken(Timestamp(1, 1));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1],
                         kTestShardHosts[1],
                         CursorResponse(kTestNss, 456, {}, boost::none, pbrtSecondCursor)));
    auto pbrtThirdCursor = makePostBatchResumeToken(Timestamp(1, 4));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[2],
                         kTestShardHosts[2],
                         CursorResponse(kTestNss, 789, {}, boost::none, pbrtThirdCursor)));
    params.setRemotes(std::move(cursors));
    params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
    params.setSort(change_stream_constants::kSortSpec);

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

    // We have no results to return, so the ARM is not ready.
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // The high water mark should be the second cursor's PBRT, since it is the lowest of the three.
    ASSERT_BSONOBJ_EQ(arm->getHighWaterMark(), pbrtSecondCursor);

    // Advance the PBRT of the second cursor. It should still be the lowest. The fixture expects
    // each cursor to be updated in-order, so we keep the first and third PBRTs constant.
    pbrtSecondCursor = makePostBatchResumeToken(Timestamp(1, 3));
    std::vector<BSONObj> emptyBatch = {};
    scheduleNetworkResponse({kTestNss, CursorId(123), emptyBatch, boost::none, pbrtFirstCursor});
    scheduleNetworkResponse({kTestNss, CursorId(456), emptyBatch, boost::none, pbrtSecondCursor});
    scheduleNetworkResponse({kTestNss, CursorId(789), emptyBatch, boost::none, pbrtThirdCursor});
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_BSONOBJ_EQ(arm->getHighWaterMark(), pbrtSecondCursor);
    ASSERT_FALSE(arm->ready());
    readyEvent = unittest::assertGet(arm->nextEvent());

    // Advance the second cursor again, so that it surpasses the other two. The third cursor becomes
    // the new high water mark.
    pbrtSecondCursor = makePostBatchResumeToken(Timestamp(1, 6));
    scheduleNetworkResponse({kTestNss, CursorId(123), emptyBatch, boost::none, pbrtFirstCursor});
    scheduleNetworkResponse({kTestNss, CursorId(456), emptyBatch, boost::none, pbrtSecondCursor});
    scheduleNetworkResponse({kTestNss, CursorId(789), emptyBatch, boost::none, pbrtThirdCursor});
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_BSONOBJ_EQ(arm->getHighWaterMark(), pbrtThirdCursor);
    ASSERT_FALSE(arm->ready());
    readyEvent = unittest::assertGet(arm->nextEvent());

    // Advance the third cursor such that the first cursor becomes the high water mark.
    pbrtThirdCursor = makePostBatchResumeToken(Timestamp(1, 7));
    scheduleNetworkResponse({kTestNss, CursorId(123), emptyBatch, boost::none, pbrtFirstCursor});
    scheduleNetworkResponse({kTestNss, CursorId(456), emptyBatch, boost::none, pbrtSecondCursor});
    scheduleNetworkResponse({kTestNss, CursorId(789), emptyBatch, boost::none, pbrtThirdCursor});
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_BSONOBJ_EQ(arm->getHighWaterMark(), pbrtFirstCursor);
    ASSERT_FALSE(arm->ready());
    readyEvent = unittest::assertGet(arm->nextEvent());

    // Clean up the cursors.
    std::vector<BSONObj> cleanupBatch = {};
    scheduleNetworkResponse({kTestNss, CursorId(0), cleanupBatch});
    scheduleNetworkResponse({kTestNss, CursorId(0), cleanupBatch});
    scheduleNetworkResponse({kTestNss, CursorId(0), cleanupBatch});
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
}

TEST_F(AsyncResultsMergerTest, SortedTailableCursorDoesNotAdvanceHighWaterMarkForIneligibleCursor) {
    AsyncResultsMergerParams params;
    params.setNss(kTestNss);
    std::vector<RemoteCursor> cursors;
    // Create three cursors with empty initial batches. Each batch has a PBRT. The third cursor is
    // the $changeStream opened on "config.shards" to monitor for the addition of new shards.
    auto pbrtFirstCursor = makePostBatchResumeToken(Timestamp(1, 5));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0],
                         kTestShardHosts[0],
                         CursorResponse(kTestNss, 123, {}, boost::none, pbrtFirstCursor)));
    auto pbrtSecondCursor = makePostBatchResumeToken(Timestamp(1, 3));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1],
                         kTestShardHosts[1],
                         CursorResponse(kTestNss, 456, {}, boost::none, pbrtSecondCursor)));
    auto pbrtConfigCursor = makePostBatchResumeToken(Timestamp(1, 1));
    cursors.push_back(makeRemoteCursor(
        kTestShardIds[2],
        kTestShardHosts[2],
        CursorResponse(
            NamespaceString::kConfigsvrShardsNamespace, 789, {}, boost::none, pbrtConfigCursor)));
    params.setRemotes(std::move(cursors));
    params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
    params.setSort(change_stream_constants::kSortSpec);

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

    // We have no results to return, so the ARM is not ready.
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // For a change stream cursor on "config.shards", the first batch is not eligible to provide the
    // HWM. Despite the fact that 'pbrtConfigCursor' has the lowest PBRT, the ARM returns the PBRT
    // of 'pbrtSecondCursor' as the current high water mark. This guards against the possibility
    // that the user requests a start time in the future. The "config.shards" cursor must start
    // monitoring for shards at the current point in time, and so its initial PBRT will be lower
    // than that of the shards. We do not wish to return a high water mark to the client that is
    // earlier than the start time they specified in their request.
    auto initialHighWaterMark = arm->getHighWaterMark();
    ASSERT_BSONOBJ_EQ(initialHighWaterMark, pbrtSecondCursor);

    // Advance the PBRT of the 'pbrtConfigCursor'. It is still the lowest, but is ineligible to
    // provide the high water mark because it is still lower than the high water mark that was
    // already returned. As above, the guards against the possibility that the user requested a
    // stream with a start point at an arbitrary point in the future.
    pbrtConfigCursor = makePostBatchResumeToken(Timestamp(1, 2));
    scheduleNetworkResponse({kTestNss, CursorId(123), {}, boost::none, pbrtFirstCursor});
    scheduleNetworkResponse({kTestNss, CursorId(456), {}, boost::none, pbrtSecondCursor});
    scheduleNetworkResponse({NamespaceString::kConfigsvrShardsNamespace,
                             CursorId(789),
                             {},
                             boost::none,
                             pbrtConfigCursor});
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // The high water mark has not advanced from its previous value.
    ASSERT_BSONOBJ_EQ(arm->getHighWaterMark(), initialHighWaterMark);
    ASSERT_FALSE(arm->ready());
    readyEvent = unittest::assertGet(arm->nextEvent());

    // If the "config.shards" cursor returns a result, this document does not advance the HWM. We
    // consume this event internally but do not return it to the client, and its resume token is not
    // actually resumable. We therefore do not want to expose it to the client via the PBRT.
    const auto configUUID = UUID::gen();
    auto configEvent = fromjson("{_id: 'shard_add_event'}");
    pbrtFirstCursor = makePostBatchResumeToken(Timestamp(1, 15));
    pbrtSecondCursor = makePostBatchResumeToken(Timestamp(1, 13));
    pbrtConfigCursor = makeResumeToken(Timestamp(1, 11), configUUID, configEvent);
    configEvent =
        configEvent.addField(BSON("$sortKey" << BSON_ARRAY(pbrtConfigCursor)).firstElement());
    scheduleNetworkResponse({kTestNss, CursorId(123), {}, boost::none, pbrtFirstCursor});
    scheduleNetworkResponse({kTestNss, CursorId(456), {}, boost::none, pbrtSecondCursor});
    scheduleNetworkResponse({NamespaceString::kConfigsvrShardsNamespace,
                             CursorId(789),
                             {configEvent},
                             boost::none,
                             pbrtConfigCursor});
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // The config cursor has a lower sort key than the other shards, so we can retrieve the event.
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(configEvent, *unittest::assertGet(arm->nextReady()).getResult());
    readyEvent = unittest::assertGet(arm->nextEvent());

    // Reading the config cursor event document does not advance the high water mark.
    ASSERT_BSONOBJ_EQ(arm->getHighWaterMark(), initialHighWaterMark);
    ASSERT_FALSE(arm->ready());

    // If the next config batch is empty but the PBRT is still the resume token of the addShard
    // event, it does not advance the ARM's high water mark sort key.
    scheduleNetworkResponse({kTestNss, CursorId(123), {}, boost::none, pbrtFirstCursor});
    scheduleNetworkResponse({kTestNss, CursorId(456), {}, boost::none, pbrtSecondCursor});
    scheduleNetworkResponse({NamespaceString::kConfigsvrShardsNamespace,
                             CursorId(789),
                             {},
                             boost::none,
                             pbrtConfigCursor});
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_BSONOBJ_EQ(arm->getHighWaterMark(), initialHighWaterMark);
    ASSERT_FALSE(arm->ready());
    readyEvent = unittest::assertGet(arm->nextEvent());

    // If none of the above criteria obtain, then the "config.shards" cursor is eligible to advance
    // the ARM's high water mark. The only reason we allow the config.shards cursor to participate
    // in advancing of the high water mark at all is so that we cannot end up in a situation where
    // the config cursor is always the lowest and the high water mark can therefore never advance.
    pbrtConfigCursor = makePostBatchResumeToken(Timestamp(1, 12));
    scheduleNetworkResponse({kTestNss, CursorId(123), {}, boost::none, pbrtFirstCursor});
    scheduleNetworkResponse({kTestNss, CursorId(456), {}, boost::none, pbrtSecondCursor});
    scheduleNetworkResponse({NamespaceString::kConfigsvrShardsNamespace,
                             CursorId(789),
                             {},
                             boost::none,
                             pbrtConfigCursor});
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_BSONOBJ_GT(arm->getHighWaterMark(), initialHighWaterMark);
    ASSERT_BSONOBJ_EQ(arm->getHighWaterMark(), pbrtConfigCursor);
    ASSERT_FALSE(arm->ready());
    readyEvent = unittest::assertGet(arm->nextEvent());

    // Clean up the cursors.
    std::vector<BSONObj> cleanupBatch = {};
    scheduleNetworkResponse({kTestNss, CursorId(0), cleanupBatch});
    scheduleNetworkResponse({kTestNss, CursorId(0), cleanupBatch});
    scheduleNetworkResponse({kTestNss, CursorId(0), cleanupBatch});

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
}

TEST_F(AsyncResultsMergerTest, GetMoreCommandRequestWithoutTailableCantHaveMaxTime) {
    BSONObj findCmd = fromjson("{find: 'testcoll'}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 123, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    ASSERT_NOT_OK(arm->setAwaitDataTimeout(Milliseconds(789)));
    ASSERT_EQ(boost::none, arm->getAwaitDataTimeout_forTest());
    arm->kill(operationContext()).wait();
}

TEST_F(AsyncResultsMergerTest, GetMoreCommandRequestWithoutAwaitDataCantHaveMaxTime) {
    BSONObj findCmd = fromjson("{find: 'testcoll', tailable: true}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 123, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    ASSERT_NOT_OK(arm->setAwaitDataTimeout(Milliseconds(789)));
    ASSERT_EQ(boost::none, arm->getAwaitDataTimeout_forTest());
    arm->kill(operationContext()).wait();
}

TEST_F(AsyncResultsMergerTest, ShardCanErrorInBetweenReadyAndNextEvent) {
    BSONObj findCmd = fromjson("{find: 'testcoll', tailable: true}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 123, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    scheduleErrorResponse(executor::RemoteCommandResponse::make_forTest(
        Status(ErrorCodes::BadValue, "bad thing happened")));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_EQ(ErrorCodes::BadValue, arm->nextReady().getStatus());

    // Required to kill the 'arm' on error before destruction.
    arm->kill(operationContext()).wait();
}

TEST_F(AsyncResultsMergerTest, KillShouldNotWaitForRemoteCommandsBeforeSchedulingKillCursors) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    // Before any requests are scheduled, ARM is not ready to return results.
    ASSERT_FALSE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    // Schedule requests.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // Before any responses are delivered, ARM is not ready to return results.
    ASSERT_FALSE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    // Kill the ARM while a batch is still outstanding. The callback for the outstanding batch
    // should be canceled.
    auto killFuture = arm->kill(operationContext());

    // Check that the ARM will run killCursors.
    assertKillCursorsCmdHasCursorId(getNthPendingRequest(0u).cmdObj, 1);

    // Let the callback run now that it's been canceled.
    runReadyCallbacks();

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    killFuture.wait();
}

TEST_F(AsyncResultsMergerTest, GetMoresShouldNotIncludeLSIDOrTxnNumberIfNoneSpecified) {
    std::vector<RemoteCursor> cursors;
    cursors.emplace_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    // There should be no lsid txnNumber in the scheduled getMore.
    ASSERT_OK(arm->nextEvent().getStatus());
    onCommand([&](const auto& request) {
        ASSERT(request.cmdObj["getMore"]);

        ASSERT(request.cmdObj["lsid"].eoo());
        ASSERT(request.cmdObj["txnNumber"].eoo());

        return CursorResponse(kTestNss, 0LL, {BSON("x" << 1)})
            .toBSON(CursorResponse::ResponseType::SubsequentResponse);
    });
}

TEST_F(AsyncResultsMergerTest, GetMoresShouldIncludeLSIDIfSpecified) {
    auto lsid = makeLogicalSessionIdForTest();
    operationContext()->setLogicalSessionId(lsid);

    std::vector<RemoteCursor> cursors;
    cursors.emplace_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    // There should be an lsid and no txnNumber in the scheduled getMore.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    onCommand([&](const auto& request) {
        ASSERT(request.cmdObj["getMore"]);

        ASSERT_EQ(parseSessionIdFromCmd(request.cmdObj), lsid);
        ASSERT(request.cmdObj["txnNumber"].eoo());

        return CursorResponse(kTestNss, 1LL, {BSON("x" << 1)})
            .toBSON(CursorResponse::ResponseType::SubsequentResponse);
    });

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Subsequent requests still pass the lsid.
    ASSERT_TRUE(arm->ready());
    ASSERT_OK(arm->nextReady().getStatus());
    ASSERT_FALSE(arm->ready());

    readyEvent = unittest::assertGet(arm->nextEvent());

    onCommand([&](const auto& request) {
        ASSERT(request.cmdObj["getMore"]);

        ASSERT_EQ(parseSessionIdFromCmd(request.cmdObj), lsid);
        ASSERT(request.cmdObj["txnNumber"].eoo());

        return CursorResponse(kTestNss, 0LL, {BSON("x" << 1)})
            .toBSON(CursorResponse::ResponseType::SubsequentResponse);
    });

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
}

TEST_F(AsyncResultsMergerTest, GetMoresShouldIncludeLSIDAndTxnNumIfSpecified) {
    auto lsid = makeLogicalSessionIdForTest();
    operationContext()->setLogicalSessionId(lsid);

    const TxnNumber txnNumber = 5;
    operationContext()->setTxnNumber(txnNumber);

    operationContext()->setInMultiDocumentTransaction();

    RouterOperationContextSession session(operationContext());
    TransactionRouter::get(operationContext())
        .beginOrContinueTxn(
            operationContext(), txnNumber, TransactionRouter::TransactionActions::kStart);
    TransactionRouter::get(operationContext()).setDefaultAtClusterTime(operationContext());

    std::vector<RemoteCursor> cursors;
    cursors.emplace_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    // The first scheduled getMore should pass the txnNumber the ARM was constructed with.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    onCommand([&](const auto& request) {
        ASSERT(request.cmdObj["getMore"]);

        ASSERT_EQ(parseSessionIdFromCmd(request.cmdObj), lsid);
        ASSERT_EQ(request.cmdObj["txnNumber"].numberLong(), txnNumber);

        BSONObjBuilder bob{CursorResponse(kTestNss, 1LL, {BSON("x" << 1)})
                               .toBSON(CursorResponse::ResponseType::SubsequentResponse)};
        bob.appendBool("readOnly", true);
        return bob.obj();
    });

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Subsequent requests still pass the txnNumber.
    ASSERT_TRUE(arm->ready());
    ASSERT_OK(arm->nextReady().getStatus());
    ASSERT_FALSE(arm->ready());

    // Subsequent getMore requests should include txnNumber.
    readyEvent = unittest::assertGet(arm->nextEvent());

    onCommand([&](const auto& request) {
        ASSERT(request.cmdObj["getMore"]);

        ASSERT_EQ(parseSessionIdFromCmd(request.cmdObj), lsid);
        ASSERT_EQ(request.cmdObj["txnNumber"].numberLong(), txnNumber);
        BSONObjBuilder bob{CursorResponse(kTestNss, 0LL, {BSON("x" << 1)})
                               .toBSON(CursorResponse::ResponseType::SubsequentResponse)};
        bob.appendBool("readOnly", true);
        return bob.obj();
    });

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
}

TEST_F(AsyncResultsMergerTest, ProcessAdditionalParticipants) {
    unittest::ServerParameterGuard featureFlagController("featureFlagAllowAdditionalParticipants",
                                                         true);

    auto lsid = makeLogicalSessionIdForTest();
    operationContext()->setLogicalSessionId(lsid);

    const TxnNumber txnNumber = 5;
    operationContext()->setTxnNumber(txnNumber);

    operationContext()->setInMultiDocumentTransaction();

    RouterOperationContextSession session(operationContext());
    TransactionRouter::get(operationContext())
        .beginOrContinueTxn(
            operationContext(), txnNumber, TransactionRouter::TransactionActions::kStart);
    TransactionRouter::get(operationContext()).setDefaultAtClusterTime(operationContext());

    std::vector<RemoteCursor> cursors;
    cursors.emplace_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    // The first scheduled getMore should pass the txnNumber the ARM was constructed with.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    onCommand([&](const auto& request) {
        ASSERT(request.cmdObj["getMore"]);

        ASSERT_EQ(parseSessionIdFromCmd(request.cmdObj), lsid);
        ASSERT_EQ(request.cmdObj["txnNumber"].numberLong(), txnNumber);

        BSONObjBuilder bob{CursorResponse(kTestNss, 0LL, {BSON("x" << 1)})
                               .toBSON(CursorResponse::ResponseType::SubsequentResponse)};
        bob.appendBool("readOnly", true);
        std::vector<BSONObj> additionalParticipants = {
            BSON("shardId" << kTestShardIds[1] << "readOnly" << true)};
        bob.appendElements(
            BSON(TxnResponseMetadata::kAdditionalParticipantsFieldName << additionalParticipants));
        return bob.obj();
    });

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Process responses.
    ASSERT_TRUE(arm->ready());
    ASSERT_OK(arm->nextReady().getStatus());

    auto addedShard = TransactionRouter::get(operationContext()).getParticipant(kTestShardIds[1]);
    ASSERT(addedShard);
    ASSERT_EQ(addedShard->readOnly, TransactionRouter::Participant::ReadOnly::kReadOnly);
}

TEST_F(AsyncResultsMergerTest, ProcessAdditionalParticipantsEvenIfKilled) {
    unittest::ServerParameterGuard featureFlagController("featureFlagAllowAdditionalParticipants",
                                                         true);

    auto lsid = makeLogicalSessionIdForTest();
    operationContext()->setLogicalSessionId(lsid);

    const TxnNumber txnNumber = 5;
    operationContext()->setTxnNumber(txnNumber);

    operationContext()->setInMultiDocumentTransaction();

    RouterOperationContextSession session(operationContext());
    TransactionRouter::get(operationContext())
        .beginOrContinueTxn(
            operationContext(), txnNumber, TransactionRouter::TransactionActions::kStart);
    TransactionRouter::get(operationContext()).setDefaultAtClusterTime(operationContext());

    std::vector<RemoteCursor> cursors;
    cursors.emplace_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    // The first scheduled getMore should pass the txnNumber the ARM was constructed with.
    ASSERT_OK(arm->nextEvent().getStatus());
    arm->detachFromOperationContext();
    // The reply comes after we've sent the request.
    onCommand([&](const auto& request) {
        ASSERT(request.cmdObj["getMore"]);

        ASSERT_EQ(parseSessionIdFromCmd(request.cmdObj), lsid);
        ASSERT_EQ(request.cmdObj["txnNumber"].numberLong(), txnNumber);

        BSONObjBuilder bob{CursorResponse(kTestNss, 0LL, {BSON("x" << 1)})
                               .toBSON(CursorResponse::ResponseType::SubsequentResponse)};
        bob.appendBool("readOnly", true);
        std::vector<BSONObj> additionalParticipants = {
            BSON("shardId" << kTestShardIds[1] << "readOnly" << true << "term" << 5LL)};
        bob.appendElements(
            BSON(TxnResponseMetadata::kAdditionalParticipantsFieldName << additionalParticipants));
        return bob.obj();
    });

    // Proceed to kill the ARM. We haven't yet processed the additional participants.
    auto addedShard = TransactionRouter::get(operationContext()).getParticipant(kTestShardIds[1]);
    ASSERT_FALSE(addedShard);
    arm->reattachToOperationContext(operationContext());
    arm->kill(operationContext()).wait();

    // We now have killed the ARM. Additional participants should be processed, including the
    // replication term the sub-router observed for them, and the queue should be empty.
    addedShard = TransactionRouter::get(operationContext()).getParticipant(kTestShardIds[1]);
    ASSERT(addedShard);
    ASSERT_EQ(addedShard->readOnly, TransactionRouter::Participant::ReadOnly::kReadOnly);
    ASSERT(addedShard->term);
    ASSERT_EQ(*addedShard->term, 5);
    ASSERT_EQ(arm->numberOfBufferedRemoteResponses_forTest(), 0u);
}

/**
 * Common preamble for the buffered-participant-metadata tests below: turns on the
 * additional-participants feature flag, gives 'opCtx' a session and txnNumber, checks the router
 * session out and starts the transaction. Destroying it checks the session back in.
 */
class TransactionForBufferedParticipantTest {
public:
    TransactionForBufferedParticipantTest(OperationContext* opCtx, TxnNumber txnNumber)
        : _flagGuard("featureFlagAllowAdditionalParticipants", true) {
        opCtx->setLogicalSessionId(makeLogicalSessionIdForTest());
        opCtx->setTxnNumber(txnNumber);
        opCtx->setInMultiDocumentTransaction();
        _session.emplace(opCtx);

        auto txnRouter = TransactionRouter::get(opCtx);
        txnRouter.beginOrContinueTxn(
            opCtx, txnNumber, TransactionRouter::TransactionActions::kStart);
        txnRouter.setDefaultAtClusterTime(opCtx);
    }

private:
    unittest::ServerParameterGuard _flagGuard;
    boost::optional<RouterOperationContextSession> _session;
};

/**
 * Builds a getMore reply that announces 'participant' as an additional transaction participant at
 * replication term 'term'. 'nextCursorId' of 0 exhausts the remote cursor.
 */
BSONObj makeGetMoreReplyAnnouncingParticipant(const NamespaceString& nss,
                                              CursorId nextCursorId,
                                              BSONObj doc,
                                              const ShardId& participant,
                                              long long term) {
    BSONObjBuilder bob{CursorResponse(nss, nextCursorId, {std::move(doc)})
                           .toBSON(CursorResponse::ResponseType::SubsequentResponse)};
    bob.appendBool("readOnly", true);
    std::vector<BSONObj> additionalParticipants = {
        BSON("shardId" << participant << "readOnly" << true << "term" << term)};
    bob.appendElements(
        BSON(TxnResponseMetadata::kAdditionalParticipantsFieldName << additionalParticipants));
    return bob.obj();
}

TEST_F(AsyncResultsMergerTest, TermMismatchOnNextReadyDoesNotReRaiseOnCleanup) {
    TransactionForBufferedParticipantTest txn{operationContext(), TxnNumber{5}};

    std::vector<RemoteCursor> cursors;
    cursors.emplace_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    // First getMore: shard0 reports an additional participant (shard1) with term 5. shard1 is
    // enrolled and its term is recorded (first observation does not raise).
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    onCommand([&](const auto& request) {
        ASSERT(request.cmdObj["getMore"]);
        return makeGetMoreReplyAnnouncingParticipant(
            kTestNss, 1LL, BSON("x" << 1), kTestShardIds[1], 5LL);
    });
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_OK(arm->nextReady().getStatus());
    auto addedShard = TransactionRouter::get(operationContext()).getParticipant(kTestShardIds[1]);
    ASSERT(addedShard);
    ASSERT(addedShard->term);
    ASSERT_EQ(*addedShard->term, 5);

    // Second getMore: shard0 reports shard1 with a different term (6), meaning shard1 changed
    // primaries mid-transaction. The active path raises NoSuchTransaction exactly once.
    readyEvent = unittest::assertGet(arm->nextEvent());
    onCommand([&](const auto& request) {
        ASSERT(request.cmdObj["getMore"]);
        return makeGetMoreReplyAnnouncingParticipant(
            kTestNss, 0LL, BSON("x" << 2), kTestShardIds[1], 6LL);
    });
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_THROWS_CODE(arm->nextReady(), AssertionException, ErrorCodes::NoSuchTransaction);

    // The poisoned response was dequeued before processing, so the queue is empty and the
    // cleanup drains cannot re-raise the same mismatch while the original exception is active.
    ASSERT_EQ(arm->numberOfBufferedRemoteResponses_forTest(), 0u);
    arm->detachFromOperationContext();
    arm->reattachToOperationContext(operationContext());
    arm->kill(operationContext()).wait();
    ASSERT_EQ(arm->numberOfBufferedRemoteResponses_forTest(), 0u);

    // shard1 stays enrolled so a follow-up abort still reaches it.
    addedShard = TransactionRouter::get(operationContext()).getParticipant(kTestShardIds[1]);
    ASSERT(addedShard);
}

TEST_F(AsyncResultsMergerTest, TermMismatchDiscoveredOnCleanupLatchesDeferredAbort) {
    TransactionForBufferedParticipantTest txn{operationContext(), TxnNumber{5}};

    std::vector<RemoteCursor> cursors;
    cursors.emplace_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    // First getMore: shard0 announces shard1 with term 5; the active drain enrolls it.
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    onCommand([&](const auto& request) {
        ASSERT(request.cmdObj["getMore"]);
        return makeGetMoreReplyAnnouncingParticipant(
            kTestNss, 1LL, BSON("x" << 1), kTestShardIds[1], 5LL);
    });
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_OK(arm->nextReady().getStatus());
    auto addedShard = TransactionRouter::get(operationContext()).getParticipant(kTestShardIds[1]);
    ASSERT(addedShard);
    ASSERT(addedShard->term);
    ASSERT_EQ(*addedShard->term, 5);

    // Second getMore: shard0 announces shard1 with a changed term (6). The callback buffers the
    // metadata, but no nextReady() runs, so the mismatch is still queued at teardown time.
    readyEvent = unittest::assertGet(arm->nextEvent());
    onCommand([&](const auto& request) {
        ASSERT(request.cmdObj["getMore"]);
        return makeGetMoreReplyAnnouncingParticipant(
            kTestNss, 1LL, BSON("x" << 2), kTestShardIds[1], 6LL);
    });
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // The cleanup drain must not throw; it dequeues the mismatch and latches it on the router.
    arm->detachFromOperationContext();
    ASSERT_EQ(arm->numberOfBufferedRemoteResponses_forTest(), 0u);

    // shard1 stays enrolled with the originally recorded term, so the deferred abort reaches it.
    addedShard = TransactionRouter::get(operationContext()).getParticipant(kTestShardIds[1]);
    ASSERT(addedShard);
    ASSERT(addedShard->term);
    ASSERT_EQ(*addedShard->term, 5);

    // Mirror the strategy.cpp hook: the raise surfaces the latched status, then the command's
    // error path runs the implicit abort, which fans out to every enrolled participant and
    // consumes the latch.
    ASSERT_THROWS_CODE(TransactionRouter::get(operationContext()).raiseDeferredAbortIfNeeded(),
                       AssertionException,
                       ErrorCodes::NoSuchTransaction);
    auto future = launchAsync([&] {
        TransactionRouter::get(operationContext())
            .implicitlyAbortTransaction(
                operationContext(),
                Status(ErrorCodes::NoSuchTransaction,
                       "Participant changed primaries during the transaction"));
    });
    const std::set<HostAndPort> expectedAbortHosts{kTestShardHosts[0], kTestShardHosts[1]};
    std::set<HostAndPort> seenAbortHosts;
    for (size_t i = 0; i < expectedAbortHosts.size(); i++) {
        onCommandForPoolExecutor([&](const auto& request) {
            ASSERT_EQ(request.cmdObj.firstElement().fieldNameStringData(), "abortTransaction");
            seenAbortHosts.insert(request.target);
            return BSON("ok" << 1 << "readOnly" << false);
        });
    }
    future.default_timed_get();
    ASSERT_EQ(expectedAbortHosts, seenAbortHosts);
}

TEST_F(AsyncResultsMergerTest, PostKillDrainProcessesResponsesLeftUnprocessedByKill) {
    TransactionForBufferedParticipantTest txn{operationContext(), TxnNumber{5}};

    std::vector<RemoteCursor> cursors;
    cursors.emplace_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    // A getMore announces shard1; the callback queues the metadata but no nextReady() drains it.
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    onCommand([&](const auto& request) {
        ASSERT(request.cmdObj["getMore"]);
        return makeGetMoreReplyAnnouncingParticipant(
            kTestNss, 0LL, BSON("x" << 1), kTestShardIds[1], 5LL);
    });
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_EQ(arm->numberOfBufferedRemoteResponses_forTest(), 1u);

    // Kill from an opCtx outside the cursor's transaction: the kill-time drain is guarded out, so
    // the queued response survives the kill unprocessed. This stages the production window — a
    // callback completing after kill()'s one-shot drain — which the mock network cannot produce:
    // a cancelled callback delivers a non-OK response, which is never buffered.
    {
        auto foreignClient = getServiceContext()->getService()->makeClient("foreignKillClient");
        AlternativeClientRegion acr(foreignClient);
        auto foreignOpCtx = cc().makeOperationContext();
        arm->kill(foreignOpCtx.get()).wait();
    }
    ASSERT_EQ(arm->numberOfBufferedRemoteResponses_forTest(), 1u);
    ASSERT_FALSE(TransactionRouter::get(operationContext()).getParticipant(kTestShardIds[1]));

    // The owning transaction's post-kill drain processes what was left behind.
    arm->drainAdditionalTransactionParticipantsAfterKill(operationContext());

    auto addedShard = TransactionRouter::get(operationContext()).getParticipant(kTestShardIds[1]);
    ASSERT(addedShard);
    ASSERT_EQ(addedShard->readOnly, TransactionRouter::Participant::ReadOnly::kReadOnly);
    ASSERT(addedShard->term);
    ASSERT_EQ(*addedShard->term, 5);
    ASSERT_EQ(arm->numberOfBufferedRemoteResponses_forTest(), 0u);

    // Draining again on an already-empty queue is a no-op rather than a re-raise.
    arm->drainAdditionalTransactionParticipantsAfterKill(operationContext());
    ASSERT(TransactionRouter::get(operationContext()).getParticipant(kTestShardIds[1]));
}

TEST_F(AsyncResultsMergerTest, PostKillDrainLatchesTermMismatch) {
    TransactionForBufferedParticipantTest txn{operationContext(), TxnNumber{5}};

    std::vector<RemoteCursor> cursors;
    cursors.emplace_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    // First getMore: shard0 announces shard1 with term 5; the active drain enrolls and records it.
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    onCommand([&](const auto& request) {
        ASSERT(request.cmdObj["getMore"]);
        return makeGetMoreReplyAnnouncingParticipant(
            kTestNss, 1LL, BSON("x" << 1), kTestShardIds[1], 5LL);
    });
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_TRUE(arm->ready());
    ASSERT_OK(arm->nextReady().getStatus());

    // Second getMore: shard0 announces shard1 with a changed term (6); no nextReady() drains it.
    readyEvent = unittest::assertGet(arm->nextEvent());
    onCommand([&](const auto& request) {
        ASSERT(request.cmdObj["getMore"]);
        return makeGetMoreReplyAnnouncingParticipant(
            kTestNss, 1LL, BSON("x" << 2), kTestShardIds[1], 6LL);
    });
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_EQ(arm->numberOfBufferedRemoteResponses_forTest(), 1u);

    // Kill from an opCtx outside the cursor's transaction so the queued mismatch survives the kill.
    {
        auto foreignClient = getServiceContext()->getService()->makeClient("foreignKillClient");
        AlternativeClientRegion acr(foreignClient);
        auto foreignOpCtx = cc().makeOperationContext();
        arm->kill(foreignOpCtx.get()).wait();
    }
    ASSERT_EQ(arm->numberOfBufferedRemoteResponses_forTest(), 1u);

    // The owning transaction's post-kill drain observes the mismatch and latches it; the recorded
    // term stays the original one (validation raises before recording).
    arm->drainAdditionalTransactionParticipantsAfterKill(operationContext());
    ASSERT_EQ(arm->numberOfBufferedRemoteResponses_forTest(), 0u);
    auto addedShard = TransactionRouter::get(operationContext()).getParticipant(kTestShardIds[1]);
    ASSERT(addedShard);
    ASSERT(addedShard->term);
    ASSERT_EQ(*addedShard->term, 5);

    // Mirror the strategy.cpp hook: the raise surfaces the latched status, then the command's
    // error path runs the implicit abort, which fans out to every enrolled participant and
    // consumes the latch.
    ASSERT_THROWS_CODE(TransactionRouter::get(operationContext()).raiseDeferredAbortIfNeeded(),
                       AssertionException,
                       ErrorCodes::NoSuchTransaction);
    auto future = launchAsync([&] {
        TransactionRouter::get(operationContext())
            .implicitlyAbortTransaction(
                operationContext(),
                Status(ErrorCodes::NoSuchTransaction,
                       "Participant changed primaries during the transaction"));
    });
    const std::set<HostAndPort> expectedAbortHosts{kTestShardHosts[0], kTestShardHosts[1]};
    std::set<HostAndPort> seenAbortHosts;
    for (size_t i = 0; i < expectedAbortHosts.size(); i++) {
        onCommandForPoolExecutor([&](const auto& request) {
            ASSERT_EQ(request.cmdObj.firstElement().fieldNameStringData(), "abortTransaction");
            seenAbortHosts.insert(request.target);
            return BSON("ok" << 1 << "readOnly" << false);
        });
    }
    future.default_timed_get();
    ASSERT_EQ(expectedAbortHosts, seenAbortHosts);
}

/**
 * Builds a getMore reply whose transaction metadata cannot be parsed: 'readOnly' is declared as an
 * optional bool in TxnResponseMetadata, so a string value makes the IDL parse throw. Parsing
 * happens in the network callback, so a reply like this must not be able to throw out of the
 * callback.
 */
BSONObj makeGetMoreReplyWithMalformedTxnMetadata(const NamespaceString& nss,
                                                 CursorId nextCursorId) {
    BSONObjBuilder bob{CursorResponse(nss, nextCursorId, {BSON("x" << 1)})
                           .toBSON(CursorResponse::ResponseType::SubsequentResponse)};
    bob.append(TxnResponseMetadata::kReadOnlyFieldName, "notABool");
    return bob.obj();
}

TEST_F(AsyncResultsMergerTest, MalformedTxnMetadataReplyFailsTheQuery) {
    TransactionForBufferedParticipantTest txn{operationContext(), TxnNumber{5}};

    std::vector<RemoteCursor> cursors;
    cursors.emplace_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    auto readyEvent = unittest::assertGet(arm->nextEvent());
    onCommand([&](const auto& request) {
        ASSERT(request.cmdObj["getMore"]);
        return makeGetMoreReplyWithMalformedTxnMetadata(kTestNss, 0LL);
    });

    // The malformed reply must not stall the ARM: the parse failure is recorded as the merger's
    // status, so the query fails at 'nextReady()' rather than hanging.
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_TRUE(arm->ready());
    ASSERT_NOT_OK(arm->nextReady().getStatus());
    // A reply that failed to parse is never buffered for participant processing.
    ASSERT_EQ(arm->numberOfBufferedRemoteResponses_forTest(), 0u);
}

TEST_F(AsyncResultsMergerTest, MalformedTxnMetadataReplyDoesNotStallKill) {
    TransactionForBufferedParticipantTest txn{operationContext(), TxnNumber{5}};

    std::vector<RemoteCursor> cursors;
    cursors.emplace_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    auto readyEvent = unittest::assertGet(arm->nextEvent());
    onCommand([&](const auto& request) {
        ASSERT(request.cmdObj["getMore"]);
        return makeGetMoreReplyWithMalformedTxnMetadata(kTestNss, 0LL);
    });

    // The parse failure is recorded rather than thrown out of the network callback, so 'kill()'
    // completes instead of stalling the cursor.
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    arm->kill(operationContext()).wait();
    ASSERT_EQ(arm->numberOfBufferedRemoteResponses_forTest(), 0u);
}

TEST_F(AsyncResultsMergerTest, MalformedTxnMetadataReplyFailsQueryWhileAnotherRemoteIsPending) {
    TransactionForBufferedParticipantTest txn{operationContext(), TxnNumber{5}};

    // A sorted merge with two remotes: the merger cannot pick a result until both have responded.
    BSONObj findCmd = fromjson("{find: 'testcoll', sort: {_id: 1}}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 5, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 6, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // Exactly one remote responds, with an otherwise-valid batch but malformed transaction
    // metadata.
    scheduleNetworkResponseObjs({makeGetMoreReplyWithMalformedTxnMetadata(kTestNss, 0LL)});
    ASSERT_TRUE(networkHasReadyRequests());  // The second remote's getMore is still outstanding.

    // Because the parse failure is recorded as the merger's status, the merger becomes ready and
    // the error is delivered immediately, without waiting for the pending remote.
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_TRUE(arm->ready());
    ASSERT_NOT_OK(arm->nextReady().getStatus());
}

DEATH_TEST_F(AsyncResultsMergerTestDeathTest,
             ShouldFailIfAskedToPerformGetMoresWithoutAnOpCtx,
             "Cannot schedule a getMore without an OperationContext") {
    BSONObj findCmd = fromjson("{find: 'testcoll', tailable: true, awaitData: true}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 123, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    ASSERT_FALSE(arm->ready());
    arm->detachFromOperationContext();
    arm->scheduleGetMores().ignore();  // Should crash.
}

TEST_F(AsyncResultsMergerTest, ShouldNotScheduleGetMoresWithoutAnOperationContext) {
    BSONObj findCmd = fromjson("{find: 'testcoll', tailable: true, awaitData: true}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 123, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // While detached from the OperationContext, schedule an empty batch response. Because the
    // response is empty and this is a tailable cursor, the ARM will need to run another getMore on
    // that host, but it should not schedule this without a non-null OperationContext.
    arm->detachFromOperationContext();
    {
        std::vector<CursorResponse> responses;
        std::vector<BSONObj> emptyBatch;
        responses.emplace_back(kTestNss, CursorId(123), emptyBatch);
        scheduleNetworkResponses(std::move(responses));
    }

    ASSERT_FALSE(arm->ready());
    ASSERT_FALSE(networkHasReadyRequests());  // Tests that we haven't asked for the next batch yet.

    // After manually requesting the next getMore, the ARM should be ready.
    arm->reattachToOperationContext(operationContext());

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_OK(arm->scheduleGetMores());

    readyEvent = unittest::assertGet(arm->nextEvent());

    // Schedule the next getMore response.
    {
        std::vector<CursorResponse> responses;
        std::vector<BSONObj> nonEmptyBatch = {fromjson("{_id: 1}")};
        responses.emplace_back(kTestNss, CursorId(123), nonEmptyBatch);
        scheduleNetworkResponses(std::move(responses));
    }

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_FALSE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());

    arm->kill(operationContext()).wait();
}

TEST_F(AsyncResultsMergerTest, IncludeQueryStatsMetricsIncludedInGetMore) {
    // Test that the legacy option is set correctly when the feature flag is disabled.
    // TODO (SERVER-123320): Remove this test completely when the feature flag is removed.
    unittest::ServerParameterGuard controller("featureFlagIncludeMetricsObjectOption", false);
    auto runGetMore = [this](bool requestParams) {
        BSONObj findCmd = fromjson("{find: 'testcoll', sort: {_id: 1}}");
        std::vector<RemoteCursor> cursors;
        cursors.push_back(makeRemoteCursor(
            kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 5, {})));

        auto params = makeARMParamsFromExistingCursors(std::move(cursors), findCmd);
        params.setRequestQueryStatsFromRemotes(requestParams);

        auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

        // Schedule the request for the getMore.
        auto readyEvent = unittest::assertGet(arm->nextEvent());

        // Stash the request so we can inspect it.
        auto cmd = getNthPendingRequest(0u).cmdObj;

        // Schedule a response.
        std::vector<CursorResponse> responses;
        std::vector<BSONObj> nonEmptyBatch = {fromjson("{_id: 1}")};
        responses.emplace_back(kTestNss, CursorId(0), nonEmptyBatch);
        scheduleNetworkResponses(std::move(responses));

        ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

        // Kill the ARM.
        arm->kill(operationContext()).wait();

        return cmd;
    };

    {
        // The original query was not selected for query stats - we don't expect to see the flag.
        auto cmd = runGetMore(false);
        ASSERT_TRUE(cmd["includeQueryStatsMetrics"].eoo());
    }

    {
        // The original query was selected for query stats - we expect to see the flag true.
        auto cmd = runGetMore(true);
        ASSERT_TRUE(cmd["includeQueryStatsMetrics"].Bool());
    }
}

TEST_F(AsyncResultsMergerTest, IncludeMetricsQueryStatsIncludedInGetMoreWithFeatureFlag) {
    // Test that the new option is set correctly when the feature flag is enabled.
    unittest::ServerParameterGuard controller("featureFlagIncludeMetricsObjectOption", true);
    auto runGetMore = [this](bool requestParams) {
        BSONObj findCmd = fromjson("{find: 'testcoll', sort: {_id: 1}}");
        std::vector<RemoteCursor> cursors;
        cursors.push_back(makeRemoteCursor(
            kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 5, {})));

        auto params = makeARMParamsFromExistingCursors(std::move(cursors), findCmd);
        IncludeMetrics im;
        im.setQueryStats(requestParams);
        setRequestRemoteMetrics(im, params, operationContext());

        auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

        // Schedule the request for the getMore.
        auto readyEvent = unittest::assertGet(arm->nextEvent());

        // Stash the request so we can inspect it.
        auto cmd = getNthPendingRequest(0u).cmdObj;

        // Schedule a response.
        std::vector<CursorResponse> responses;
        std::vector<BSONObj> nonEmptyBatch = {fromjson("{_id: 1}")};
        responses.emplace_back(kTestNss, CursorId(0), nonEmptyBatch);
        scheduleNetworkResponses(std::move(responses));

        ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

        // Kill the ARM.
        arm->kill(operationContext()).wait();

        return cmd;
    };

    {
        // The original query was not selected for query stats - we don't expect to see the flag.
        auto cmd = runGetMore(false);
        ASSERT_TRUE(cmd["includeMetrics"].eoo() ||
                    !cmd["includeMetrics"].Obj()["queryStats"].Bool());
        ASSERT_TRUE(cmd["includeQueryStatsMetrics"].eoo());
    }

    {
        // The original query was selected for query stats - we expect to see the flag true.
        auto cmd = runGetMore(true);
        ASSERT_TRUE(cmd["includeMetrics"].Obj()["queryStats"].Bool());
        ASSERT_TRUE(cmd["includeQueryStatsMetrics"].eoo());
    }
}

TEST_F(AsyncResultsMergerTest, RemoteMetricsAggregatedLocally) {
    auto scheduleResponse = [&](CursorId id, std::vector<BSONObj> batch, CursorMetrics metrics) {
        std::vector<CursorResponse> responses;
        responses.emplace_back(kTestNss,
                               id,
                               std::move(batch),
                               /*atClusterTime=*/boost::none,
                               /*postBatchResumeToken=*/boost::none,
                               /*writeConcernError=*/boost::none,
                               /*varsField=*/boost::none,
                               /*explainField=*/boost::none,
                               /*cursorType=*/boost::none,
                               std::move(metrics));
        scheduleNetworkResponses(std::move(responses));
    };

    CursorId id(123);

    AsyncResultsMergerParams params;
    params.setNss(kTestNss);

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, id, {})));
    params.setRemotes(std::move(cursors));

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);

    // Schedule the request for a getMore.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // Schedule a response.
    {
        CursorMetrics metrics(/*keysExamined=*/2,
                              /*docsExamined=*/5,
                              /*bytesRead=*/13,
                              /*readingTimeMicros=*/17,
                              /*workingTimeMillis=*/7,
                              /*hasSortStage=*/false,
                              /*usedDisk=*/true,
                              /*fromMultiPlanner=*/true,
                              /*fromPlanCache=*/true);
        metrics.setPlanningTimeMicros(100);
        metrics.setNDocsSampled(15);
        metrics.setCpuNanos(37);
        metrics.setNumInterruptChecks(3);
        metrics.setNMatched(1);
        metrics.setNUpserted(0);
        metrics.setNModified(1);
        metrics.setNDeleted(0);
        metrics.setNInserted(0);
        CardinalityEstimationMethods ceMethods1;
        ceMethods1.setHistogram(2);
        metrics.setCardinalityEstimationMethods(ceMethods1);
        metrics.setDelinquentAcquisitions(3);
        metrics.setTotalAcquisitionDelinquencyMillis(100);
        metrics.setMaxAcquisitionDelinquencyMillis(80);
        metrics.setTotalTimeQueuedMicros(400);
        metrics.setTotalAdmissions(5);
        metrics.setWasLoadShed(false);
        metrics.setWasDeprioritized(false);
        metrics.setWasMarkedNonDeprioritizable(false);
        metrics.setOverdueInterruptApproxMaxMillis(100);
        metrics.setClusterPeakTrackedMemBytes(100);
        plan_shape_counters::PlanShapeCounts planShapeCounts;
        planShapeCounts.increment(plan_shape_counters::PlanShapeCounter::kCollscan, 2);
        planShapeCounts.increment(plan_shape_counters::PlanShapeCounter::kIxscanFetch, 1);
        planShapeCounts.increment(plan_shape_counters::QsnNodeCounter::kCollscanWithFilter, 2);
        planShapeCounts.increment(plan_shape_counters::AccessPathCounter::kCollscan, 2);
        metrics.setPlanShapeCounts(planShapeCounts);
        scheduleResponse(id, {fromjson("{_id: 1}")}, std::move(metrics));
    }

    // Wait for the batch to be processed and read the single object.
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_FALSE(unittest::assertGet(arm->nextReady()).isEOF());

    // Schedule the request for a second getMore.
    readyEvent = unittest::assertGet(arm->nextEvent());

    {
        auto remoteMetrics = arm->peekMetrics_forTest();
        ASSERT_EQ(remoteMetrics.keysExamined, 2);
        ASSERT_EQ(remoteMetrics.docsExamined, 5);
        ASSERT_EQ(remoteMetrics.bytesRead, 13);
        ASSERT_EQ(remoteMetrics.readingTime, Microseconds(17));
        ASSERT_EQ(remoteMetrics.clusterWorkingTime, Milliseconds(7));
        ASSERT_EQ(remoteMetrics.hasSortStage, false);
        ASSERT_EQ(remoteMetrics.usedDisk, true);
        ASSERT_EQ(remoteMetrics.fromMultiPlanner, true);
        ASSERT_EQ(remoteMetrics.fromPlanCache, true);
        ASSERT_EQ(remoteMetrics.cpuNanos, Nanoseconds(37));
        ASSERT_EQ(remoteMetrics.delinquentAcquisitions, 3);
        ASSERT_EQ(remoteMetrics.totalAcquisitionDelinquency, Milliseconds(100));
        ASSERT_EQ(remoteMetrics.maxAcquisitionDelinquency, Milliseconds(80));
        ASSERT_EQ(remoteMetrics.totalTimeQueuedMicros, Microseconds(400));
        ASSERT_EQ(remoteMetrics.totalAdmissions, 5);
        ASSERT_FALSE(remoteMetrics.wasLoadShed);
        ASSERT_FALSE(remoteMetrics.wasDeprioritized);
        ASSERT_FALSE(remoteMetrics.wasMarkedNonDeprioritizable);
        ASSERT_EQ(remoteMetrics.numInterruptChecks, 3);
        ASSERT_EQ(remoteMetrics.overdueInterruptApproxMax, Milliseconds(100));
        ASSERT_EQ(remoteMetrics.nMatched, 1);
        ASSERT_EQ(remoteMetrics.nUpserted, 0);
        ASSERT_EQ(remoteMetrics.nModified, 1);
        ASSERT_EQ(remoteMetrics.nDeleted, 0);
        ASSERT_EQ(remoteMetrics.nInserted, 0);
        ASSERT_EQ(remoteMetrics.planningTime, Microseconds(100));
        ASSERT_EQ(remoteMetrics.cardinalityEstimationMethods.getHistogram().value_or(0), 2);
        ASSERT_EQ(remoteMetrics.cardinalityEstimationMethods.getSampling().value_or(0), 0);
        ASSERT_EQ(remoteMetrics.cardinalityEstimationMethods.getHeuristics().value_or(0), 0);
        ASSERT_EQ(remoteMetrics.cardinalityEstimationMethods.getMixed().value_or(0), 0);
        ASSERT_EQ(remoteMetrics.cardinalityEstimationMethods.getMetadata().value_or(0), 0);
        ASSERT_EQ(remoteMetrics.cardinalityEstimationMethods.getCode().value_or(0), 0);
        ASSERT_EQ(remoteMetrics.nDocsSampled, 15);
        ASSERT_EQ(remoteMetrics.clusterPeakTrackedMemBytes, 100);
        ASSERT_EQ(remoteMetrics.planShapeCounts.getCount(
                      plan_shape_counters::PlanShapeCounter::kCollscan),
                  2);
        ASSERT_EQ(remoteMetrics.planShapeCounts.getCount(
                      plan_shape_counters::PlanShapeCounter::kIxscanFetch),
                  1);
        ASSERT_EQ(remoteMetrics.planShapeCounts.getCount(
                      plan_shape_counters::QsnNodeCounter::kCollscanWithFilter),
                  2);
        ASSERT_EQ(remoteMetrics.planShapeCounts.getCount(
                      plan_shape_counters::AccessPathCounter::kCollscan),
                  2);
    }

    // Schedule a second response.
    {
        CursorMetrics metrics(/*keysExamined=*/7,
                              /*docsExamined=*/11,
                              /*bytesRead=*/17,
                              /*readingTimeMicros=*/19,
                              /*workingTimeMillis=*/13,
                              /*hasSortStage=*/false,
                              /*usedDisk=*/true,
                              /*fromMultiPlanner=*/true,
                              /*fromPlanCache=*/false);
        metrics.setPlanningTimeMicros(150);
        metrics.setNDocsSampled(16);
        metrics.setCpuNanos(121);
        metrics.setNumInterruptChecks(2);
        metrics.setNMatched(2);
        metrics.setNUpserted(1);
        metrics.setNModified(2);
        metrics.setNDeleted(1);
        metrics.setNInserted(1);
        CardinalityEstimationMethods ceMethods2;
        ceMethods2.setHistogram(1);
        ceMethods2.setSampling(1);
        metrics.setCardinalityEstimationMethods(ceMethods2);
        metrics.setDelinquentAcquisitions(2);
        metrics.setTotalAcquisitionDelinquencyMillis(150);
        metrics.setMaxAcquisitionDelinquencyMillis(120);
        metrics.setTotalTimeQueuedMicros(200);
        metrics.setTotalAdmissions(6);
        metrics.setWasLoadShed(true);
        metrics.setWasDeprioritized(true);
        metrics.setWasMarkedNonDeprioritizable(true);
        metrics.setOverdueInterruptApproxMaxMillis(200);
        metrics.setClusterPeakTrackedMemBytes(400);
        plan_shape_counters::PlanShapeCounts planShapeCounts;
        planShapeCounts.increment(plan_shape_counters::PlanShapeCounter::kCollscan, 1);
        planShapeCounts.increment(plan_shape_counters::PlanShapeCounter::kIxscanProject, 1);
        planShapeCounts.increment(plan_shape_counters::QsnNodeCounter::kCollscanWithFilter, 1);
        planShapeCounts.increment(plan_shape_counters::AccessPathCounter::kBtreeIxscan, 1);
        metrics.setPlanShapeCounts(planShapeCounts);
        scheduleResponse(CursorId(0), {fromjson("{_id: 2}")}, std::move(metrics));
    }

    // Wait for the final batch to be processed and read the object.
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_FALSE(unittest::assertGet(arm->nextReady()).isEOF());

    {
        // Metrics aggregated, result should be the sum of the responses.
        auto remoteMetrics = arm->takeMetrics();
        ASSERT_EQ(remoteMetrics.keysExamined, 9);
        ASSERT_EQ(remoteMetrics.docsExamined, 16);
        ASSERT_EQ(remoteMetrics.bytesRead, 30);
        ASSERT_EQ(remoteMetrics.readingTime, Microseconds(36));
        ASSERT_EQ(remoteMetrics.clusterWorkingTime, Milliseconds(20));
        ASSERT_EQ(remoteMetrics.hasSortStage, false);
        ASSERT_EQ(remoteMetrics.usedDisk, true);
        ASSERT_EQ(remoteMetrics.fromMultiPlanner, true);
        ASSERT_EQ(remoteMetrics.fromPlanCache, false);
        ASSERT_EQ(remoteMetrics.cpuNanos, Nanoseconds(158));
        ASSERT_EQ(remoteMetrics.delinquentAcquisitions, 5);
        ASSERT_EQ(remoteMetrics.totalAcquisitionDelinquency, Milliseconds(250));
        ASSERT_EQ(remoteMetrics.maxAcquisitionDelinquency, Milliseconds(120));
        ASSERT_EQ(remoteMetrics.totalTimeQueuedMicros, Microseconds(600));
        ASSERT_EQ(remoteMetrics.totalAdmissions, 11);
        ASSERT_TRUE(remoteMetrics.wasLoadShed);
        ASSERT_TRUE(remoteMetrics.wasDeprioritized);
        ASSERT_TRUE(remoteMetrics.wasMarkedNonDeprioritizable);
        ASSERT_EQ(remoteMetrics.numInterruptChecks, 5);
        ASSERT_EQ(remoteMetrics.overdueInterruptApproxMax, Milliseconds(200));
        ASSERT_EQ(remoteMetrics.nMatched, 3);
        ASSERT_EQ(remoteMetrics.nUpserted, 1);
        ASSERT_EQ(remoteMetrics.nModified, 3);
        ASSERT_EQ(remoteMetrics.nDeleted, 1);
        ASSERT_EQ(remoteMetrics.nInserted, 1);
        ASSERT_EQ(remoteMetrics.planningTime, Microseconds(250));
        ASSERT_EQ(remoteMetrics.cardinalityEstimationMethods.getHistogram().value_or(0), 3);
        ASSERT_EQ(remoteMetrics.cardinalityEstimationMethods.getSampling().value_or(0), 1);
        ASSERT_EQ(remoteMetrics.cardinalityEstimationMethods.getHeuristics().value_or(0), 0);
        ASSERT_EQ(remoteMetrics.cardinalityEstimationMethods.getMixed().value_or(0), 0);
        ASSERT_EQ(remoteMetrics.cardinalityEstimationMethods.getMetadata().value_or(0), 0);
        ASSERT_EQ(remoteMetrics.cardinalityEstimationMethods.getCode().value_or(0), 0);
        ASSERT_EQ(remoteMetrics.nDocsSampled, 31);
        ASSERT_EQ(remoteMetrics.clusterPeakTrackedMemBytes, 500);
        ASSERT_EQ(remoteMetrics.planShapeCounts.getCount(
                      plan_shape_counters::PlanShapeCounter::kCollscan),
                  3);
        ASSERT_EQ(remoteMetrics.planShapeCounts.getCount(
                      plan_shape_counters::PlanShapeCounter::kIxscanFetch),
                  1);
        ASSERT_EQ(remoteMetrics.planShapeCounts.getCount(
                      plan_shape_counters::PlanShapeCounter::kIxscanProject),
                  1);
        ASSERT_EQ(remoteMetrics.planShapeCounts.getCount(
                      plan_shape_counters::QsnNodeCounter::kCollscanWithFilter),
                  3);
        ASSERT_EQ(remoteMetrics.planShapeCounts.getCount(
                      plan_shape_counters::AccessPathCounter::kCollscan),
                  2);
        ASSERT_EQ(remoteMetrics.planShapeCounts.getCount(
                      plan_shape_counters::AccessPathCounter::kBtreeIxscan),
                  1);
    }

    {
        // Metrics should have been reset to a zero state.
        auto remoteMetrics = arm->peekMetrics_forTest();
        ASSERT_EQ(remoteMetrics.keysExamined, 0);
        ASSERT_EQ(remoteMetrics.docsExamined, 0);
        ASSERT_EQ(remoteMetrics.clusterWorkingTime, Milliseconds(0));
        ASSERT_EQ(remoteMetrics.hasSortStage, false);
        ASSERT_EQ(remoteMetrics.usedDisk, false);
        ASSERT_EQ(remoteMetrics.fromMultiPlanner, false);
        ASSERT_EQ(remoteMetrics.fromPlanCache, true);
        ASSERT_EQ(remoteMetrics.cpuNanos, Nanoseconds(0));
        ASSERT_EQ(remoteMetrics.delinquentAcquisitions, 0);
        ASSERT_EQ(remoteMetrics.totalAcquisitionDelinquency, Milliseconds(0));
        ASSERT_EQ(remoteMetrics.maxAcquisitionDelinquency, Milliseconds(0));
        ASSERT_EQ(remoteMetrics.totalTimeQueuedMicros, Microseconds(0));
        ASSERT_EQ(remoteMetrics.totalAdmissions, 0);
        ASSERT_FALSE(remoteMetrics.wasLoadShed);
        ASSERT_FALSE(remoteMetrics.wasDeprioritized);
        ASSERT_FALSE(remoteMetrics.wasMarkedNonDeprioritizable);
        ASSERT_EQ(remoteMetrics.numInterruptChecks, 0);
        ASSERT_EQ(remoteMetrics.overdueInterruptApproxMax, Milliseconds(0));
        ASSERT_EQ(remoteMetrics.nMatched, 0);
        ASSERT_EQ(remoteMetrics.nUpserted, 0);
        ASSERT_EQ(remoteMetrics.nModified, 0);
        ASSERT_EQ(remoteMetrics.nDeleted, 0);
        ASSERT_EQ(remoteMetrics.nInserted, 0);
        ASSERT_EQ(remoteMetrics.planningTime, Microseconds(0));
        ASSERT_EQ(remoteMetrics.nDocsSampled, 0);
        ASSERT_EQ(remoteMetrics.clusterPeakTrackedMemBytes, 0);
        ASSERT_TRUE(remoteMetrics.planShapeCounts.empty());
    }

    // Read the EOF
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
}

TEST_F(AsyncResultsMergerTest, CanAccessParams) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 5, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    // Check actual parameters.
    ASSERT_EQ(kTestNss, arm->params().getNss());
    ASSERT_EQ(1, arm->params().getRemotes().size());

    // Schedule requests. We need to do this because the dtor of AsyncResultsMerger fires an
    // assertion if the remotes are not exhausted and the AsyncResultsMerger hasn't been killed.
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {fromjson("{_id: 1}"), fromjson("{_id: 2}"), fromjson("{_id: 3}")};
    responses.emplace_back(kTestNss, CursorId(0), batch);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Now the AsyncResultsMerger can go out of scope without triggering the assertion failure.
    ASSERT_TRUE(arm->remotesExhausted());
}

// Test that calling 'undoNextReady()' fails if the undo mode is disabled.
DEATH_TEST_REGEX_F(AsyncResultsMergerTestDeathTest,
                   UndoNextReadyFailsIfNoUndoModeNotEnabled,
                   "Tripwire assertion.*11057500") {
    std::vector<RemoteCursor> cursors;
    auto arm = makeARMFromExistingCursors(std::move(cursors));
    arm->disableUndoNextReadyMode();

    ASSERT_THROWS_CODE(arm->undoNextReady(), AssertionException, 11057500);
}

// Test that calling 'undoNextReady()' does not return results if the ARM has a non-OK status code.
TEST_F(AsyncResultsMergerTest, UndoNextReadyFetchingUndoneFailsIfStatusContainsAnError) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 2, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));
    arm->enableUndoNextReadyMode();

    // First shard responds.
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    BSONObj doc = BSON("_id" << 1);
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1 = {doc};
    responses.emplace_back(kTestNss, CursorId(1), batch1);

    scheduleNetworkResponses(std::move(responses));

    // ARM returns results from first shard immediately.
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // ARM is ready to return first results.
    ASSERT_TRUE(arm->ready());

    ASSERT_BSONOBJ_EQ(doc, *unittest::assertGet(arm->nextReady()).getResult());

    // Make second shard respond with an error.
    readyEvent = unittest::assertGet(arm->nextEvent());
    scheduleErrorResponse(executor::RemoteCommandResponse::make_forTest(
        Status(ErrorCodes::BadValue, "bad thing happened")));
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    arm->undoNextReady();

    ASSERT_EQ(ErrorCodes::BadValue, arm->nextReady().getStatus().code());
}

// Test 'undoNextReady()' for unsorted results merging.
TEST_F(AsyncResultsMergerTest, UndoNextReadyUnsorted) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 2, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));
    arm->enableUndoNextReadyMode();

    // Schedule request.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // First shard responds; the handleBatchResponse callback is run and ARM's remote gets updated.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1 = {BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)};
    responses.emplace_back(kTestNss, CursorId(1), batch1);
    std::vector<BSONObj> batch2 = {BSON("_id" << 4), BSON("_id" << 5), BSON("_id" << 0)};
    responses.emplace_back(kTestNss, CursorId(2), batch2);

    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    for (int i = 1; i <= 6; ++i) {
        int expectedValue = i <= 5 ? i : 0;

        // Fetch next value.
        ASSERT_TRUE(arm->ready());
        ASSERT_BSONOBJ_EQ(BSON("_id" << expectedValue),
                          *unittest::assertGet(arm->nextReady()).getResult());

        // Undo last 'nextReady()' call. This won't reset the high water mark as the
        // AsyncResultsMerger does not run in sorted-tailable mode.
        BSONObj hwm = arm->getHighWaterMark();
        arm->undoNextReady();
        ASSERT_BSONOBJ_EQ(hwm, arm->getHighWaterMark());

        // Refetch result that was previously "undone".
        ASSERT_TRUE(arm->ready());
        ASSERT_BSONOBJ_EQ(BSON("_id" << expectedValue),
                          *unittest::assertGet(arm->nextReady()).getResult());
    }

    // No more data to fetch, but also the remotes aren't exhausted because the cursors are not
    // closed.
    ASSERT_FALSE(arm->ready());
    ASSERT_FALSE(arm->remotesExhausted());
}

// Test 'undoNextReady()' after cursor for undone result was already closed.
DEATH_TEST_REGEX_F(AsyncResultsMergerTestDeathTest,
                   UndoNextReadyAfterCursorForResultWasClosed,
                   "Tripwire assertion.*11057502") {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));
    arm->enableUndoNextReadyMode();

    // Schedule request.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // First shard responds; the handleBatchResponse callback is run and ARM's remote gets updated.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1 = {BSON("_id" << 1)};
    responses.emplace_back(kTestNss, CursorId(1), batch1);

    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Fetch first value.
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(BSON("_id" << 1), *unittest::assertGet(arm->nextReady()).getResult());

    // Close cursor.
    arm->closeShardCursors({kTestShardIds[0]}, ShardTag::kDefault);

    // ARM throws because undo was done for a closed cursor.
    ASSERT_THROWS_CODE(arm->undoNextReady(), AssertionException, 11057502);
}

// Test 'undoNextReady()' for sorted results merging.
TEST_F(AsyncResultsMergerTest, UndoNextReadySorted) {
    BSONObj findCmd = fromjson("{find: 'testcoll', sort: {_id: 1}}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 2, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);
    arm->enableUndoNextReadyMode();

    // Schedule requests.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1, batch2;
    constexpr int n = 9;
    for (int i = 0; i <= n; ++i) {
        // The order in which documents are pulled from the shards here is shard0, shard1, shard0,
        // shard1 etc.
        batch1.push_back(BSON("$sortKey" << BSON_ARRAY(i * 2)));
        batch2.push_back(BSON("$sortKey" << BSON_ARRAY(i * 2 + 1)));
    }
    responses.emplace_back(kTestNss, CursorId(0), batch1);
    responses.emplace_back(kTestNss, CursorId(0), batch2);
    scheduleNetworkResponses(std::move(responses));

    // ARM returns all results in sorted order.
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    for (int i = 0; i <= n * 2 + 1; ++i) {
        ASSERT_TRUE(arm->ready());
        ASSERT_BSONOBJ_EQ(BSON("$sortKey" << BSON_ARRAY(i)),
                          *unittest::assertGet(arm->nextReady()).getResult());

        // Undo last 'nextReady()' call. This won't reset the high water mark as the
        // AsyncResultsMerger does not run in sorted-tailable mode.
        BSONObj hwm = arm->getHighWaterMark();
        arm->undoNextReady();
        ASSERT_BSONOBJ_EQ(hwm, arm->getHighWaterMark());

        // Refetch result that was previously "undone".
        ASSERT_TRUE(arm->ready());
        ASSERT_BSONOBJ_EQ(BSON("$sortKey" << BSON_ARRAY(i)),
                          *unittest::assertGet(arm->nextReady()).getResult());
    }

    // No more data to fetch, and the remotes are exhausted because the cursors are closed.
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(arm->remotesExhausted());
}

// Test 'undoNextReady()' for sorted, tailable results merging.
TEST_F(AsyncResultsMergerTest, UndoNextReadySortedTailable) {
    AsyncResultsMergerParams params;
    params.setNss(kTestNss);

    auto pbrt0 = makePostBatchResumeToken(Timestamp(1, 1));

    std::vector<RemoteCursor> cursors;
    std::vector<BSONObj> batch = {};
    cursors.push_back(makeRemoteCursor(kTestShardIds[0],
                                       kTestShardHosts[0],
                                       CursorResponse(kTestNss, 1, batch, boost::none, pbrt0)));
    cursors.push_back(makeRemoteCursor(kTestShardIds[1],
                                       kTestShardHosts[1],
                                       CursorResponse(kTestNss, 2, batch, boost::none, pbrt0)));
    params.setRemotes(std::move(cursors));
    params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
    params.setSort(change_stream_constants::kSortSpec);

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);
    arm->setHighWaterMark(pbrt0);
    arm->enableUndoNextReadyMode();

    // Schedule requests.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch1, batch2;

    auto buildPBRT = [](int i) {
        return makePostBatchResumeToken(Timestamp(42, i));
    };
    auto buildDocument = [&](int i) {
        auto pbrt = buildPBRT(i);
        return BSON("_id" << pbrt << "$sortKey" << BSON_ARRAY(pbrt) << "value" << i);
    };

    constexpr int n = 9;
    for (int i = 0; i <= n; ++i) {
        // The order in which documents are pulled from the shards here is shard0, shard1, shard0,
        // shard1 etc.
        batch1.push_back(buildDocument(i * 2));
        batch2.push_back(buildDocument(i * 2 + 1));
    }

    auto pbrtEnd = makePostBatchResumeToken(Timestamp(99, 0));
    responses.emplace_back(kTestNss, CursorId(0), batch1, boost::none, pbrtEnd);
    responses.emplace_back(kTestNss, CursorId(0), batch2, boost::none, pbrtEnd);
    scheduleNetworkResponses(std::move(responses));

    // ARM returns all results in sorted order.
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    for (int i = 0; i <= n * 2 + 1; ++i) {
        ASSERT_TRUE(arm->ready());

        const BSONObj doc = buildDocument(i);

        ASSERT_BSONOBJ_EQ(doc, *unittest::assertGet(arm->nextReady()).getResult());

        // Undo last 'nextReady()' call.
        arm->undoNextReady();

        // Refetch result that was previously "undone". This also moves the high water mark forward.
        ASSERT_TRUE(arm->ready());
        ASSERT_BSONOBJ_EQ(doc, *unittest::assertGet(arm->nextReady()).getResult());
    }

    // No more data to fetch, and the remotes are exhausted because the cursors are closed.
    ASSERT_FALSE(arm->ready());
    ASSERT_TRUE(arm->remotesExhausted());
}

// Test calling 'undoNextReady()' after more results have arrived.
TEST_F(AsyncResultsMergerTest, UndoNextReadySortedWithMoreResultsArriving) {
    AsyncResultsMergerParams params;
    params.setNss(kTestNss);

    auto pbrt0 = makePostBatchResumeToken(Timestamp(1, 1));

    std::vector<RemoteCursor> cursors;
    std::vector<BSONObj> batch = {};
    cursors.push_back(makeRemoteCursor(kTestShardIds[0],
                                       kTestShardHosts[0],
                                       CursorResponse(kTestNss, 1, batch, boost::none, pbrt0)));
    cursors.push_back(makeRemoteCursor(kTestShardIds[1],
                                       kTestShardHosts[1],
                                       CursorResponse(kTestNss, 2, batch, boost::none, pbrt0)));
    params.setRemotes(std::move(cursors));
    params.setTailableMode(TailableModeEnum::kTailableAndAwaitData);
    params.setSort(change_stream_constants::kSortSpec);

    auto arm = buildARM(std::move(params), /*recognizeControlEvents=*/false);
    arm->setHighWaterMark(pbrt0);
    arm->enableUndoNextReadyMode();

    // Schedule requests.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    auto pbrt1 = makePostBatchResumeToken(Timestamp(23, 1));
    auto pbrt2 = makePostBatchResumeToken(Timestamp(23, 2));
    auto pbrt3 = makePostBatchResumeToken(Timestamp(42, 1));
    auto pbrt4 = makePostBatchResumeToken(Timestamp(42, 2));
    auto pbrt5 = makePostBatchResumeToken(Timestamp(99, 0));
    auto pbrt6 = makePostBatchResumeToken(Timestamp(99, 1));
    auto pbrt7 = makePostBatchResumeToken(Timestamp(99, 2));

    BSONObj doc1 = BSON("_id" << pbrt1 << "$sortKey" << BSON_ARRAY(pbrt1) << "value" << 1);
    BSONObj doc2 = BSON("_id" << pbrt2 << "$sortKey" << BSON_ARRAY(pbrt2) << "value" << 2);
    BSONObj doc3 = BSON("_id" << pbrt3 << "$sortKey" << BSON_ARRAY(pbrt3) << "value" << 3);
    BSONObj doc4 = BSON("_id" << pbrt4 << "$sortKey" << BSON_ARRAY(pbrt4) << "value" << 4);
    BSONObj doc5 = BSON("_id" << pbrt5 << "$sortKey" << BSON_ARRAY(pbrt5) << "value" << 5);
    BSONObj doc6 = BSON("_id" << pbrt6 << "$sortKey" << BSON_ARRAY(pbrt6) << "value" << 6);
    BSONObj doc7 = BSON("_id" << pbrt7 << "$sortKey" << BSON_ARRAY(pbrt7) << "value" << 7);

    std::vector<BSONObj> batch1 = {doc1, doc3, doc5};
    std::vector<BSONObj> batch2 = {doc2, doc4};

    std::vector<CursorResponse> responses;
    responses.emplace_back(kTestNss, CursorId(1), batch1, boost::none, pbrt5);
    responses.emplace_back(kTestNss, CursorId(2), batch2, boost::none, pbrt4);
    scheduleNetworkResponses(std::move(responses));

    // ARM returns all results in sorted order.
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Pop first result.
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(pbrt0, arm->getHighWaterMark());
    ASSERT_BSONOBJ_EQ(doc1, *unittest::assertGet(arm->nextReady()).getResult());

    // Push back first result and fetch it again.
    ASSERT_BSONOBJ_EQ(pbrt1, arm->getHighWaterMark());
    arm->undoNextReady();

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(doc1, *unittest::assertGet(arm->nextReady()).getResult());

    // Pop second result.
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(pbrt1, arm->getHighWaterMark());
    ASSERT_BSONOBJ_EQ(doc2, *unittest::assertGet(arm->nextReady()).getResult());

    // Push back second result and fetch it again.
    ASSERT_BSONOBJ_EQ(pbrt2, arm->getHighWaterMark());
    arm->undoNextReady();
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(doc2, *unittest::assertGet(arm->nextReady()).getResult());

    // Pop third result.
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(pbrt2, arm->getHighWaterMark());
    ASSERT_BSONOBJ_EQ(doc3, *unittest::assertGet(arm->nextReady()).getResult());

    // Push back third result and fetch it again.
    ASSERT_BSONOBJ_EQ(pbrt3, arm->getHighWaterMark());
    arm->undoNextReady();
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(doc3, *unittest::assertGet(arm->nextReady()).getResult());

    // Pop fourth result.
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(pbrt3, arm->getHighWaterMark());
    ASSERT_BSONOBJ_EQ(doc4, *unittest::assertGet(arm->nextReady()).getResult());

    // Push back fourth result and fetch it again.
    ASSERT_BSONOBJ_EQ(pbrt4, arm->getHighWaterMark());
    arm->undoNextReady();
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(doc4, *unittest::assertGet(arm->nextReady()).getResult());

    // ARM will block here as we are out of results for shard1.
    ASSERT_FALSE(arm->ready());

    readyEvent = unittest::assertGet(arm->nextEvent());

    batch2 = {doc6};
    responses.clear();
    responses.emplace_back(kTestNss, CursorId(2), batch2, boost::none, pbrt6);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Push back fourth result again and fetch it one more time.
    ASSERT_BSONOBJ_EQ(pbrt4, arm->getHighWaterMark());
    arm->undoNextReady();
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(doc4, *unittest::assertGet(arm->nextReady()).getResult());

    // Pop fifth result.
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(pbrt4, arm->getHighWaterMark());
    ASSERT_BSONOBJ_EQ(doc5, *unittest::assertGet(arm->nextReady()).getResult());

    // ARM will block here as we are out of results for shard0.
    ASSERT_FALSE(arm->ready());

    readyEvent = unittest::assertGet(arm->nextEvent());

    batch1 = {doc7};
    responses.clear();
    responses.emplace_back(kTestNss, CursorId(1), batch1, boost::none, pbrt7);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Push back fifth result again and fetch it one more time.
    ASSERT_BSONOBJ_EQ(pbrt5, arm->getHighWaterMark());
    arm->undoNextReady();
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(doc5, *unittest::assertGet(arm->nextReady()).getResult());

    // Pop sixth result.
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(pbrt5, arm->getHighWaterMark());
    ASSERT_BSONOBJ_EQ(doc6, *unittest::assertGet(arm->nextReady()).getResult());

    ASSERT_FALSE(arm->ready());
}

// Test multiple nextReady/undoNextReady/nextReady/undoNextReady calls for the same result values.
TEST_F(AsyncResultsMergerTest, UndoNextReadyMultipleUndos) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));
    arm->enableUndoNextReadyMode();

    // Schedule request.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {BSON("_id" << 1), BSON("_id" << 2)};
    responses.emplace_back(kTestNss, CursorId(1), batch);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Fetch first value.
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(BSON("_id" << 1), *unittest::assertGet(arm->nextReady()).getResult());

    // Refetch first value.
    arm->undoNextReady();
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(BSON("_id" << 1), *unittest::assertGet(arm->nextReady()).getResult());

    // Refetch first value again.
    arm->undoNextReady();
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(BSON("_id" << 1), *unittest::assertGet(arm->nextReady()).getResult());

    // Fetch second value.
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(BSON("_id" << 2), *unittest::assertGet(arm->nextReady()).getResult());

    // Refetch second value.
    arm->undoNextReady();
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(BSON("_id" << 2), *unittest::assertGet(arm->nextReady()).getResult());

    // Refetch second value again.
    arm->undoNextReady();
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(BSON("_id" << 2), *unittest::assertGet(arm->nextReady()).getResult());

    ASSERT_FALSE(arm->ready());
}

// Test multiple undoNextReady calls for the same result.
DEATH_TEST_REGEX_F(AsyncResultsMergerTestDeathTest,
                   UndoNextReadyMultipleUndosForSameResult,
                   "Tripwire assertion.*11937600") {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));
    arm->enableUndoNextReadyMode();

    // Schedule request.
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {BSON("_id" << 1), BSON("_id" << 2)};
    responses.emplace_back(kTestNss, CursorId(1), batch);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Fetch first value.
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(BSON("_id" << 1), *unittest::assertGet(arm->nextReady()).getResult());

    // Undo the same value twice.
    arm->undoNextReady();
    ASSERT_THROWS_CODE(arm->undoNextReady(), AssertionException, 11937600);
}

// Test calling 'undoNextReady()' after an EOF was returned.
DEATH_TEST_REGEX_F(AsyncResultsMergerTestDeathTest,
                   UndoNextReadyWithEOF,
                   "Tripwire assertion.*11937600") {
    BSONObj findCmd = fromjson("{find: 'testcoll', tailable: true}");
    std::vector<BSONObj> batch = {BSON("_id" << 1), BSON("_id" << 2)};
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, batch)));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);
    arm->enableUndoNextReadyMode();

    // Fetch first value.
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(BSON("_id" << 1), *unittest::assertGet(arm->nextReady()).getResult());

    // Fetch second value.
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(BSON("_id" << 2), *unittest::assertGet(arm->nextReady()).getResult());

    // ARM is ready, but returns EOF.
    ASSERT_TRUE(arm->ready());
    ASSERT_FALSE(unittest::assertGet(arm->nextReady()).getResult().has_value());

    ASSERT_FALSE(arm->ready());

    // Try to undo the EOF. This will fail because EOFs cannot be undone.
    ASSERT_THROWS_CODE(arm->undoNextReady(), AssertionException, 11937600);
}

TEST(SimpleAsyncResultsMergerTest, CheckHighWaterMarkTokensAreMonotonicallyIncreasing) {
    // Compare high water mark tokens against each other.
    ASSERT_FALSE(isMonotonicallyIncreasing(Timestamp(42, 1), Timestamp(42, 0)));
    ASSERT_FALSE(isMonotonicallyIncreasing(Timestamp(42, 1), Timestamp(41, 0)));
    ASSERT_FALSE(isMonotonicallyIncreasing(Timestamp(42, 1), Timestamp(41, 9)));
    ASSERT_FALSE(isMonotonicallyIncreasing(Timestamp(99, 0), Timestamp(10, 10)));
    ASSERT_FALSE(isMonotonicallyIncreasing(Timestamp(123, 5), Timestamp(99, 2)));

    ASSERT_TRUE(isMonotonicallyIncreasing(Timestamp(0, 0), Timestamp(0, 0)));
    ASSERT_TRUE(isMonotonicallyIncreasing(Timestamp(0, 0), Timestamp(0, 1)));
    ASSERT_TRUE(isMonotonicallyIncreasing(Timestamp(0, 123), Timestamp(99, 0)));
    ASSERT_TRUE(isMonotonicallyIncreasing(Timestamp(0, 0), Timestamp(123, 0)));
    ASSERT_TRUE(isMonotonicallyIncreasing(Timestamp(0, 0), Timestamp(123, 123)));
    ASSERT_TRUE(isMonotonicallyIncreasing(Timestamp(41, 9), Timestamp(41, 9)));
    ASSERT_TRUE(isMonotonicallyIncreasing(Timestamp(42, 1), Timestamp(43, 0)));
    ASSERT_TRUE(isMonotonicallyIncreasing(Timestamp(42, 1), Timestamp(42, 1)));
    ASSERT_TRUE(isMonotonicallyIncreasing(Timestamp(31, 1), Timestamp(41, 9)));
    ASSERT_TRUE(isMonotonicallyIncreasing(Timestamp(42, 100), Timestamp(99, 0)));
}

TEST(SimpleAsyncResultsMergerTest, CheckResumeTokensAreMonotonicallyIncreasing) {
    // Compare resume tokens against high water mark tokens.
    UUID uuid = UUID::gen();

    auto pbrt1 = makeResumeToken(Timestamp(42, 1), uuid, BSON("_id" << 1));
    BSONObj doc1 = BSON("_id" << pbrt1 << "$sortKey" << BSON_ARRAY(pbrt1) << "value" << 1);

    ASSERT_FALSE(isMonotonicallyIncreasing(makeHighWaterMarkToken(Timestamp(43, 0)), doc1));
    ASSERT_FALSE(isMonotonicallyIncreasing(makeHighWaterMarkToken(Timestamp(43, 1)), doc1));
    ASSERT_TRUE(isMonotonicallyIncreasing(makeHighWaterMarkToken(Timestamp(42, 0)), doc1));
    ASSERT_TRUE(isMonotonicallyIncreasing(makeHighWaterMarkToken(Timestamp(42, 1)), doc1));
    ASSERT_TRUE(isMonotonicallyIncreasing(doc1, doc1));

    auto pbrt2 = makeResumeToken(Timestamp(42, 2), uuid, BSON("_id" << 1));
    BSONObj doc2 = BSON("_id" << pbrt2 << "$sortKey" << BSON_ARRAY(pbrt2) << "value" << 1);

    ASSERT_FALSE(isMonotonicallyIncreasing(doc2, doc1));
    ASSERT_TRUE(isMonotonicallyIncreasing(doc2, doc2));
    ASSERT_TRUE(isMonotonicallyIncreasing(doc1, doc2));
}

DEATH_TEST_REGEX(NextHighWaterMarkDeterminingStrategyTestDeathTest,
                 InvalidHighWatermarkStrategy,
                 "Tripwire assertion.*10359107") {
    // Use the "invalid" high water mark determining strategy. This strategy will always trigger a
    // tassert when invoked.
    auto nextHighWaterMarkDeterminingStrategy = NextHighWaterMarkDeterminingStrategyFactory::
        createInvalidHighWaterMarkDeterminingStrategy();

    ASSERT_EQ("invalid"sv, nextHighWaterMarkDeterminingStrategy->getName());

    // Throws whenever this strategy is used.
    ASSERT_THROWS_CODE((*nextHighWaterMarkDeterminingStrategy)(BSONObj(), BSONObj()),
                       AssertionException,
                       10359107);
}

DEATH_TEST_REGEX(NextHighWaterMarkDeterminingStrategyTestDeathTest,
                 ChangeStreamV1InvalidInputDocument,
                 "Tripwire assertion.*10359101") {
    auto nextHighWaterMarkDeterminingStrategy =
        buildNextHighWaterMarkDeterminingStrategy(/*recognizeControlEvents=*/false);

    ASSERT_EQ("changeStreamV1"sv, nextHighWaterMarkDeterminingStrategy->getName());

    // '$sortKey' field is always expected. Will fail when passing in a BSONObj without a '$sortKey'
    // field.
    ASSERT_THROWS_CODE((*nextHighWaterMarkDeterminingStrategy)(BSONObj(), BSONObj()),
                       AssertionException,
                       10359101);
}

TEST(NextHighWaterMarkDeterminingStrategyTest,
     HighWatermarkStrategiesSequenceWithIncreasingTokens) {
    // Build a postBatchResumeToken from the components.
    auto buildPBRT = [&](bool useHighWaterMarkTokens, Timestamp ts, int i) -> BSONObj {
        if (useHighWaterMarkTokens) {
            return AsyncResultsMergerTest::makePostBatchResumeToken(ts);
        }
        return makeResumeToken(ts, UUID::gen(), BSON("_id" << i));
    };

    // Test with and without control events.
    for (bool recognizeControlEvents : {true, false}) {
        // Test with high water mark tokens and document-based resume tokens.
        for (bool useHighWaterMarkTokens : {true, false}) {
            auto nextHighWaterMarkDeterminingStrategy =
                buildNextHighWaterMarkDeterminingStrategy(recognizeControlEvents);

            ASSERT_EQ(recognizeControlEvents ? "recognizeControlEvents"sv : "changeStreamV1"sv,
                      nextHighWaterMarkDeterminingStrategy->getName());

            // Send in initial document with resume token. This should return the same high water
            // mark as in the document.
            BSONObj pbrt = buildPBRT(useHighWaterMarkTokens, Timestamp(42, 1), 1);
            BSONObj doc = BSON("_id" << pbrt << "$sortKey" << BSON_ARRAY(pbrt) << "value" << 1);
            auto next = (*nextHighWaterMarkDeterminingStrategy)(doc, pbrt);
            ASSERT_BSONOBJ_EQ(pbrt, next.firstElement().Obj());

            // Send a document with a higher resume token. This should return an updated high water
            // mark with the same value as in the document just sent.
            pbrt = buildPBRT(useHighWaterMarkTokens, Timestamp(42, 2), 2);
            doc = BSON("_id" << pbrt << "$sortKey" << BSON_ARRAY(pbrt) << "value" << 2);

            // Use same input document again. This should return the same high water mark as before.
            next = (*nextHighWaterMarkDeterminingStrategy)(doc, next);
            ASSERT_BSONOBJ_EQ(pbrt, next.firstElement().Obj());

            // Send a document with an even higher resume token. This should return an updated high
            // water
            // mark with the same value as in the document just sent.
            pbrt = buildPBRT(useHighWaterMarkTokens, Timestamp(43, 0), 3);
            doc = BSON("_id" << pbrt << "$sortKey" << BSON_ARRAY(pbrt) << "value" << 3);

            next = (*nextHighWaterMarkDeterminingStrategy)(doc, next);
            ASSERT_BSONOBJ_EQ(pbrt, next.firstElement().Obj());
        }
    }
}

DEATH_TEST_REGEX(NextHighWaterMarkDeterminingStrategyTestDeathTest,
                 RecognizeControlEventsInvalidInputDocument,
                 "Tripwire assertion.*10359101") {
    auto nextHighWaterMarkDeterminingStrategy =
        buildNextHighWaterMarkDeterminingStrategy(/*recognizeControlEvents=*/true);

    ASSERT_EQ("recognizeControlEvents"sv, nextHighWaterMarkDeterminingStrategy->getName());

    // '$sortKey' field is always expected in the input document. Will fail when passing in a
    // BSONObj without a '$sortKey' field.
    BSONObj pbrt = makeResumeToken(Timestamp(23, 1), UUID::gen(), BSON("_id" << 1));
    ASSERT_THROWS_CODE(
        (*nextHighWaterMarkDeterminingStrategy)(BSONObj(), pbrt), AssertionException, 10359101);
}

DEATH_TEST_REGEX(NextHighWaterMarkDeterminingStrategyTestDeathTest,
                 RecognizeControlEventsThrowsUponEmptyCurrentHighWaterMark,
                 "Tripwire assertion.*10359109") {
    auto nextHighWaterMarkDeterminingStrategy =
        buildNextHighWaterMarkDeterminingStrategy(/*recognizeControlEvents=*/true);

    BSONObj pbrt = makeResumeToken(Timestamp(23, 1), UUID::gen(), BSON("_id" << 1));
    BSONObj doc = BSON("_id" << pbrt << "$sortKey" << BSON_ARRAY(pbrt)
                             << Document::metaFieldChangeStreamControlEvent << 1 << "value"
                             << "control1");
    ASSERT_THROWS_CODE(
        (*nextHighWaterMarkDeterminingStrategy)(doc, BSONObj()), AssertionException, 10359109);
}

TEST(NextHighWaterMarkDeterminingStrategyTest,
     RecognizeControlEventsControlEventWithHigherTimestampThanPrevious) {
    auto nextHighWaterMarkDeterminingStrategy =
        buildNextHighWaterMarkDeterminingStrategy(/*recognizeControlEvents=*/true);

    // Set initial high water mark from document and expect that the same value is returned.
    BSONObj pbrt = makeResumeToken(Timestamp(23, 1), UUID::gen(), BSON("_id" << 1));
    BSONObj doc = BSON("_id" << pbrt << "$sortKey" << BSON_ARRAY(pbrt) << "value" << 1);
    BSONObj next = (*nextHighWaterMarkDeterminingStrategy)(doc, pbrt);
    ASSERT_BSONOBJ_EQ(pbrt, next.firstElement().Obj());

    // Build control event with higher timestamp than initial document. This should return an
    // updated high water mark token.
    pbrt = makeResumeToken(Timestamp(42, 1), UUID::gen(), BSON("_id" << 1));
    doc = BSON("_id" << pbrt << "$sortKey" << BSON_ARRAY(pbrt)
                     << Document::metaFieldChangeStreamControlEvent << 1 << "value"
                     << "control1");
    next = (*nextHighWaterMarkDeterminingStrategy)(doc, next);
    ASSERT_BSONOBJ_EQ(AsyncResultsMergerTest::makePostBatchResumeToken(Timestamp(42, 1)),
                      next.firstElement().Obj());
}

TEST(NextHighWaterMarkDeterminingStrategyTest,
     RecognizeControlEventsControlEventWithSameTimestampAsPrevious) {
    auto nextHighWaterMarkDeterminingStrategy =
        buildNextHighWaterMarkDeterminingStrategy(/*recognizeControlEvents=*/true);

    // Set initial high water mark from document and expect that the same value is returned.
    BSONObj pbrt = makeResumeToken(Timestamp(23, 1), UUID::gen(), BSON("_id" << 1));
    BSONObj doc = BSON("_id" << pbrt << "$sortKey" << BSON_ARRAY(pbrt) << "value" << 1);
    BSONObj next = (*nextHighWaterMarkDeterminingStrategy)(doc, pbrt);
    ASSERT_BSONOBJ_EQ(pbrt, next.firstElement().Obj());

    // Build control event with same timestamp as initial document. This should return the same high
    // water mark.
    doc = BSON("_id" << pbrt << "$sortKey" << BSON_ARRAY(pbrt)
                     << Document::metaFieldChangeStreamControlEvent << 1 << "value"
                     << "control1");
    next = (*nextHighWaterMarkDeterminingStrategy)(doc, next);
    ASSERT_BSONOBJ_EQ(pbrt, next.firstElement().Obj());
}

TEST_F(AsyncResultsMergerTest, DontRetryRequestIfErrorLabelsDontIncludeARetryableError) {
    const auto backOffDelayMs = 1000;
    FailPointEnableBlock fp{"setBackoffDelayForTesting", BSON("backoffDelayMs" << backOffDelayMs)};

    const BSONObj response = makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable, "dummy msg", {ErrorLabel::kSystemOverloadedError});

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 2, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // Exhaust the first shard
    {
        std::vector<CursorResponse> responses;
        std::vector<BSONObj> batch1 = {fromjson("{_id: 1}"), fromjson("{_id: 2}")};
        responses.emplace_back(kTestNss, CursorId(0), batch1);
        scheduleNetworkResponses(std::move(responses));
    }

    // Force a failure on the response including a retryable label
    scheduleNetworkResponseObjs({response});

    // Verify the request doesn't get retried
    ASSERT_FALSE(networkHasReadyRequests());

    // Verify the request is not retried with a backoff delay either
    advanceTime(Milliseconds(backOffDelayMs));
    ASSERT_FALSE(networkHasReadyRequests());

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_TRUE(arm->ready());

    auto statusWithNext = arm->nextReady();
    ASSERT(!statusWithNext.isOK());
    ASSERT_EQ(statusWithNext.getStatus().code(), ErrorCodes::HostUnreachable);
    ASSERT_STRING_CONTAINS(statusWithNext.getStatus().reason(), "dummy msg");

    // Required to kill the 'arm' on error before destruction.
    auto killFuture = arm->kill(operationContext());
    killFuture.wait();
}

TEST_F(AsyncResultsMergerTest,
       RetryRequestIfErrorLabelsIncludesRetryableErrorUntilMaxAttemptsAreReached) {

    const int maxAttempts = 3;
    unittest::ServerParameterGuard multitenancyController("defaultClientMaxRetryAttempts",
                                                          maxAttempts);

    const BSONObj response = makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable, "dummy msg", {ErrorLabel::kRetryableError});

    {
        auto shardState = getShardState(kTestShardIds[0]);
        auto& [_, stats] = *shardState;

        ASSERT_EQ(0, stats.numOperationsAttempted.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverload.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.load());
        ASSERT_EQ(0, stats.numRetriesDueToOverloadAttempted.load());
        ASSERT_EQ(0, stats.numOverloadErrorsReceived.load());
        ASSERT_EQ(0, stats.totalBackoffTimeMillis.load());
    }

    {
        auto shardState = getShardState(kTestShardIds[1]);
        auto& [_, stats] = *shardState;

        ASSERT_EQ(0, stats.numOperationsAttempted.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverload.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.load());
        ASSERT_EQ(0, stats.numRetriesDueToOverloadAttempted.load());
        ASSERT_EQ(0, stats.numOverloadErrorsReceived.load());
        ASSERT_EQ(0, stats.totalBackoffTimeMillis.load());
    }

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 2, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // Exhaust the first shard
    {
        std::vector<CursorResponse> responses;
        std::vector<BSONObj> batch1 = {fromjson("{_id: 1}"), fromjson("{_id: 2}")};
        responses.emplace_back(kTestNss, CursorId(0), batch1);
        scheduleNetworkResponses(std::move(responses));
    }

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    for (auto i = 0; i < maxAttempts; ++i) {
        readyEvent = unittest::assertGet(arm->nextEvent());

        // Force a failure on the response including a retryable label
        scheduleNetworkResponseObjs({response});

        ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

        // The 'RetryableError' label implies an exponential backoff delay. The retry must not be
        // dispatched yet: the remote stays 'InBackoff' until the backoff timer fires, and
        // '_scheduleGetMores()' skips remotes with an outstanding request.
        ASSERT_FALSE(networkHasReadyRequests());

        // Fire the backoff timer, then run executor callbacks so the retry callback fires and
        // defers (it never dispatches itself).
        runScheduledTasks(operationContext());
        runScheduledTasks(operationContext());
        runReadyCallbacks();

        // 'nextEvent()' drives '_scheduleGetMores()' to dispatch the retry.
        unittest::assertGet(arm->nextEvent());

        ASSERT_TRUE(networkHasReadyRequests());
    }

    unittest::assertGet(arm->nextEvent());

    // We should stop retrying at 'maxAttempts'.
    scheduleNetworkResponseObjs({response});

    runScheduledTasks(operationContext());
    runReadyCallbacks();

    ASSERT_FALSE(networkHasReadyRequests());
    ASSERT_TRUE(arm->ready());

    auto statusWithNext = arm->nextReady();
    ASSERT(!statusWithNext.isOK());
    ASSERT_EQ(statusWithNext.getStatus().code(), ErrorCodes::HostUnreachable);
    ASSERT_STRING_CONTAINS(statusWithNext.getStatus().reason(), "dummy msg");

    {
        auto shardState = getShardState(kTestShardIds[0]);
        auto& [_, stats] = *shardState;

        ASSERT_EQ(1, stats.numOperationsAttempted.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverload.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.load());
        ASSERT_EQ(0, stats.numRetriesDueToOverloadAttempted.load());
        ASSERT_EQ(0, stats.numOverloadErrorsReceived.load());
        ASSERT_EQ(0, stats.totalBackoffTimeMillis.load());
    }

    {
        auto shardState = getShardState(kTestShardIds[1]);
        auto& [_, stats] = *shardState;

        ASSERT_EQ(1, stats.numOperationsAttempted.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverload.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.load());
        ASSERT_EQ(0, stats.numRetriesDueToOverloadAttempted.load());
        ASSERT_EQ(0, stats.numOverloadErrorsReceived.load());
        ASSERT_EQ(0, stats.totalBackoffTimeMillis.load());
    }

    // Required to kill the 'arm' on error before destruction.
    auto killFuture = arm->kill(operationContext());
    killFuture.wait();
}

// Like 'RetryRequestIfErrorLabelsIncludesRetryableErrorUntilMaxAttemptsAreReached' above, but the
// request has a sort. With a sort, results from the first (successful) shard cannot be returned
// until the second (erroring) shard reaches a terminal state, so the ARM stays not-ready for the
// entire retry sequence. This pins the half of the "not too soon" contract that only a sort can
// exercise: even though shard 0 has buffered results, 'ready()' is false while shard 1's retry is
// pending.
TEST_F(AsyncResultsMergerTest,
       SortedRetryRequestIfErrorLabelsIncludesRetryableErrorUntilMaxAttemptsAreReached) {

    const int maxAttempts = 3;
    unittest::ServerParameterGuard multitenancyController("defaultClientMaxRetryAttempts",
                                                          maxAttempts);

    const BSONObj response = makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable, "dummy msg", {ErrorLabel::kRetryableError});

    const BSONObj findCmd = fromjson("{find: 'testcoll', sort: {_id: 1}}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 2, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // Shard 0 responds with a batch and is exhausted. Because the request is sorted, these
    // buffered results cannot be unspooled until shard 1 also reaches a terminal state, so the
    // ARM remains not-ready (the event is deliberately left unsignaled).
    {
        std::vector<CursorResponse> responses;
        std::vector<BSONObj> batch1 = {fromjson("{$sortKey: [5]}"), fromjson("{$sortKey: [6]}")};
        responses.emplace_back(kTestNss, CursorId(0), batch1);
        scheduleNetworkResponses(std::move(responses));
    }

    // Deliver the first retryable error to shard 1's outstanding getMore. The 'RetryableError'
    // label (without 'SystemOverloadedError') implies a zero-delay backoff: the timer fires, the
    // retry callback defers (returns the remote to 'Idle') and signals 'readyEvent' - but no retry
    // is dispatched yet. With shard 0 now non-outstanding, the defer signals via the
    // no-in-flight-work branch.
    scheduleNetworkResponseObjs({response});
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    for (auto i = 0; i < maxAttempts; ++i) {
        // The backoff has deferred but no retry has been dispatched, and the sort still blocks
        // shard 0's buffered results behind shard 1.
        ASSERT_FALSE(networkHasReadyRequests());
        ASSERT_FALSE(arm->ready());

        // 'nextEvent()' drives '_scheduleGetMores()' to dispatch the retry with a fresh
        // OperationContext. The dispatch is legal here because the prior defer signaled the event.
        readyEvent = unittest::assertGet(arm->nextEvent());
        ASSERT_TRUE(networkHasReadyRequests());
        // Shard 1 is outstanding again; the sort keeps the ARM not-ready.
        ASSERT_FALSE(arm->ready());

        // Force a failure on the retried request including a retryable label, then wait for the
        // zero-delay backoff callback to defer and signal 'readyEvent'.
        scheduleNetworkResponseObjs({response});
        ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    }

    // The retry budget is exhausted, so the next error is not retried: '_cleanUpFailedBatch()'
    // makes the error ready to return. The sort no longer blocks because shard 1 has failed.
    ASSERT_FALSE(networkHasReadyRequests());
    ASSERT_TRUE(arm->ready());

    auto statusWithNext = arm->nextReady();
    ASSERT(!statusWithNext.isOK());
    ASSERT_EQ(statusWithNext.getStatus().code(), ErrorCodes::HostUnreachable);
    ASSERT_STRING_CONTAINS(statusWithNext.getStatus().reason(), "dummy msg");

    // Required to kill the 'arm' on error before destruction.
    auto killFuture = arm->kill(operationContext());
    killFuture.wait();
}

TEST_F(AsyncResultsMergerTest,
       RetryRequestIfErrorLabelsIncludesRetryableErrorAndCompleteSuccessfully) {

    const int maxAttempts = 3;
    unittest::ServerParameterGuard multitenancyController("defaultClientMaxRetryAttempts",
                                                          maxAttempts);

    const BSONObj responseToRetry = makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable, "dummy msg", {ErrorLabel::kRetryableError});

    {
        auto shardState = getShardState(kTestShardIds[0]);
        auto& [_, stats] = *shardState;

        ASSERT_EQ(0, stats.numOperationsAttempted.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverload.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.load());
        ASSERT_EQ(0, stats.numRetriesDueToOverloadAttempted.load());
        ASSERT_EQ(0, stats.numOverloadErrorsReceived.load());
        ASSERT_EQ(0, stats.totalBackoffTimeMillis.load());
    }

    {
        auto shardState = getShardState(kTestShardIds[1]);
        auto& [_, stats] = *shardState;

        ASSERT_EQ(0, stats.numOperationsAttempted.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverload.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.load());
        ASSERT_EQ(0, stats.numRetriesDueToOverloadAttempted.load());
        ASSERT_EQ(0, stats.numOverloadErrorsReceived.load());
        ASSERT_EQ(0, stats.totalBackoffTimeMillis.load());
    }

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 2, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // Exhaust the first shard
    {
        std::vector<CursorResponse> responses;
        std::vector<BSONObj> batch1 = {fromjson("{_id: 1}"), fromjson("{_id: 2}")};
        responses.emplace_back(kTestNss, CursorId(0), batch1);
        scheduleNetworkResponses(std::move(responses));
    }

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    for (auto i = 0; i < maxAttempts; ++i) {
        readyEvent = unittest::assertGet(arm->nextEvent());

        // Force a failure on the response including a retryable label
        scheduleNetworkResponseObjs({responseToRetry});

        ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

        // The 'RetryableError' label implies an exponential backoff delay. The retry must not be
        // dispatched yet: the remote stays 'InBackoff' until the backoff timer fires, and
        // '_scheduleGetMores()' skips remotes with an outstanding request.
        ASSERT_FALSE(networkHasReadyRequests());

        // Fire the backoff timer, then run executor callbacks so the retry callback fires and
        // defers (it never dispatches itself).
        runScheduledTasks(operationContext());
        runScheduledTasks(operationContext());
        runReadyCallbacks();

        // 'nextEvent()' drives '_scheduleGetMores()' to dispatch the retry.
        unittest::assertGet(arm->nextEvent());

        ASSERT_TRUE(networkHasReadyRequests());
    }

    unittest::assertGet(arm->nextEvent());

    // Finally return a successful response
    {
        std::vector<CursorResponse> responses;
        std::vector<BSONObj> batch2 = {fromjson("{_id: 3}"), fromjson("{_id: 4}")};
        responses.emplace_back(kTestNss, CursorId(0), batch2);
        scheduleNetworkResponses(std::move(responses));
    }

    // ARM is ready to return the results.
    runScheduledTasks(operationContext());

    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(arm->remotesExhausted());

    // ARM returns results from second shard immediately.
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 2}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 3}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 4}"), *unittest::assertGet(arm->nextReady()).getResult());

    {
        auto shardState = getShardState(kTestShardIds[0]);
        auto& [_, stats] = *shardState;

        ASSERT_EQ(1, stats.numOperationsAttempted.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverload.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.load());
        ASSERT_EQ(0, stats.numRetriesDueToOverloadAttempted.load());
        ASSERT_EQ(0, stats.numOverloadErrorsReceived.load());
        ASSERT_EQ(0, stats.totalBackoffTimeMillis.load());
    }

    {
        auto shardState = getShardState(kTestShardIds[1]);
        auto& [_, stats] = *shardState;

        ASSERT_EQ(1, stats.numOperationsAttempted.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverload.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.load());
        ASSERT_EQ(0, stats.numRetriesDueToOverloadAttempted.load());
        ASSERT_EQ(0, stats.numOverloadErrorsReceived.load());
        ASSERT_EQ(0, stats.totalBackoffTimeMillis.load());
    }
}

TEST_F(AsyncResultsMergerTest,
       RetryRequestAndBackoffUsingBaseBackoffMSHintWhenErrorLabelsIncludeSystemOverloadedError) {
    constexpr Milliseconds baseBackoffMS{500};

    const BSONObj response = makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable,
        "dummy msg",
        {ErrorLabel::kRetryableError, ErrorLabel::kSystemOverloadedError},
        baseBackoffMS);

    FailPointEnableBlock fp{"returnMaxBackoffDelay"};

    const int maxAttempts = 3;
    unittest::ServerParameterGuard multitenancyController("defaultClientMaxRetryAttempts",
                                                          maxAttempts);

    {
        auto shardState = getShardState(kTestShardIds[0]);
        auto& [_, stats] = *shardState;

        ASSERT_EQ(0, stats.numOperationsAttempted.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverload.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.load());
        ASSERT_EQ(0, stats.numRetriesDueToOverloadAttempted.load());
        ASSERT_EQ(0, stats.numOverloadErrorsReceived.load());
        ASSERT_EQ(0, stats.totalBackoffTimeMillis.load());
    }

    {
        auto shardState = getShardState(kTestShardIds[1]);
        auto& [_, stats] = *shardState;

        ASSERT_EQ(0, stats.numOperationsAttempted.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverload.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.load());
        ASSERT_EQ(0, stats.numRetriesDueToOverloadAttempted.load());
        ASSERT_EQ(0, stats.numOverloadErrorsReceived.load());
        ASSERT_EQ(0, stats.totalBackoffTimeMillis.load());
    }

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 2, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // Exhaust the first shard
    {
        std::vector<CursorResponse> responses;
        std::vector<BSONObj> batch1 = {fromjson("{_id: 1}"), fromjson("{_id: 2}")};
        responses.emplace_back(kTestNss, CursorId(0), batch1);
        scheduleNetworkResponses(std::move(responses));
    }

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Force failures on the response including a retryable label
    for (auto i = 1; i <= maxAttempts; ++i) {
        unittest::assertGet(arm->nextEvent());

        scheduleNetworkResponseObjs({response});

        runScheduledTasks(operationContext());

        // Verify the request doesn't get immediately retried because 'SystemOverloadedError' label
        // implies entering in an exponential backoff delay.
        ASSERT_FALSE(networkHasReadyRequests());

        const auto expectedBackoff = Milliseconds{baseBackoffMS.count() << i};

        advanceTime(expectedBackoff - Milliseconds{1});
        ASSERT_FALSE(networkHasReadyRequests());

        advanceTime(expectedBackoff);

        runScheduledTasks(operationContext());
        runReadyCallbacks();
        // The retry callback fires and defers. 'nextEvent()' dispatches the retry.
        unittest::assertGet(arm->nextEvent());
        ASSERT_TRUE(networkHasReadyRequests());
    }

    unittest::assertGet(arm->nextEvent());

    scheduleNetworkResponseObjs({response});

    advanceTime(Milliseconds{baseBackoffMS.count() << maxAttempts});

    runScheduledTasks(operationContext());
    runReadyCallbacks();

    ASSERT_FALSE(networkHasReadyRequests());
    ASSERT_TRUE(arm->ready());

    auto statusWithNext = arm->nextReady();
    ASSERT(!statusWithNext.isOK());
    ASSERT_EQ(statusWithNext.getStatus().code(), ErrorCodes::HostUnreachable);
    ASSERT_STRING_CONTAINS(statusWithNext.getStatus().reason(), "dummy msg");

    // Required to kill the 'arm' on error before destruction.
    auto killFuture = arm->kill(operationContext());
    killFuture.wait();

    {
        auto shardState = getShardState(kTestShardIds[0]);
        auto& [_, stats] = *shardState;

        ASSERT_EQ(1, stats.numOperationsAttempted.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverload.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.load());
        ASSERT_EQ(0, stats.numRetriesDueToOverloadAttempted.load());
        ASSERT_EQ(0, stats.numOverloadErrorsReceived.load());
        ASSERT_EQ(0, stats.totalBackoffTimeMillis.load());
    }

    {
        auto shardState = getShardState(kTestShardIds[1]);
        auto& [_, stats] = *shardState;

        ASSERT_EQ(1, stats.numOperationsAttempted.load());
        ASSERT_EQ(1, stats.numOperationsRetriedAtLeastOnceDueToOverload.load());
        ASSERT_EQ(0, stats.numOperationsRetriedAtLeastOnceDueToOverloadAndSucceeded.load());
        ASSERT_EQ(3, stats.numRetriesDueToOverloadAttempted.load());
        ASSERT_EQ(maxAttempts + 1, stats.numOverloadErrorsReceived.load());
        constexpr auto kExpectedTotalBackoffMillis = 1000 + 2000 + 4000;
        ASSERT_EQ(kExpectedTotalBackoffMillis, stats.totalBackoffTimeMillis.load());
    }
}

// Specifies the "not too soon" half of the retry-timing contract (SERVER-133148): the retry is
// not dispatched before the backoff deadline elapses. While the backoff timer is outstanding,
// the remote stays 'InBackoff', so '_scheduleGetMores()' skips the remote; and the current
// event is deliberately held unsignaled until the timer callback defers, so a caller cannot
// re-enter 'nextEvent()' to drive an early dispatch. Advancing the clock to just before the
// deadline must not produce a ready request; only after the deadline does the timer fire, the
// callback defer, and the next 'nextEvent()' dispatch the retry.
//
// This also pins the interaction between a pending backoff and an attach/detach round trip: the
// backoff sleep lives on the executor, not the SubBaton, so detaching and reattaching while it is
// armed must neither complete it early nor signal the current event. Only the original deadline
// may do either.
TEST_F(AsyncResultsMergerTest, RetryNotDispatchedBeforeBackoffDeadlineEvenIfCallerPolls) {
    const auto backOffDelayMs = 1000;
    FailPointEnableBlock fp{"setBackoffDelayForTesting", BSON("backoffDelayMs" << backOffDelayMs)};

    const BSONObj retryableErrorResponse = makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable,
        "dummy msg",
        {ErrorLabel::kRetryableError, ErrorLabel::kSystemOverloadedError});

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    unittest::assertGet(arm->nextEvent());

    // Deliver the retryable error; the backoff timer is scheduled with the remote held in
    // 'InBackoff' true. No request is dispatched yet. 'runScheduledTasks()' drives the opCtx baton,
    // which is what delivers the response callback (scheduled via 'scheduleRemoteCommand(...,
    // *_subBaton)') and so deterministically arms the executor backoff timer before we touch the
    // clock below.
    scheduleNetworkResponseObjs({retryableErrorResponse});
    runScheduledTasks(operationContext());
    ASSERT_FALSE(networkHasReadyRequests());
    assertRemoteState<AsyncResultsMerger::InBackoff>(*arm, 0);

    // Detach and reattach while the backoff is still armed, well before its deadline. Detaching
    // tears down the SubBaton, so this is exactly the round trip that could complete an armed
    // backoff early. The backoff sleep lives on the executor rather than the baton, so the round
    // trip changes nothing: after draining callbacks the remote is still 'InBackoff' and no retry
    // has been dispatched.
    arm->detachFromOperationContext();
    arm->reattachToOperationContext(operationContext());
    runReadyCallbacks();
    assertRemoteState<AsyncResultsMerger::InBackoff>(*arm, 0);
    ASSERT_FALSE(networkHasReadyRequests());
    ASSERT_FALSE(arm->ready());

    // The caller waits for progress. Advancing the clock to just before the backoff deadline must
    // not dispatch: the timer has not fired, the remote is still 'InBackoff', and the current
    // event remains unsignaled (so 'nextEvent()' cannot legally be re-entered to force a retry).
    advanceTime(Milliseconds(backOffDelayMs - 1));
    runReadyCallbacks();
    ASSERT_FALSE(networkHasReadyRequests());
    ASSERT_FALSE(arm->ready());
    assertRemoteState<AsyncResultsMerger::InBackoff>(*arm, 0);

    // The deadline elapses: the timer fires, the retry callback defers (returns the remote to
    // 'Idle' and signals the event). Only the executor is pumped here - the opCtx baton is never
    // run again - because the backoff no longer depends on anyone driving the baton, which is what
    // lets it survive a detach at full length. The next 'nextEvent()' then dispatches the retry via
    // '_scheduleGetMores()'.
    advanceTime(Milliseconds(2));
    runReadyCallbacks();
    assertRemoteState<AsyncResultsMerger::Idle>(*arm, 0);
    unittest::assertGet(arm->nextEvent());
    ASSERT_TRUE(networkHasReadyRequests());

    // Complete the retry successfully so the fixture shuts down cleanly.
    std::vector<CursorResponse> responses;
    responses.emplace_back(kTestNss, CursorId(0), std::vector<BSONObj>{fromjson("{_id: 1}")});
    scheduleNetworkResponses(std::move(responses));
    runScheduledTasks(operationContext());

    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(arm->remotesExhausted());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
}

// Companion to 'RetryNotDispatchedBeforeBackoffDeadlineEvenIfCallerPolls', but the retryable error
// is received while the ARM is DETACHED. Backoff timers always run on the executor
// ('scheduleWorkAt'), whose timer is driven by the mock *network* clock (advanced by
// 'advanceTime()'); this tests the "not too soon" half of the retry dispatch contract when the ARM
// is detached: the retry getMore must NOT be dispatched until the network clock advances past the
// backoff deadline.
TEST_F(AsyncResultsMergerTest, RetryNotDispatchedBeforeBackoffDeadlineWhileDetached) {
    const auto backOffDelayMs = 1000;
    FailPointEnableBlock backoffFp{"setBackoffDelayForTesting",
                                   BSON("backoffDelayMs" << backOffDelayMs)};

    // This failpoint lets the test deterministically observe that the 'scheduleWorkAt' timer has
    // been armed - with a deadline fixed relative to the current network-clock reading - before it
    // advances the clock.
    FailPointEnableBlock retryScheduledFp{"armRetryBackoffScheduledForTesting"};

    const BSONObj retryableErrorResponse = makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable,
        "dummy msg",
        {ErrorLabel::kRetryableError, ErrorLabel::kSystemOverloadedError});

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // Detach before delivering the error: the backoff timer runs on the executor ('scheduleWorkAt',
    // network clock) either way, so detach must be orthogonal to the pending retry. Then reattach.
    arm->detachFromOperationContext();
    scheduleNetworkResponseObjs({retryableErrorResponse});
    arm->reattachToOperationContext(operationContext());

    // The 'scheduleWorkAt' timer is now armed with a deadline fixed at networkClock(0) +
    // backOffDelayMs. Wait for that arming deterministically, then assert no retry is dispatched:
    // the network clock has not advanced past the deadline.
    retryScheduledFp.wait();
    ASSERT_FALSE(networkHasReadyRequests());

    // Advancing the network clock to just before the deadline must not dispatch the retry.
    advanceTime(Milliseconds(backOffDelayMs - 1));
    runReadyCallbacks();
    ASSERT_FALSE(networkHasReadyRequests());
    ASSERT_FALSE(arm->ready());

    // Past the deadline: the 'scheduleWorkAt' timer fires, the retry callback defers (returns the
    // remote to 'Idle' and signals 'readyEvent'). We wait for that signal before re-entering
    // 'nextEvent()', which requires the prior event to have been signaled, then 'nextEvent()'
    // dispatches the retry via '_scheduleGetMores()'.
    advanceTime(Milliseconds(2));
    runReadyCallbacks();
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    unittest::assertGet(arm->nextEvent());
    ASSERT_TRUE(networkHasReadyRequests());

    // Complete the retry successfully so the fixture shuts down cleanly.
    std::vector<CursorResponse> responses;
    responses.emplace_back(kTestNss, CursorId(0), std::vector<BSONObj>{fromjson("{_id: 1}")});
    scheduleNetworkResponses(std::move(responses));
    runScheduledTasks(operationContext());

    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(arm->remotesExhausted());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
}

// When the ARM is killed while a retry backoff timer is still pending, firing the timer must
// observe the kill and complete cleanup via '_cleanUpKilledBatch()' without dispatching a retry
// or asserting.
TEST_F(AsyncResultsMergerTest, KillWhileRetryBackoffPendingCleansUp) {
    const auto backOffDelayMs = 1000;
    FailPointEnableBlock fp{"setBackoffDelayForTesting", BSON("backoffDelayMs" << backOffDelayMs)};

    const BSONObj retryableErrorResponse = makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable,
        "dummy msg",
        {ErrorLabel::kRetryableError, ErrorLabel::kSystemOverloadedError});

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    unittest::assertGet(arm->nextEvent());

    // Deliver the retryable error; the backoff timer is now pending.
    scheduleNetworkResponseObjs({retryableErrorResponse});
    runScheduledTasks(operationContext());
    ASSERT_FALSE(networkHasReadyRequests());

    // Kill while the timer is outstanding. A killCursors for cursor 1 goes on the network.
    auto killFuture = arm->kill(operationContext());
    assertKillCursorsCmdHasCursorId(getNthPendingRequest(0u).cmdObj, 1);

    // Fire the backoff timer into the kill; the callback must take the '_lifecycleState !=
    // kAlive' branch and complete the kill.
    advanceTime(Milliseconds(backOffDelayMs + 1));
    runScheduledTasks(operationContext());
    while (!killFuture.isReady()) {
        runReadyCallbacks();
    }
    killFuture.wait();

    // No retry was ever dispatched for the killed remote. The only ready request remaining on the
    // network is the fire-and-forget killCursors for cursor 1, which stays outstanding until
    // teardown rather than being consumed here (so 'networkHasReadyRequests()' would be true, but
    // it is NOT a retry dispatch - the count and command below pin that). Had the timer callback
    // wrongly re-dispatched a retry, a getMore would appear alongside the killCursors and these
    // checks would fail.
    ASSERT_EQ(1u, getNumPendingRequests());
    assertKillCursorsCmdHasCursorId(getNthPendingRequest(0u).cmdObj, 1);
    ASSERT_EQ(ErrorCodes::IllegalOperation, arm->nextReady().getStatus());
}

// After the backoff timer fires, the retry callback defers: the remote is left with
// an 'Idle' state, a live cursor id, and no buffered results - owed a retry but
// with nothing in flight. Killing the ARM in this window must still complete cleanly (the
// kill-drain accounting in '_cleanUpKilledBatch()' must not depend on the owed retry).
TEST_F(AsyncResultsMergerTest, KillAfterRetryDefersBeforeNextEventCleansUp) {
    const auto backOffDelayMs = 1000;
    FailPointEnableBlock fp{"setBackoffDelayForTesting", BSON("backoffDelayMs" << backOffDelayMs)};

    const BSONObj retryableErrorResponse = makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable,
        "dummy msg",
        {ErrorLabel::kRetryableError, ErrorLabel::kSystemOverloadedError});

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    unittest::assertGet(arm->nextEvent());

    scheduleNetworkResponseObjs({retryableErrorResponse});
    runScheduledTasks(operationContext());
    ASSERT_FALSE(networkHasReadyRequests());

    // Fire the backoff timer; the callback defers (returns the remote to 'Idle', signals the
    // event). No retry is dispatched because no caller has driven 'nextEvent()' yet.
    advanceTime(Milliseconds(backOffDelayMs + 1));
    runScheduledTasks(operationContext());
    runReadyCallbacks();
    ASSERT_FALSE(networkHasReadyRequests());

    // Kill in the defer-before-dispatch window.
    auto killFuture = arm->kill(operationContext());
    assertKillCursorsCmdHasCursorId(getNthPendingRequest(0u).cmdObj, 1);
    while (!killFuture.isReady()) {
        runReadyCallbacks();
    }
    killFuture.wait();

    ASSERT_EQ(ErrorCodes::IllegalOperation, arm->nextReady().getStatus());
}

// Tests that a retryable error delivered while detached still backs off on the executor and that
// the retry is dispatched after reattach. The SERVER-123537 regression (a continuation running
// inline under '_mutex' on a dead sub-baton) is covered by
// 'KillWithResponseQueuedOnSubBatonFailsOverToExecutor' and
// 'DetachWithResponseQueuedOnSubBatonFailsOverToExecutor'.
TEST_F(AsyncResultsMergerTest, RetryWithDeadSubBatonDoesNotDeadlock) {
    const auto backOffDelayMs = 1000;
    FailPointEnableBlock fp{"setBackoffDelayForTesting", BSON("backoffDelayMs" << backOffDelayMs)};

    const BSONObj retryableErrorResponse = makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable,
        "dummy msg",
        {ErrorLabel::kRetryableError, ErrorLabel::kSystemOverloadedError});

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // Detach the ARM from its opCtx so that the SubBaton becomes dead. This simulates the
    // scenario where the original opCtx's baton is detached before the shard response arrives (e.g.
    // the cursor is checked in between getMores).
    arm->detachFromOperationContext();

    // Schedule a retryable error response. '_handleBatchResponse()' will enter the retry path.
    scheduleNetworkResponseObjs({retryableErrorResponse});

    // Reattach before firing the callback so the ARM is in a clean state.
    arm->reattachToOperationContext(operationContext());

    advanceTime(Milliseconds(backOffDelayMs + 1));
    runReadyCallbacks();

    // The callback fires and defers. 'nextEvent()' dispatches the retry via
    // '_scheduleGetMores()'.
    unittest::assertGet(arm->nextEvent());

    // Deliver a success response for the retried getMore request.
    std::vector<CursorResponse> successResponse;
    successResponse.emplace_back(kTestNss, CursorId(0), std::vector<BSONObj>{fromjson("{_id: 1}")});
    scheduleNetworkResponses(std::move(successResponse));

    runScheduledTasks(operationContext());

    ASSERT_TRUE(arm->ready());

    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());

    // Cursor exhausted (cursor id 0).
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
}

// SERVER-123611: The getAsync retry callback called '_cleanUpKilledBatch()' unconditionally on any
// non-alive or non-OK-status condition, but '_cleanUpKilledBatch()' tasserts if lifecycle is not
// exactly 'kKillStarted'.
//
// Scenario: lifecycle is 'kAlive' but '_status' is non-OK.
// Two remotes race: remote 0 gets a retryable error and schedules a baton retry; remote 1 gets a
// non-retryable error, setting '_status' = non-OK while lifecycle remains 'kAlive'.
// When the baton retry for remote 0 fires it sees '!_status.isOK()'. It then must not call
// '_cleanUpKilledBatch()'.
TEST_F(AsyncResultsMergerTest, DoesNotCallCleanUpKilledBatchWhenKillHasNotStarted) {
    unittest::ServerParameterGuard maxAttemptsController("defaultClientMaxRetryAttempts", 3);

    const BSONObj retryableError = makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable, "retryable error", {ErrorLabel::kRetryableError});
    const BSONObj nonRetryableError =
        makeResponseObjWithErrorLabels(ErrorCodes::BadValue, "non-retryable error", {});

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 2, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // Remote 0 gets a retryable error: schedules a baton retry with zero delay.
    scheduleNetworkResponseObjs({retryableError});

    // Remote 1 gets a non-retryable error: sets _status non-OK, lifecycle stays kAlive.
    scheduleNetworkResponseObjs({nonRetryableError});

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Firing the baton runs the retry callback for remote 0. It evaluates
    // '_lifecycleState != kAlive || !_status.isOK())' as true (as status is non-OK) and must not
    // call '_cleanUpKilledBatch()', which would otherwise tassert.
    runScheduledTasks(operationContext());

    ASSERT_EQ(ErrorCodes::BadValue, arm->nextReady().getStatus());
}

TEST_F(AsyncResultsMergerTest, CallsCleanUpKilledBatchWhenResponsesAreProcessedAfterKillStarted) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 2, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // Remotes 0 and 1 both get regular responses.
    std::vector<BSONObj> batch1 = {fromjson("{_id: 1}"), fromjson("{_id: 2}")};
    std::vector<BSONObj> batch2 = {fromjson("{_id: 3}")};
    std::vector<CursorResponse> responses;
    responses.emplace_back(kTestNss, CursorId(1), batch1);
    responses.emplace_back(kTestNss, CursorId(2), batch2);
    scheduleNetworkResponses(std::move(responses));

    auto killFuture = arm->kill(operationContext());

    // Check that the ARM kills both batches.
    assertKillCursorsCmdHasCursorId(getNthPendingRequest(0u).cmdObj, 1);
    assertKillCursorsCmdHasCursorId(getNthPendingRequest(1u).cmdObj, 2);

    killFuture.wait();

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    runScheduledTasks(operationContext());

    // Asking for more data is now an illegal operation.
    ASSERT_EQ(ErrorCodes::IllegalOperation, arm->nextReady().getStatus());
}

// Regression test for SERVER-123666: when a retryable error arrives while the ARM is detached
// (cursor stashed in ClusterCursorManager), the old code would schedule a retry on the dead
// SubBaton, which resolves immediately and fires its callback inline while '_mutex' is already
// held on the same thread. The fix detects the detached state ('!_opCtx') and leaves the remote in
// a retryable state instead, deferring the retry to '_scheduleGetMores()' on reattach.
TEST_F(AsyncResultsMergerTest, RetryableErrorWhileDetachedDoesNotDeadlockAndRetriesOnReattach) {
    unittest::ServerParameterGuard multitenancyController("defaultClientMaxRetryAttempts",
                                                          3 /* maxAttempts */);

    const BSONObj retryableErrorResponse = makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable, "dummy msg", {ErrorLabel::kRetryableError});

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_FALSE(arm->ready());

    // Detach the ARM, simulating the cursor being stashed between client getMore calls. The
    // SubBaton is now dead.
    arm->detachFromOperationContext();

    // Deliver a retryable error response while the ARM is detached. The retry continuation runs
    // on the executor and defers (it never dispatches the captured request itself).
    scheduleNetworkResponseObjs({retryableErrorResponse});

    // No results and no error: the ARM is not ready, but the remote is still open.
    ASSERT_FALSE(arm->ready());

    // Reattach to get a fresh SubBaton, then call nextEvent() to trigger _scheduleGetMores, which
    // re-sends the getMore for the remote that has no outstanding request and no buffered results.
    arm->reattachToOperationContext(operationContext());
    readyEvent = unittest::assertGet(arm->nextEvent());

    // The retry getMore is now scheduled on the executor. Respond with success.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {fromjson("{_id: 1}"), fromjson("{_id: 2}")};
    responses.emplace_back(kTestNss, CursorId(0), batch);
    scheduleNetworkResponses(std::move(responses));

    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(arm->remotesExhausted());

    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 2}"), *unittest::assertGet(arm->nextReady()).getResult());
}

// Regression test for AF-18251: if the ARM is detached while a rate-limited retry is pending, the
// retry continuation must not re-dispatch the captured (now-stale) request. Backoff continuations
// run on the executor regardless of attach state, so the pending retry survives detach untouched.
TEST_F(AsyncResultsMergerTest, DetachWhileRetryPendingDoesNotReissueStaleRequest) {
    const auto backOffDelayMs = 1000;
    FailPointEnableBlock fp{"setBackoffDelayForTesting", BSON("backoffDelayMs" << backOffDelayMs)};

    // SystemOverloadedError triggers a delayed backoff retry.
    const BSONObj retryableErrorResponse = makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable,
        "dummy msg",
        {ErrorLabel::kRetryableError, ErrorLabel::kSystemOverloadedError});

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    unittest::assertGet(arm->nextEvent());
    // Deliver the error while attached; the backoff timer is now pending on the executor.
    scheduleNetworkResponseObjs({retryableErrorResponse});
    runScheduledTasks(operationContext());
    ASSERT_FALSE(networkHasReadyRequests());

    // Detach while the retry delay is still outstanding.
    arm->detachFromOperationContext();

    // Advance past the backoff and pump callbacks; the retry fires while the ARM is detached.
    advanceTime(Milliseconds(backOffDelayMs + 1));
    runScheduledTasks(operationContext());
    runReadyCallbacks();

    // The stale request must not have been re-issued.
    const bool reissued = networkHasReadyRequests();

    arm->reattachToOperationContext(operationContext());
    auto killFuture = arm->kill(operationContext());
    while (!killFuture.isReady()) {
        runReadyCallbacks();
    }
    killFuture.wait();

    ASSERT_FALSE(reissued);
}

TEST_F(AsyncResultsMergerTest, RetryAttemptCountIsResetPerGetMore) {
    const int maxAttempts = 2;
    unittest::ServerParameterGuard maxAttemptsGuard("defaultClientMaxRetryAttempts", maxAttempts);

    const BSONObj retryableError = makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable, "dummy msg", {ErrorLabel::kRetryableError});

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    // Delivers a retryable error to the in-flight getMore and lets the scheduled retry reach the
    // network. The responses are processed synchronously, so no event wait is needed here.
    auto failOnceAndScheduleRetry = [&] {
        scheduleNetworkResponseObjs({retryableError});
        runScheduledTasks(operationContext());  // Process the error, schedule backoff timer.
        runScheduledTasks(operationContext());  // Fire the backoff timer.
        runReadyCallbacks();                    // Run the retry callback (defers).
        // 'nextEvent()' drives '_scheduleGetMores()' to dispatch the retry.
        unittest::assertGet(arm->nextEvent());
    };

    // getMore #1: exhaust its retry attempts, then succeed with the cursor still open. nextEvent()
    // schedules the getMore onto the network; we don't wait on the event because the mock network
    // has no background thread and everything below is driven synchronously.
    ASSERT_FALSE(arm->ready());
    unittest::assertGet(arm->nextEvent());
    for (auto i = 0; i < maxAttempts; ++i) {
        failOnceAndScheduleRetry();
        ASSERT_TRUE(networkHasReadyRequests());
    }
    {
        std::vector<CursorResponse> responses;
        responses.emplace_back(kTestNss, CursorId(1), std::vector<BSONObj>{fromjson("{_id: 1}")});
        scheduleNetworkResponses(std::move(responses));
    }
    runScheduledTasks(operationContext());  // Run the response callback on the baton.
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_FALSE(arm->ready());

    // getMore #2 runs on a strategy that was rebuilt after getMore #1 succeeded (see
    // '_handleBatchResponse'), so its per-operation retry-attempt count starts over and a retryable
    // error here still schedules a retry.
    unittest::assertGet(arm->nextEvent());
    failOnceAndScheduleRetry();
    ASSERT_TRUE(networkHasReadyRequests());

    // Complete getMore #2 successfully and exhaust the cursor.
    {
        std::vector<CursorResponse> responses;
        responses.emplace_back(kTestNss, CursorId(0), std::vector<BSONObj>{fromjson("{_id: 2}")});
        scheduleNetworkResponses(std::move(responses));
    }
    runScheduledTasks(operationContext());  // Run the response callback on the baton.
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(arm->remotesExhausted());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 2}"), *unittest::assertGet(arm->nextReady()).getResult());

    // Resetting per-operation state on success also re-scopes the retry metrics: each getMore is
    // counted as its own operation against the shard, rather than the whole cursor counting as one.
    auto shardState = getShardState(kTestShardIds[0]);
    auto& [_, stats] = *shardState;
    ASSERT_EQ(2, stats.numOperationsAttempted.load());
}

// Rebuilding the retry strategy per getMore must NOT give each getMore a fresh adaptive retry
// budget: the per-shard token budget is intentionally shared across all of a cursor's getMores.
TEST_F(AsyncResultsMergerTest, RetryBudgetIsSharedAcrossGetMores) {
    const auto backOffDelayMs = 1000;
    FailPointEnableBlock fp{"setBackoffDelayForTesting", BSON("backoffDelayMs" << backOffDelayMs)};
    unittest::ServerParameterGuard maxAttemptsGuard("defaultClientMaxRetryAttempts", 3);

    // Retryable so the underlying strategy permits a retry, and system-overloaded so the adaptive
    // strategy consumes a token from the shared per-shard retry budget.
    const BSONObj overloadedError = makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable,
        "dummy msg",
        {ErrorLabel::kRetryableError, ErrorLabel::kSystemOverloadedError});

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    auto shardState = getShardState(kTestShardIds[0]);
    auto& budget = shardState->retryBudget;

    // getMore #1: a plain success with the cursor still open. This drives the strategy rebuild in
    // '_handleBatchResponse', so getMore #2 runs on a freshly rebuilt strategy.
    ASSERT_FALSE(arm->ready());
    unittest::assertGet(arm->nextEvent());
    {
        std::vector<CursorResponse> responses;
        responses.emplace_back(kTestNss, CursorId(1), std::vector<BSONObj>{fromjson("{_id: 1}")});
        scheduleNetworkResponses(std::move(responses));
    }
    runScheduledTasks(operationContext());  // Run the response callback on the baton.
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_FALSE(arm->ready());

    // getMore #2 runs on the rebuilt strategy. If the rebuild preserved the shared per-shard budget
    // (rather than handing the getMore a fresh one), an overloaded error must consume a token from
    // the very budget that 'getShardState' exposes.
    const double balanceBeforeGetMore2 = budget.getBalance_forTest();
    unittest::assertGet(arm->nextEvent());
    scheduleNetworkResponseObjs({overloadedError});
    // Run '_handleBatchResponse', which records the overloaded failure and consumes a budget token.
    runScheduledTasks(operationContext());
    ASSERT_LT(budget.getBalance_forTest(), balanceBeforeGetMore2);

    // Advance past the (deterministic) backoff. The callback fires and defers. 'nextEvent()'
    // dispatches the retry via '_scheduleGetMores()', then complete getMore #2 and exhaust
    // the cursor.
    ASSERT_FALSE(networkHasReadyRequests());  // Still backing off.
    advanceTime(Milliseconds(backOffDelayMs));
    runScheduledTasks(operationContext());  // Fire the backoff timer.
    runReadyCallbacks();                    // Run the retry callback (defers).
    unittest::assertGet(arm->nextEvent());  // Dispatch the retry.
    ASSERT_TRUE(networkHasReadyRequests());
    {
        std::vector<CursorResponse> responses;
        responses.emplace_back(kTestNss, CursorId(0), std::vector<BSONObj>{fromjson("{_id: 2}")});
        scheduleNetworkResponses(std::move(responses));
    }
    runScheduledTasks(operationContext());  // Run the response callback on the baton.
    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(arm->remotesExhausted());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 2}"), *unittest::assertGet(arm->nextReady()).getResult());
}

// Regression test for SERVER-133148 / BF-45368: when the ARM retry callback fires while the ARM
// is attached, the callback must NOT re-dispatch a network request. Instead it defers
// unconditionally, and the retry happens only when 'nextEvent()' → '_scheduleGetMores()' builds
// a fresh 'RemoteCommandRequest' from the current 'OperationContext'. This prevents the egress
// metadata mismatch that caused the invariant when the callback ran on a different opCtx.
TEST_F(AsyncResultsMergerTest, AttachedToDifferentOpCtxAtRetryDoesNotReDispatch) {
    const auto backOffDelayMs = 1000;
    FailPointEnableBlock fp{"setBackoffDelayForTesting", BSON("backoffDelayMs" << backOffDelayMs)};

    const BSONObj retryableErrorResponse = makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable,
        "dummy msg",
        {ErrorLabel::kRetryableError, ErrorLabel::kSystemOverloadedError});

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    unittest::assertGet(arm->nextEvent());

    // Deliver a retryable error while attached.
    scheduleNetworkResponseObjs({retryableErrorResponse});
    runScheduledTasks(operationContext());
    ASSERT_FALSE(networkHasReadyRequests());

    // Advance past the backoff and fire the callback.
    advanceTime(Milliseconds(backOffDelayMs + 1));
    runScheduledTasks(operationContext());
    runReadyCallbacks();

    // The callback must NOT have re-dispatched a network request (the key fix).
    ASSERT_FALSE(networkHasReadyRequests());

    // 'nextEvent()' drives '_scheduleGetMores()' which builds a fresh request and dispatches
    // the retry.
    unittest::assertGet(arm->nextEvent());

    // The retry getMore should now be on the network. Respond with success.
    std::vector<CursorResponse> responses;
    std::vector<BSONObj> batch = {fromjson("{_id: 1}")};
    responses.emplace_back(kTestNss, CursorId(0), batch);
    scheduleNetworkResponses(std::move(responses));

    runScheduledTasks(operationContext());

    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(arm->remotesExhausted());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
}

// When a remote cursor is closed via 'closeShardCursors()' while a retry-backoff timer is
// outstanding, the timer callback must not cause any assertion failures or dangling state when
// it fires later.
TEST_F(AsyncResultsMergerTest, CloseShardCursorsDuringBackoffCleansUp) {
    const auto backOffDelayMs = 1000;
    FailPointEnableBlock fp{"setBackoffDelayForTesting", BSON("backoffDelayMs" << backOffDelayMs)};

    const BSONObj retryableErrorResponse = makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable,
        "dummy msg",
        {ErrorLabel::kRetryableError, ErrorLabel::kSystemOverloadedError});

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 2, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    unittest::assertGet(arm->nextEvent());

    // Deliver a success response for shard 0.
    {
        std::vector<CursorResponse> successForShard0;
        successForShard0.emplace_back(
            kTestNss, CursorId(1), std::vector<BSONObj>{fromjson("{_id: 0}")});
        scheduleNetworkResponses(std::move(successForShard0));
    }
    runScheduledTasks(operationContext());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 0}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_FALSE(arm->ready());

    // Deliver a retryable error for shard 1's pending getMore (already scheduled by the
    // first 'nextEvent()').
    scheduleNetworkResponseObjs({retryableErrorResponse});
    runScheduledTasks(operationContext());
    ASSERT_FALSE(networkHasReadyRequests());

    // While backoff for shard 1 is pending, close cursors for shard 1.
    arm->closeShardCursors({kTestShardIds[1]}, ShardTag::kDefault);

    // closeShardCursors() schedules a killCursors command. Consume it so it doesn't interfere
    // with subsequent network scheduling.
    blackHoleNextRequest();

    // Advance past the backoff and fire the callback. The remote is still alive via its
    // intrusive_ptr (captured in the callback lambda), but is erased from _remotes. The
    // callback defers (returns the remote to 'Idle', signals event) without asserting.
    advanceTime(Milliseconds(backOffDelayMs + 1));
    runScheduledTasks(operationContext());
    runReadyCallbacks();

    // The ARM should still be in a healthy state with only shard 0 remaining.
    ASSERT_EQ(1, arm->getNumRemotes());

    // Shard 0 still produces results on nextEvent().
    unittest::assertGet(arm->nextEvent());
    {
        std::vector<CursorResponse> responses;
        std::vector<BSONObj> batch0b = {fromjson("{_id: 1}")};
        responses.emplace_back(kTestNss, CursorId(0), batch0b);
        scheduleNetworkResponses(std::move(responses));
    }
    runScheduledTasks(operationContext());
    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
}

// Verify that a tailable awaitData cursor handles a retryable error by deferring the retry
// (rather than re-dispatching in the callback), and that the cursor continues to function
// after the backoff.
TEST_F(AsyncResultsMergerTest, TailableAwaitDataRetryDefersCorrectly) {
    const auto backOffDelayMs = 1000;
    FailPointEnableBlock fp{"setBackoffDelayForTesting", BSON("backoffDelayMs" << backOffDelayMs)};

    const BSONObj retryableErrorResponse = makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable,
        "dummy msg",
        {ErrorLabel::kRetryableError, ErrorLabel::kSystemOverloadedError});

    BSONObj findCmd = fromjson("{find: 'testcoll', tailable: true, awaitData: true}");
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 5, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors), findCmd);

    ASSERT_FALSE(arm->ready());
    unittest::assertGet(arm->nextEvent());

    // Deliver a retryable error.
    scheduleNetworkResponseObjs({retryableErrorResponse});
    runScheduledTasks(operationContext());
    ASSERT_FALSE(networkHasReadyRequests());

    // Advance past the backoff; the callback fires and defers.
    advanceTime(Milliseconds(backOffDelayMs + 1));
    runScheduledTasks(operationContext());
    runReadyCallbacks();

    // No re-dispatch from the callback.
    ASSERT_FALSE(networkHasReadyRequests());

    // nextEvent() re-dispatches a fresh getMore.
    unittest::assertGet(arm->nextEvent());

    // Respond with data to confirm the cursor is functional after the retry.
    {
        std::vector<CursorResponse> responses;
        std::vector<BSONObj> batch = {fromjson("{_id: 1}")};
        responses.emplace_back(kTestNss, CursorId(0), batch);
        scheduleNetworkResponses(std::move(responses));
    }
    runScheduledTasks(operationContext());

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
}

// Tests that a successful response which arrives after the ARM already recorded a fatal error is
// still accounted for: its metrics are aggregated and it updates the remote's cursor id. Otherwise
// a cursor that the shard already closed would be sent a redundant killCursors when the ARM is
// killed.
TEST_F(AsyncResultsMergerTest, FinalResponseAfterFatalErrorStillUpdatesCursorIdAndMetrics) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 5, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(kTestNss, 6, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    auto readyEvent = unittest::assertGet(arm->nextEvent());
    ASSERT_EQ(2, getNumPendingRequests());

    // The first shard's getMore fails fatally. 'CursorNotFound' means that cursor is already dead,
    // so killing the ARM later does not send it a killCursors.
    scheduleErrorResponse(executor::RemoteCommandResponse::make_forTest(
        Status(ErrorCodes::CursorNotFound, "cursor is gone")));
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    ASSERT_TRUE(arm->ready());
    ASSERT_EQ(ErrorCodes::CursorNotFound, arm->nextReady().getStatus().code());

    // The second shard's getMore was still in flight. Its response closes the cursor.
    CursorMetrics metrics(/*keysExamined=*/2,
                          /*docsExamined=*/5,
                          /*bytesRead=*/13,
                          /*readingTimeMicros=*/17,
                          /*workingTimeMillis=*/7,
                          /*hasSortStage=*/false,
                          /*usedDisk=*/false,
                          /*fromMultiPlanner=*/false,
                          /*fromPlanCache=*/false);
    std::vector<BSONObj> batch = {fromjson("{_id: 1}")};
    scheduleNetworkResponse(CursorResponse(kTestNss,
                                           CursorId(0),
                                           std::move(batch),
                                           /*atClusterTime=*/boost::none,
                                           /*postBatchResumeToken=*/boost::none,
                                           /*writeConcernError=*/boost::none,
                                           /*varsField=*/boost::none,
                                           /*explainField=*/boost::none,
                                           /*cursorType=*/boost::none,
                                           std::move(metrics)));
    runScheduledTasks(operationContext());

    ASSERT_EQ(2, arm->peekMetrics_forTest().keysExamined);
    ASSERT_EQ(5, arm->peekMetrics_forTest().docsExamined);

    // Both cursors are closed on the shards, so killing the ARM must not send any killCursors.
    auto killFuture = arm->kill(operationContext());
    ASSERT_EQ(0, getNumPendingRequests());
    killFuture.wait();
}

// Tests the per-remote 'RemoteState' across a successful getMore lifecycle. Buffered documents are
// orthogonal to the state: a remote returns to 'Idle' as soon as its response is processed, whether
// or not it has buffered documents or an open cursor.
TEST_F(AsyncResultsMergerTest, PerRemoteStateTransitionsThroughSuccessLifecycle) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));
    assertRemoteState<AsyncResultsMerger::Idle>(*arm, 0);

    auto readyEvent = unittest::assertGet(arm->nextEvent());
    assertRemoteState<AsyncResultsMerger::GetMoreInFlight>(*arm, 0);

    std::vector<CursorResponse> responses;
    responses.emplace_back(kTestNss, CursorId(1), std::vector<BSONObj>{fromjson("{_id: 1}")});
    scheduleNetworkResponses(std::move(responses));
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    assertRemoteState<AsyncResultsMerger::Idle>(*arm, 0);
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());

    readyEvent = unittest::assertGet(arm->nextEvent());
    assertRemoteState<AsyncResultsMerger::GetMoreInFlight>(*arm, 0);

    responses.clear();
    responses.emplace_back(kTestNss, CursorId(0), std::vector<BSONObj>{fromjson("{_id: 2}")});
    scheduleNetworkResponses(std::move(responses));
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());
    assertRemoteState<AsyncResultsMerger::Idle>(*arm, 0);
    ASSERT_TRUE(arm->remotesExhausted());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 2}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(arm->isEOF());
}

// Tests that a remote stays in 'InBackoff' until the timer fires, then returns to 'Idle' without
// dispatching; the retry is dispatched by the next 'nextEvent()'.
TEST_F(AsyncResultsMergerTest, PerRemoteRetryableErrorTransitionsToBackoffAndDefers) {
    const auto backOffDelayMs = 1000;
    FailPointEnableBlock fp{"setBackoffDelayForTesting", BSON("backoffDelayMs" << backOffDelayMs)};

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    unittest::assertGet(arm->nextEvent());
    assertRemoteState<AsyncResultsMerger::GetMoreInFlight>(*arm, 0);

    scheduleNetworkResponseObjs({makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable,
        "dummy msg",
        {ErrorLabel::kRetryableError, ErrorLabel::kSystemOverloadedError})});
    runScheduledTasks(operationContext());
    ASSERT_FALSE(networkHasReadyRequests());
    assertRemoteState<AsyncResultsMerger::InBackoff>(*arm, 0);

    advanceTime(Milliseconds(backOffDelayMs + 1));
    runScheduledTasks(operationContext());
    runReadyCallbacks();
    assertRemoteState<AsyncResultsMerger::Idle>(*arm, 0);
    ASSERT_FALSE(networkHasReadyRequests());

    unittest::assertGet(arm->nextEvent());
    assertRemoteState<AsyncResultsMerger::GetMoreInFlight>(*arm, 0);
    ASSERT_TRUE(networkHasReadyRequests());

    std::vector<CursorResponse> responses;
    responses.emplace_back(kTestNss, CursorId(0), std::vector<BSONObj>{fromjson("{_id: 1}")});
    scheduleNetworkResponses(std::move(responses));
    runScheduledTasks(operationContext());
    assertRemoteState<AsyncResultsMerger::Idle>(*arm, 0);
    ASSERT_TRUE(arm->remotesExhausted());
}
// Tests that closing a shard's cursors while a backoff timer is pending for that remote cancels
// just that remote's timer (via the 'InBackoff' state's timer callback handle), rather than leaving
// it armed against a remote that has been removed from '_remotes'. The cancelled timer callback
// runs, and signals the current event, without the clock advancing to the deadline.
TEST_F(AsyncResultsMergerTest, CloseShardCursorsCancelsPendingBackoffTimer) {
    const auto backOffDelayMs = 1000;
    FailPointEnableBlock fp{"setBackoffDelayForTesting", BSON("backoffDelayMs" << backOffDelayMs)};

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    auto readyEvent = unittest::assertGet(arm->nextEvent());
    scheduleNetworkResponseObjs({makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable,
        "dummy msg",
        {ErrorLabel::kRetryableError, ErrorLabel::kSystemOverloadedError})});
    runScheduledTasks(operationContext());
    ASSERT_FALSE(networkHasReadyRequests());
    assertRemoteState<AsyncResultsMerger::InBackoff>(*arm, 0);

    // Closing the shard schedules a fire-and-forget killCursors, left pending so the checks below
    // can see that no getMore is dispatched alongside it.
    arm->closeShardCursors({kTestShardIds[0]}, ShardTag::kDefault);
    ASSERT_EQ(0, arm->getNumRemotes());

    // Cancelling the timer runs its callback early, which returns the remote to 'Idle' and signals
    // the current event - without the clock ever reaching the deadline. That promptness is the
    // whole point of the test: it is what distinguishes a cancelled timer from one that merely
    // elapses. The event is probed rather than awaited because a timer that was NOT cancelled would
    // leave the event unsignaled, and on the mock clock 'waitForEvent()' would then hang the test
    // instead of failing it.
    runScheduledTasks(operationContext());
    runReadyCallbacks();
    bool eventSignaled = false;
    ASSERT_OK(executor()
                  ->onEvent(readyEvent,
                            [&eventSignaled](const executor::TaskExecutor::CallbackArgs&) {
                                eventSignaled = true;
                            })
                  .getStatus());
    runReadyCallbacks();
    ASSERT_TRUE(eventSignaled) << "closeShardCursors() did not cancel the pending backoff timer";

    // Nor may the cancelled timer dispatch a retry once the deadline passes: the only pending
    // request is the close's killCursors.
    advanceTime(Milliseconds(backOffDelayMs + 1));
    runScheduledTasks(operationContext());
    runReadyCallbacks();
    ASSERT_EQ(1u, getNumPendingRequests());
    assertKillCursorsCmdHasCursorId(getNthPendingRequest(0u).cmdObj, 1);
}

// Shutting down the executor while a remote is 'InBackoff' cancels the backoff timer without
// closing the remote or killing the ARM. The timer callback must return the remote to 'Idle'
// without recording the never-elapsed backoff, and kill() must then complete.
TEST_F(AsyncResultsMergerTest, KillAfterTaskExecutorShutdownWithBackoffPending) {
    const auto backOffDelayMs = 1000;
    FailPointEnableBlock fp{"setBackoffDelayForTesting", BSON("backoffDelayMs" << backOffDelayMs)};

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    unittest::assertGet(arm->nextEvent());
    scheduleNetworkResponseObjs({makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable,
        "dummy msg",
        {ErrorLabel::kRetryableError, ErrorLabel::kSystemOverloadedError})});
    runScheduledTasks(operationContext());
    assertRemoteState<AsyncResultsMerger::InBackoff>(*arm, 0);

    shutdownExecutor();
    auto killFuture = arm->kill(operationContext());
    waitForKillFuture(killFuture);
    assertRemoteState<AsyncResultsMerger::Idle>(*arm, 0);

    auto shardState = getShardState(kTestShardIds[0]);
    auto& [_, stats] = *shardState;
    ASSERT_EQ(0, stats.totalBackoffTimeMillis.load());
}

// Tests that kill() cancels a backoff timer that a stalled retry callback has re-armed. The stall
// fail point stays enabled for the whole test: kill() must not depend on it being turned off, so
// the timer it cancels has to be the one the stalled callback last armed rather than the one it
// originally fired from.
TEST_F(AsyncResultsMergerTest, KillCancelsStalledBackoffTimer) {
    const auto backOffDelayMs = 1000;
    FailPointEnableBlock backoffFp{"setBackoffDelayForTesting",
                                   BSON("backoffDelayMs" << backOffDelayMs)};
    // Deliberately held open across the kill below.
    FailPointEnableBlock stallFp{"stallArmRetryBackoff"};

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    unittest::assertGet(arm->nextEvent());
    scheduleNetworkResponseObjs({makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable,
        "dummy msg",
        {ErrorLabel::kRetryableError, ErrorLabel::kSystemOverloadedError})});
    runScheduledTasks(operationContext());
    assertRemoteState<AsyncResultsMerger::InBackoff>(*arm, 0);

    // The backoff timer fires into the stall, which re-arms it rather than running the retry: the
    // remote stays 'InBackoff' and no retry getMore is dispatched. The re-armed timer is what the
    // 'InBackoff' state now carries, so this is the arming that kill() below has to cancel.
    advanceTime(Milliseconds(backOffDelayMs + 1));
    runScheduledTasks(operationContext());
    runReadyCallbacks();
    assertRemoteState<AsyncResultsMerger::InBackoff>(*arm, 0);
    ASSERT_FALSE(networkHasReadyRequests());

    auto killFuture = arm->kill(operationContext());
    runScheduledTasks(operationContext());
    runReadyCallbacks();
    ASSERT_TRUE(killFuture.isReady());
    assertRemoteState<AsyncResultsMerger::Idle>(*arm, 0);

    // The cancelled timer contributes no backoff time, which is only true if kill() cancelled the
    // re-armed timer rather than letting it elapse.
    auto shardState = getShardState(kTestShardIds[0]);
    auto& [_, stats] = *shardState;
    ASSERT_EQ(0, stats.totalBackoffTimeMillis.load());
}

// Complement to the detach coverage in the PR underneath this one. 'RetryNotDispatchedBeforeBackoff
// DeadlineEvenIfCallerPolls' detaches and reattaches while the backoff is armed and fires the
// deadline attached; 'RetryNotDispatchedBeforeBackoffDeadlineWhileDetached' delivers the error
// while detached but also reattaches before the deadline. Neither fires the timer with the ARM
// still detached - the state a stashed cursor sits in - so this pins that a deadline elapsing while
// the ARM is detached still completes the backoff and signals the current event with nobody driving
// the baton, and that the retry is dispatchable once the ARM reattaches.
TEST_F(AsyncResultsMergerTest, BackoffTimerSurvivesDetachAtFullLength) {
    const auto backOffDelayMs = 1000;
    FailPointEnableBlock fp{"setBackoffDelayForTesting", BSON("backoffDelayMs" << backOffDelayMs)};

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    ASSERT_FALSE(arm->ready());
    auto readyEvent = unittest::assertGet(arm->nextEvent());

    // Deliver the retryable error while attached; the remote enters backoff.
    scheduleNetworkResponseObjs({makeResponseObjWithErrorLabels(
        ErrorCodes::HostUnreachable,
        "dummy msg",
        {ErrorLabel::kRetryableError, ErrorLabel::kSystemOverloadedError})});
    runScheduledTasks(operationContext());
    ASSERT_FALSE(networkHasReadyRequests());
    assertRemoteState<AsyncResultsMerger::InBackoff>(*arm, 0);

    // Detach and leave the ARM detached across the deadline.
    arm->detachFromOperationContext();
    advanceTime(Milliseconds(backOffDelayMs + 1));
    runReadyCallbacks();

    // The timer fired on the executor with no baton driven: the backoff completed and the current
    // event was signaled while the ARM was still detached.
    ASSERT_TRUE(executor()->waitForEvent(operationContext(), readyEvent).isOK());

    // Reattach and drive the retry via 'nextEvent()'; then complete it successfully so the
    // fixture shuts down cleanly.
    arm->reattachToOperationContext(operationContext());
    unittest::assertGet(arm->nextEvent());
    ASSERT_TRUE(networkHasReadyRequests());
    std::vector<CursorResponse> responses;
    responses.emplace_back(kTestNss, CursorId(0), std::vector<BSONObj>{fromjson("{_id: 1}")});
    scheduleNetworkResponses(std::move(responses));
    runScheduledTasks(operationContext());

    ASSERT_TRUE(arm->ready());
    ASSERT_TRUE(arm->remotesExhausted());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
}

// 'kill()' shuts down the sub-baton while holding '_mutex'. A response continuation still queued on
// it must not run inline (it would self-deadlock re-locking '_mutex'): the executor's
// 'GuaranteedExecutorWithFallback' wrapper hands the refused continuation back to the executor.
TEST_F(AsyncResultsMergerTest, KillWithResponseQueuedOnSubBatonFailsOverToExecutor) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    unittest::assertGet(arm->nextEvent());
    std::vector<CursorResponse> responses;
    responses.emplace_back(kTestNss, CursorId(1), std::vector<BSONObj>{fromjson("{_id: 1}")});
    scheduleNetworkResponses(std::move(responses));
    // Pump only the executor, leaving the continuation queued on the sub-baton.
    runReadyCallbacks();
    assertRemoteState<AsyncResultsMerger::GetMoreInFlight>(*arm, 0);

    auto killFuture = arm->kill(operationContext());
    waitForKillFuture(killFuture);
}

// Same as above, for 'detachFromOperationContext()': the queued continuation fails over to the
// executor and still processes the batch.
TEST_F(AsyncResultsMergerTest, DetachWithResponseQueuedOnSubBatonFailsOverToExecutor) {
    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(kTestNss, 1, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    unittest::assertGet(arm->nextEvent());
    std::vector<CursorResponse> responses;
    responses.emplace_back(kTestNss, CursorId(0), std::vector<BSONObj>{fromjson("{_id: 1}")});
    scheduleNetworkResponses(std::move(responses));
    runReadyCallbacks();
    ASSERT_FALSE(arm->ready());

    arm->detachFromOperationContext();
    runReadyCallbacks();
    arm->reattachToOperationContext(operationContext());

    ASSERT_TRUE(arm->ready());
    ASSERT_BSONOBJ_EQ(fromjson("{_id: 1}"), *unittest::assertGet(arm->nextReady()).getResult());
    ASSERT_TRUE(unittest::assertGet(arm->nextReady()).isEOF());
}

// The killCursors command must target each remote cursor's own namespace, which can differ from the
// namespace the ARM was created with (e.g. a view or a $lookup/$unionWith sub-pipeline).
TEST_F(AsyncResultsMergerTest, KillCursorsTargetsRemoteCursorNamespaces) {
    const auto remoteNss0 = NamespaceString::createNamespaceString_forTest("otherdb0.othercoll0");
    const auto remoteNss1 = NamespaceString::createNamespaceString_forTest("otherdb1.othercoll1");
    ASSERT_NE(kTestNss.dbName(), remoteNss0.dbName());
    ASSERT_NE(kTestNss.coll(), remoteNss0.coll());

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(remoteNss0, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(remoteNss1, 2, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    auto killFuture = arm->kill(operationContext());
    waitForKillFuture(killFuture);

    ASSERT_EQ(2u, getNumPendingRequests());
    for (size_t i = 0; i < 2u; ++i) {
        auto request = getNthPendingRequest(i);
        const auto cursorId = request.cmdObj["cursors"].Array()[0].numberLong();
        ASSERT_TRUE(cursorId == 1 || cursorId == 2) << cursorId;
        assertKillCursorsCmdTargetsNamespace(request, cursorId == 1 ? remoteNss0 : remoteNss1);
    }
}

TEST_F(AsyncResultsMergerTest, CloseShardCursorsKillCursorsTargetsRemoteCursorNamespace) {
    const auto remoteNss0 = NamespaceString::createNamespaceString_forTest("otherdb0.othercoll0");
    const auto remoteNss1 = NamespaceString::createNamespaceString_forTest("otherdb1.othercoll1");

    std::vector<RemoteCursor> cursors;
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[0], kTestShardHosts[0], CursorResponse(remoteNss0, 1, {})));
    cursors.push_back(
        makeRemoteCursor(kTestShardIds[1], kTestShardHosts[1], CursorResponse(remoteNss1, 2, {})));
    auto arm = makeARMFromExistingCursors(std::move(cursors));

    arm->closeShardCursors({kTestShardIds[0]}, ShardTag::kDefault);
    ASSERT_EQ(1u, getNumPendingRequests());
    auto request = getNthPendingRequest(0u);
    assertKillCursorsCmdHasCursorId(request.cmdObj, 1);
    assertKillCursorsCmdTargetsNamespace(request, remoteNss0);
    blackHoleNextRequest();

    auto killFuture = arm->kill(operationContext());
    waitForKillFuture(killFuture);
    ASSERT_EQ(1u, getNumPendingRequests());
    request = getNthPendingRequest(0u);
    assertKillCursorsCmdHasCursorId(request.cmdObj, 2);
    assertKillCursorsCmdTargetsNamespace(request, remoteNss1);
}

}  // namespace
}  // namespace mongo
