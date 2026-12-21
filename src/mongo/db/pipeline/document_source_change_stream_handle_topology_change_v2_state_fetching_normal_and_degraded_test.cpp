// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/exec/agg/change_stream_handle_topology_change_v2_stage.h"
#include "mongo/db/exec/agg/mock_stage.h"
#include "mongo/db/pipeline/change_stream_read_mode.h"
#include "mongo/db/pipeline/change_stream_reader_context_mock.h"
#include "mongo/db/pipeline/document_source.h"
#include "mongo/db/pipeline/document_source_change_stream_handle_topology_change_v2_test_helpers.h"
#include "mongo/db/pipeline/historical_placement_fetcher_mock.h"
#include "mongo/s/change_streams/database_change_stream_shard_targeter_impl.h"
#include "mongo/stdx/unordered_set.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"

#include <memory>

#include <boost/optional/optional.hpp>

namespace mongo {
namespace {

using namespace test;

class DSV2StateFetchingNormalAndDegradedTest : public ChangeStreamStageTestNoSetup {};
using DSV2StateFetchingNormalAndDegradedTestDeathTest = DSV2StateFetchingNormalAndDegradedTest;

// Tests state machine for input state kFetchingNormalGettingChangeEvent for non-control events.
TEST_F(DSV2StateFetchingNormalAndDegradedTest,
       StateFetchingNormalGettingChangeEventNonControlEvents) {
    const Timestamp ts = Timestamp(23, 0);
    const Timestamp segmentEndTimestamp = Timestamp(42, 1);

    getExpCtx()->setChangeStreamSpec(
        buildChangeStreamSpec(ts, ChangeStreamReadMode::kIgnoreRemovedShards));

    // Prepare ShardTargeterMock responses.
    std::vector<ChangeStreamShardTargeterMock::Response> shardTargeterResponses;
    shardTargeterResponses.emplace_back(Timestamp(23, 0),
                                        ShardTargeterDecision::kContinue,
                                        segmentEndTimestamp,
                                        V2StageTestHelpers::kEmptyShardTargeterCallback);

    auto changeStreamReaderBuilder = std::make_shared<ChangeStreamReaderBuilderMock>(
        [=](OperationContext* opCtx, const ChangeStream& changeStream) {
            auto shardTargeter = std::make_unique<ChangeStreamShardTargeterMock>();
            shardTargeter->bufferResponses(shardTargeterResponses);
            return shardTargeter;
        });
    auto dataToShardsAllocationQueryService =
        std::make_unique<DataToShardsAllocationQueryServiceMock>();

    // Test that the stage returns all inputs as they are.
    const BSONObj doc1 = BSON("operationType" << "test1" << "foo" << "bar");
    const BSONObj doc2 = BSON("operationType" << "test2" << "test" << "value");

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        DocumentSource::GetNextResult::makePauseExecution(),
        Document::fromBsonWithMetaData(doc1),
        DocumentSource::GetNextResult::makePauseExecution(),
        Document::fromBsonWithMetaData(doc2),
        DocumentSource::GetNextResult::makeEOF(),
    };

    auto source = MockWithUndoStage::createForTest(inputDocs, getExpCtx());

    auto params =
        buildParametersForTest(getExpCtx(),
                               V2StageTestHelpers::kDefaultMinAllocationToShardsPollPeriodSecs,
                               changeStreamReaderBuilder.get(),
                               dataToShardsAllocationQueryService.get(),
                               source);

    auto docSource = make_intrusive<V2Stage>(getExpCtx(), params);
    exec::agg::MockStage::setSource_forTest(docSource, source.get());

    docSource->setState_forTest(V2Stage::State::kFetchingNormalGettingChangeEvent,
                                /*validateStateTransition=*/false);

    // Check return value 1 (pause).
    auto result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->isPaused());
    ASSERT_EQ(V2Stage::State::kFetchingNormalGettingChangeEvent, docSource->getState_forTest());

    // Check return value 2 (doc1).
    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->isAdvanced());
    ASSERT_BSONOBJ_EQ(doc1, result->getDocument().toBson());
    ASSERT_EQ(V2Stage::State::kFetchingNormalGettingChangeEvent, docSource->getState_forTest());

    // Check return value 3 (pause).
    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->isPaused());
    ASSERT_EQ(V2Stage::State::kFetchingNormalGettingChangeEvent, docSource->getState_forTest());

    // Check return value 4 (doc2).
    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->isAdvanced());
    ASSERT_BSONOBJ_EQ(doc2, result->getDocument().toBson());
    ASSERT_EQ(V2Stage::State::kFetchingNormalGettingChangeEvent, docSource->getState_forTest());

    // Check return value 5 (eof).
    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->isEOF());
    ASSERT_EQ(V2Stage::State::kFetchingNormalGettingChangeEvent, docSource->getState_forTest());
}

// In the strict and normal fetching states, a resume-gap error event makes the stage refresh the
// shard placement as of the gap's earliest oplog timestamp, while other events do not. Both are
// returned unchanged.
void runResumeGapTest(const boost::intrusive_ptr<ExpressionContextForTest>& expCtx,
                      V2Stage::State state,
                      ChangeStreamReadMode readMode) {
    const Timestamp earliestOplogTimestamp(42, 1);
    DocumentSourceChangeStreamSpec spec = buildChangeStreamSpec(Timestamp(23, 0), readMode);
    spec.setShowErrorsAsEvents(true);
    expCtx->setChangeStreamSpec(std::move(spec));

    // The targeter expects exactly one event: a second one would find its response queue empty.
    std::vector<Document> eventsSeenByTargeter;
    std::vector<ChangeStreamShardTargeterMock::Response> shardTargeterResponses;
    shardTargeterResponses.emplace_back(
        Document{},
        ShardTargeterDecision::kContinue,
        boost::optional<Timestamp>{},
        [&](ChangeStreamShardTargeterMock::TimestampOrDocument event, ChangeStreamReaderContext&) {
            eventsSeenByTargeter.push_back(std::get<Document>(event));
        });
    auto changeStreamReaderBuilder = std::make_shared<ChangeStreamReaderBuilderMock>(
        [=](OperationContext* opCtx, const ChangeStream& changeStream) {
            auto shardTargeter = std::make_unique<ChangeStreamShardTargeterMock>();
            shardTargeter->bufferResponses(shardTargeterResponses);
            return shardTargeter;
        });
    auto dataToShardsAllocationQueryService =
        std::make_unique<DataToShardsAllocationQueryServiceMock>();

    const BSONObj token = buildHighWaterMarkToken(Timestamp(23, 1));
    const BSONObj otherErrorEvent =
        BSON("operationType" << "error" << "_id" << token << "error"
                             << BSON("source" << "transform") << "$sortKey" << BSON_ARRAY(token));
    const BSONObj resumeGapEvent =
        BSON("operationType" << "error" << "_id" << token << "error"
                             << BSON("source" << "resume-gap" << "earliestOplogTimestamp"
                                              << earliestOplogTimestamp)
                             << "$sortKey" << BSON_ARRAY(token)
                             << Document::metaFieldChangeStreamResumeGapTimestamp
                             << earliestOplogTimestamp);

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        Document::fromBsonWithMetaData(otherErrorEvent),
        Document::fromBsonWithMetaData(resumeGapEvent),
    };
    auto source = MockWithUndoStage::createForTest(inputDocs, expCtx);
    auto params =
        buildParametersForTest(expCtx,
                               V2StageTestHelpers::kDefaultMinAllocationToShardsPollPeriodSecs,
                               changeStreamReaderBuilder.get(),
                               dataToShardsAllocationQueryService.get(),
                               source);
    auto docSource = make_intrusive<V2Stage>(expCtx, params);
    exec::agg::MockStage::setSource_forTest(docSource, source.get());
    docSource->setState_forTest(state, /*validateStateTransition=*/false);

    auto result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_BSONOBJ_EQ(otherErrorEvent.removeField("$sortKey"), result->getDocument().toBson());
    ASSERT_TRUE(eventsSeenByTargeter.empty());

    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_BSONOBJ_EQ(resumeGapEvent.removeField("$sortKey")
                          .removeField(Document::metaFieldChangeStreamResumeGapTimestamp),
                      result->getDocument().toBson());
    ASSERT_EQ(state, docSource->getState_forTest());
    // The gap is handed to the targeter as a placement change one tick before
    // 'earliestOplogTimestamp', so the new cursors (opened one past the event) open exactly there.
    ASSERT_EQ(eventsSeenByTargeter.size(), 1);
    ASSERT_BSONOBJ_EQ(BSON("operationType" << "namespacePlacementChanged"
                                           << "clusterTime"
                                           << Timestamp(earliestOplogTimestamp.getSecs(),
                                                        earliestOplogTimestamp.getInc() - 1)
                                           << "ns" << BSONObj()),
                      eventsSeenByTargeter[0].toBson());
}

// Composes the resume-gap path with the REAL shard targeter: the newly placed shard's cursors
// must open exactly at the gap boundary.
void runResumeGapRetargetBoundaryTest(const boost::intrusive_ptr<ExpressionContextForTest>& expCtx,
                                      ChangeStreamReadMode readMode) {
    const Timestamp earliestOplogTimestamp(42, 1);
    DocumentSourceChangeStreamSpec spec = buildChangeStreamSpec(Timestamp(23, 0), readMode);
    spec.setShowErrorsAsEvents(true);
    expCtx->setChangeStreamSpec(std::move(spec));

    // The placement the targeter sees: shardA at the resume point, shardB joining at the boundary.
    const Timestamp initTime(23, 1);
    std::vector<HistoricalPlacementFetcherMock::Response> placementResponses{
        {initTime, HistoricalPlacement({ShardId("shardA")}, HistoricalPlacementStatus::OK)},
        {Timestamp(earliestOplogTimestamp.getSecs(), earliestOplogTimestamp.getInc() - 1),
         HistoricalPlacement({ShardId("shardA"), ShardId("shardB")},
                             HistoricalPlacementStatus::OK)},
    };
    // The real targeter, initialized at the resume point the way the stage's initialization
    // states would. A fresh instance per build, as the fetcher's responses are consumed statefully.
    auto changeStreamReaderBuilder = std::make_shared<ChangeStreamReaderBuilderMock>(
        [placementResponses, initTime](OperationContext* opCtx, const ChangeStream& changeStream) {
            auto fetcher = std::make_unique<HistoricalPlacementFetcherMock>();
            fetcher->bufferResponses(placementResponses);
            auto targeter =
                std::make_unique<DatabaseChangeStreamShardTargeterImpl>(std::move(fetcher));
            ChangeStreamReaderContextMock initReaderCtx(changeStream);
            targeter->initialize(opCtx, initTime, initReaderCtx);
            return targeter;
        });
    auto dataToShardsAllocationQueryService =
        std::make_unique<DataToShardsAllocationQueryServiceMock>();

    const BSONObj token = buildHighWaterMarkToken(Timestamp(23, 1));
    const BSONObj resumeGapEvent =
        BSON("operationType" << "error" << "_id" << token << "error"
                             << BSON("source" << "resume-gap" << "earliestOplogTimestamp"
                                              << earliestOplogTimestamp)
                             << "$sortKey" << BSON_ARRAY(token)
                             << Document::metaFieldChangeStreamResumeGapTimestamp
                             << earliestOplogTimestamp);

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        Document::fromBsonWithMetaData(resumeGapEvent),
    };
    auto source = MockWithUndoStage::createForTest(inputDocs, expCtx);
    auto params =
        buildParametersForTest(expCtx,
                               V2StageTestHelpers::kDefaultMinAllocationToShardsPollPeriodSecs,
                               changeStreamReaderBuilder.get(),
                               dataToShardsAllocationQueryService.get(),
                               source);
    auto docSource = make_intrusive<V2Stage>(expCtx, params);
    exec::agg::MockStage::setSource_forTest(docSource, source.get());
    docSource->setState_forTest(V2Stage::State::kFetchingGettingChangeEvent,
                                /*validateStateTransition=*/false);

    // The stream already targets shardA: the gap's placement change must open shardB only.
    auto* cursorManagerMock = getCursorManagerMock(params);
    cursorManagerMock->openCursorsOnDataShards(
        expCtx, expCtx->getOperationContext(), initTime, {ShardId("shardA")});

    auto result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_BSONOBJ_EQ(resumeGapEvent.removeField("$sortKey")
                          .removeField(Document::metaFieldChangeStreamResumeGapTimestamp),
                      result->getDocument().toBson());

    // The newly placed shard's cursors open exactly at the gap boundary.
    ASSERT_TRUE(cursorManagerMock->getLastDataShardOpenAtClusterTime().has_value());
    ASSERT_EQ(*cursorManagerMock->getLastDataShardOpenAtClusterTime(), earliestOplogTimestamp);
}

TEST_F(DSV2StateFetchingNormalAndDegradedTest, StateFetchingGettingChangeEventResumeGap) {
    runResumeGapTest(
        getExpCtx(), V2Stage::State::kFetchingGettingChangeEvent, ChangeStreamReadMode::kStrict);
}

TEST_F(DSV2StateFetchingNormalAndDegradedTest, ResumeGapRetargetOpensNewShardCursorsAtBoundary) {
    runResumeGapRetargetBoundaryTest(getExpCtx(), ChangeStreamReadMode::kStrict);
}

TEST_F(DSV2StateFetchingNormalAndDegradedTest, StateFetchingNormalGettingChangeEventResumeGap) {
    runResumeGapTest(getExpCtx(),
                     V2Stage::State::kFetchingNormalGettingChangeEvent,
                     ChangeStreamReadMode::kIgnoreRemovedShards);
}

// A forged resume-gap event must not trigger a retarget; verify the event is passed through
// untouched and the targeter is never asked to refresh placement.
void runForgedResumeGapTest(const boost::intrusive_ptr<ExpressionContextForTest>& expCtx,
                            V2Stage::State state,
                            ChangeStreamReadMode readMode,
                            const BSONObj& forgedEvent) {
    DocumentSourceChangeStreamSpec spec = buildChangeStreamSpec(Timestamp(23, 0), readMode);
    spec.setShowErrorsAsEvents(true);
    expCtx->setChangeStreamSpec(std::move(spec));

    std::vector<ChangeStreamShardTargeterMock::Response> shardTargeterResponses;
    auto changeStreamReaderBuilder = std::make_shared<ChangeStreamReaderBuilderMock>(
        [=](OperationContext* opCtx, const ChangeStream& changeStream) {
            auto shardTargeter = std::make_unique<ChangeStreamShardTargeterMock>();
            shardTargeter->bufferResponses(shardTargeterResponses);
            return shardTargeter;
        });
    auto dataToShardsAllocationQueryService =
        std::make_unique<DataToShardsAllocationQueryServiceMock>();

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        Document::fromBsonWithMetaData(forgedEvent),
    };
    auto source = MockWithUndoStage::createForTest(inputDocs, expCtx);
    auto params =
        buildParametersForTest(expCtx,
                               V2StageTestHelpers::kDefaultMinAllocationToShardsPollPeriodSecs,
                               changeStreamReaderBuilder.get(),
                               dataToShardsAllocationQueryService.get(),
                               source);
    auto docSource = make_intrusive<V2Stage>(expCtx, params);
    exec::agg::MockStage::setSource_forTest(docSource, source.get());
    docSource->setState_forTest(state, /*validateStateTransition=*/false);

    auto result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_BSONOBJ_EQ(forgedEvent.removeField("$sortKey"), result->getDocument().toBson());
    ASSERT_EQ(state, docSource->getState_forTest());
}

TEST_F(DSV2StateFetchingNormalAndDegradedTest, ForgedResumeGapDoesNotRetargetIgnoreRemovedShards) {
    const BSONObj token = buildHighWaterMarkToken(Timestamp(23, 1));
    runForgedResumeGapTest(getExpCtx(),
                           V2Stage::State::kFetchingNormalGettingChangeEvent,
                           ChangeStreamReadMode::kIgnoreRemovedShards,
                           BSON("operationType"
                                << "update" << "_id" << token << "error"
                                << BSON("source" << "resume-gap"
                                                 << "earliestOplogTimestamp" << Timestamp(42, 1))
                                << "$sortKey" << BSON_ARRAY(token)));
}

// The event body is indistinguishable from a genuine resume-gap event, but it was fabricated by a
// user reshaping stage and lacks the server-generation metadata.
TEST_F(DSV2StateFetchingNormalAndDegradedTest,
       FullyForgedResumeGapBodyWithoutMetadataDoesNotRetarget) {
    const BSONObj token = buildHighWaterMarkToken(Timestamp(23, 1));
    runForgedResumeGapTest(getExpCtx(),
                           V2Stage::State::kFetchingNormalGettingChangeEvent,
                           ChangeStreamReadMode::kIgnoreRemovedShards,
                           BSON("operationType"
                                << "error" << "_id" << token << "error"
                                << BSON("source" << "resume-gap"
                                                 << "earliestOplogTimestamp" << Timestamp(42, 1))
                                << "$sortKey" << BSON_ARRAY(token)));
}

// When the resume-gap retarget opens a cursor on a shard that has since been removed,
// 'ShardNotFound' is thrown. In ignoreRemovedShards mode the stream must recover by ending the
// segment at the gap's 'earliestOplogTimestamp' (not the requested, lost resume time) and by
// enabling undo mode for the degraded handler.
TEST_F(DSV2StateFetchingNormalAndDegradedTest,
       ResumeGapShardNotFoundBoundedByGapEarliestTimestampAndEnablesUndo) {
    DocumentSourceChangeStreamSpec spec =
        buildChangeStreamSpec(Timestamp(23, 0), ChangeStreamReadMode::kIgnoreRemovedShards);
    spec.setShowErrorsAsEvents(true);
    getExpCtx()->setChangeStreamSpec(std::move(spec));

    const Timestamp earliestOplogTimestamp(42, 1);
    const BSONObj token = buildHighWaterMarkToken(Timestamp(23, 1));
    const BSONObj resumeGapEvent =
        BSON("operationType" << "error" << "_id" << token << "error"
                             << BSON("source" << "resume-gap" << "earliestOplogTimestamp"
                                              << earliestOplogTimestamp)
                             << "$sortKey" << BSON_ARRAY(token)
                             << Document::metaFieldChangeStreamResumeGapTimestamp
                             << earliestOplogTimestamp);

    // The targeter returns kContinue and opens a cursor on a (now-removed) data shard.
    std::vector<ChangeStreamShardTargeterMock::Response> shardTargeterResponses;
    shardTargeterResponses.emplace_back(
        Document{},
        ShardTargeterDecision::kContinue,
        boost::optional<Timestamp>{},
        [](ChangeStreamShardTargeterMock::TimestampOrDocument, ChangeStreamReaderContext& rc) {
            rc.openCursorsOnDataShards(Timestamp(42, 1), stdx::unordered_set<ShardId>{{"shardA"}});
        });

    auto changeStreamReaderBuilder = std::make_shared<ChangeStreamReaderBuilderMock>(
        [=](OperationContext* opCtx, const ChangeStream& changeStream) {
            auto shardTargeter = std::make_unique<ChangeStreamShardTargeterMock>();
            shardTargeter->bufferResponses(shardTargeterResponses);
            return shardTargeter;
        });
    auto dataToShardsAllocationQueryService =
        std::make_unique<DataToShardsAllocationQueryServiceMock>();

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        Document::fromBsonWithMetaData(resumeGapEvent),
    };
    auto source = MockWithUndoStage::createForTest(inputDocs, getExpCtx());
    auto params =
        buildParametersForTest(getExpCtx(),
                               V2StageTestHelpers::kDefaultMinAllocationToShardsPollPeriodSecs,
                               changeStreamReaderBuilder.get(),
                               dataToShardsAllocationQueryService.get(),
                               source);

    // Fake an existing config-server cursor so the "cursor already open" (degraded) branch is
    // taken.
    getCursorManagerMock(params)->openCursorOnConfigServer(
        getExpCtx(), getOpCtx(), Timestamp(23, 0), /*opensDataShardsInSameBatch=*/false);
    // Opening the next cursor on the removed shard throws 'ShardNotFound'.
    getCursorManagerMock(params)->setThrowShardNotFoundExceptions(1);

    auto docSource = make_intrusive<V2Stage>(getExpCtx(), params);
    exec::agg::MockStage::setSource_forTest(docSource, source.get());
    docSource->setState_forTest(V2Stage::State::kFetchingNormalGettingChangeEvent,
                                /*validateStateTransition=*/false);

    auto result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_BSONOBJ_EQ(resumeGapEvent.removeField("$sortKey")
                          .removeField(Document::metaFieldChangeStreamResumeGapTimestamp),
                      result->getDocument().toBson());
    ASSERT_EQ(V2Stage::State::kFetchingDegradedGettingChangeEvent, docSource->getState_forTest());
    // The segment must end at the gap's earliest oplog timestamp, so that the next segment reads
    // it, and undo buffering must be enabled for the degraded handler.
    ASSERT_EQ(earliestOplogTimestamp, *docSource->getSegmentEndTimestamp_forTest());
    ASSERT_TRUE(getCursorManagerMock(params)->getUndoNextMode().value_or(false));
}

// When placement history is unavailable, 'handleEvent' returns 'kSwitchToV1' and the stage
// transitions to 'kDowngrading', mirroring the control-event path. The resume-gap event itself is
// still returned before the downgrade.
TEST_F(DSV2StateFetchingNormalAndDegradedTest,
       ResumeGapShardTargeterReturnsSwitchToV1TransitionsToDowngrading) {
    DocumentSourceChangeStreamSpec spec =
        buildChangeStreamSpec(Timestamp(23, 0), ChangeStreamReadMode::kIgnoreRemovedShards);
    spec.setShowErrorsAsEvents(true);
    getExpCtx()->setChangeStreamSpec(std::move(spec));

    const Timestamp earliestOplogTimestamp(42, 1);
    const BSONObj token = buildHighWaterMarkToken(Timestamp(23, 1));
    const BSONObj resumeGapEvent =
        BSON("operationType" << "error" << "_id" << token << "error"
                             << BSON("source" << "resume-gap" << "earliestOplogTimestamp"
                                              << earliestOplogTimestamp)
                             << "$sortKey" << BSON_ARRAY(token)
                             << Document::metaFieldChangeStreamResumeGapTimestamp
                             << earliestOplogTimestamp);

    // The targeter returns kSwitchToV1, meaning placement history is not available.
    std::vector<ChangeStreamShardTargeterMock::Response> shardTargeterResponses;
    shardTargeterResponses.emplace_back(Document{},
                                        ShardTargeterDecision::kSwitchToV1,
                                        boost::optional<Timestamp>{},
                                        V2StageTestHelpers::kEmptyShardTargeterCallback);

    auto changeStreamReaderBuilder = std::make_shared<ChangeStreamReaderBuilderMock>(
        [=](OperationContext* opCtx, const ChangeStream& changeStream) {
            auto shardTargeter = std::make_unique<ChangeStreamShardTargeterMock>();
            shardTargeter->bufferResponses(shardTargeterResponses);
            return shardTargeter;
        });
    auto dataToShardsAllocationQueryService =
        std::make_unique<DataToShardsAllocationQueryServiceMock>();

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        Document::fromBsonWithMetaData(resumeGapEvent),
    };
    auto source = MockWithUndoStage::createForTest(inputDocs, getExpCtx());
    auto params =
        buildParametersForTest(getExpCtx(),
                               V2StageTestHelpers::kDefaultMinAllocationToShardsPollPeriodSecs,
                               changeStreamReaderBuilder.get(),
                               dataToShardsAllocationQueryService.get(),
                               source);
    auto docSource = make_intrusive<V2Stage>(getExpCtx(), params);
    exec::agg::MockStage::setSource_forTest(docSource, source.get());
    docSource->setState_forTest(V2Stage::State::kFetchingNormalGettingChangeEvent,
                                /*validateStateTransition=*/false);

    auto result = docSource->runGetNextStateMachine_forTest();
    // The resume-gap event is still returned to the client before downgrading.
    ASSERT_TRUE(result.has_value());
    ASSERT_BSONOBJ_EQ(resumeGapEvent.removeField("$sortKey")
                          .removeField(Document::metaFieldChangeStreamResumeGapTimestamp),
                      result->getDocument().toBson());
    ASSERT_EQ(V2Stage::State::kDowngrading, docSource->getState_forTest());

    // Downgrading fails the stream with a resumable error on the next invocation.
    ASSERT_THROWS_CODE(docSource->runGetNextStateMachine_forTest(),
                       AssertionException,
                       ErrorCodes::RetryChangeStream);
    ASSERT_EQ(V2Stage::State::kFinal, docSource->getState_forTest());
}

// Tests state machine for input state kFetching for a control event.
TEST_F(DSV2StateFetchingNormalAndDegradedTest, StateFetchingNormalGettingChangeEventControlEvent) {
    getExpCtx()->setChangeStreamSpec(
        buildChangeStreamSpec(Timestamp(23, 0), ChangeStreamReadMode::kIgnoreRemovedShards));

    const BSONObj event = BSON("operationType" << "test" << "foo" << "bar" << "_id"
                                               << buildHighWaterMarkToken(Timestamp(23, 1))
                                               << Document::metaFieldChangeStreamControlEvent << 1);

    // Prepare ShardTargeterMock responses.
    std::vector<ChangeStreamShardTargeterMock::Response> shardTargeterResponses;
    shardTargeterResponses.emplace_back(Document{event},
                                        ShardTargeterDecision::kContinue,
                                        boost::optional<Timestamp>{},
                                        V2StageTestHelpers::kEmptyShardTargeterCallback);

    auto changeStreamReaderBuilder = std::make_shared<ChangeStreamReaderBuilderMock>(
        [=](OperationContext* opCtx, const ChangeStream& changeStream) {
            auto shardTargeter = std::make_unique<ChangeStreamShardTargeterMock>();
            shardTargeter->bufferResponses(shardTargeterResponses);
            return shardTargeter;
        });
    auto dataToShardsAllocationQueryService =
        std::make_unique<DataToShardsAllocationQueryServiceMock>();

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        DocumentSource::GetNextResult::makeAdvancedControlDocument(
            Document::fromBsonWithMetaData(event))};

    auto source = MockWithUndoStage::createForTest(inputDocs, getExpCtx());

    auto params =
        buildParametersForTest(getExpCtx(),
                               V2StageTestHelpers::kDefaultMinAllocationToShardsPollPeriodSecs,
                               changeStreamReaderBuilder.get(),
                               dataToShardsAllocationQueryService.get(),
                               source);

    auto docSource = make_intrusive<V2Stage>(getExpCtx(), params);
    exec::agg::MockStage::setSource_forTest(docSource, source.get());

    docSource->setState_forTest(V2Stage::State::kFetchingNormalGettingChangeEvent,
                                /*validateStateTransition=*/false);

    auto result = docSource->runGetNextStateMachine_forTest();
    ASSERT_FALSE(result.has_value());
    ASSERT_EQ(V2Stage::State::kFetchingNormalGettingChangeEvent, docSource->getState_forTest());

    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->isEOF());
    ASSERT_EQ(V2Stage::State::kFetchingNormalGettingChangeEvent, docSource->getState_forTest());
}

// An accounting control event is consumed by the downstream end-of-transaction synthesis stage, so
// the topology stage passes it through unchanged instead of routing it to the shard targeter.
TEST_F(DSV2StateFetchingNormalAndDegradedTest,
       StateFetchingNormalGettingChangeEventAccountingControlEventPassesThrough) {
    getExpCtx()->setChangeStreamSpec(
        buildChangeStreamSpec(Timestamp(23, 0), ChangeStreamReadMode::kIgnoreRemovedShards));

    const BSONObj event = BSON(
        "operationType" << "endOfTransaction" << "_id" << buildHighWaterMarkToken(Timestamp(23, 1))
                        << Document::metaFieldChangeStreamControlEvent << "accounting");

    auto changeStreamReaderBuilder = std::make_shared<ChangeStreamReaderBuilderMock>();
    auto dataToShardsAllocationQueryService =
        std::make_unique<DataToShardsAllocationQueryServiceMock>();

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        DocumentSource::GetNextResult::makeAdvancedControlDocument(
            Document::fromBsonWithMetaData(event))};

    auto source = MockWithUndoStage::createForTest(inputDocs, getExpCtx());
    auto params =
        buildParametersForTest(getExpCtx(),
                               V2StageTestHelpers::kDefaultMinAllocationToShardsPollPeriodSecs,
                               changeStreamReaderBuilder.get(),
                               dataToShardsAllocationQueryService.get(),
                               source);

    auto docSource = make_intrusive<V2Stage>(getExpCtx(), params);
    exec::agg::MockStage::setSource_forTest(docSource, source.get());

    docSource->setState_forTest(V2Stage::State::kFetchingNormalGettingChangeEvent,
                                /*validateStateTransition=*/false);

    auto result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->isAdvancedControlDocument());
    ASSERT_EQ(result->getDocument().metadata().getChangeStreamControlEventType(),
              DocumentMetadataFields::ChangeStreamControlEventType::kAccounting);
    ASSERT_EQ(V2Stage::State::kFetchingNormalGettingChangeEvent, docSource->getState_forTest());
}

// An accounting control event passes through the degraded state unchanged too.
TEST_F(DSV2StateFetchingNormalAndDegradedTest,
       StateFetchingDegradedGettingChangeEventAccountingControlEventPassesThrough) {
    const Timestamp ts = Timestamp(23, 0);
    const Timestamp segmentEndTimestamp = Timestamp(23, 99);
    getExpCtx()->setChangeStreamSpec(
        buildChangeStreamSpec(ts, ChangeStreamReadMode::kIgnoreRemovedShards));

    const BSONObj event = BSON(
        "operationType" << "endOfTransaction" << "_id" << buildHighWaterMarkToken(Timestamp(23, 1))
                        << "$sortKey" << BSON_ARRAY(buildHighWaterMarkToken(Timestamp(23, 1)))
                        << Document::metaFieldChangeStreamControlEvent << "accounting");

    auto changeStreamReaderBuilder = std::make_shared<ChangeStreamReaderBuilderMock>();
    auto dataToShardsAllocationQueryService =
        std::make_unique<DataToShardsAllocationQueryServiceMock>();

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        DocumentSource::GetNextResult::makeAdvancedControlDocument(
            Document::fromBsonWithMetaData(event))};

    auto source = MockWithUndoStage::createForTest(inputDocs, getExpCtx());
    auto params =
        buildParametersForTest(getExpCtx(),
                               V2StageTestHelpers::kDefaultMinAllocationToShardsPollPeriodSecs,
                               changeStreamReaderBuilder.get(),
                               dataToShardsAllocationQueryService.get(),
                               source);

    auto docSource = make_intrusive<V2Stage>(getExpCtx(), params);
    exec::agg::MockStage::setSource_forTest(docSource, source.get());
    docSource->setState_forTest(V2Stage::State::kFetchingDegradedGettingChangeEvent,
                                /*validateStateTransition=*/false);
    docSource->setSegmentStartTimestamp_forTest(ts);
    docSource->setSegmentEndTimestamp_forTest(segmentEndTimestamp);

    auto result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->isAdvancedControlDocument());
    ASSERT_EQ(result->getDocument().metadata().getChangeStreamControlEventType(),
              DocumentMetadataFields::ChangeStreamControlEventType::kAccounting);
    ASSERT_EQ(V2Stage::State::kFetchingDegradedGettingChangeEvent, docSource->getState_forTest());
}

// Tests state machine for input state kFetching for a control event, when we try to open a new
// cursor on a shard and this fails with 'ShardNotFound' exceptions. The state then transitions into
// degraded mode.
TEST_F(
    DSV2StateFetchingNormalAndDegradedTest,
    StateFetchingNormalGettingChangeEventControlEventOpenCursorFailsWithShardNotFoundTransitionToDegradedFetching) {
    getExpCtx()->setChangeStreamSpec(
        buildChangeStreamSpec(Timestamp(23, 0), ChangeStreamReadMode::kIgnoreRemovedShards));

    const BSONObj event =
        BSON("operationType" << "test" << "foo" << "bar" << "_id"
                             << buildHighWaterMarkToken(Timestamp(23, 1)) << "$sortKey"
                             << BSON_ARRAY(buildHighWaterMarkToken(Timestamp(23, 1)))
                             << Document::metaFieldChangeStreamControlEvent << 1);

    // Prepare ShardTargeterMock responses.
    std::vector<ChangeStreamShardTargeterMock::Response> shardTargeterResponses;
    shardTargeterResponses.emplace_back(
        Document{event},
        ShardTargeterDecision::kContinue,
        boost::optional<Timestamp>{},
        [](ChangeStreamShardTargeterMock::TimestampOrDocument tsOrDoc,
           ChangeStreamReaderContext& readerContext) {
            readerContext.openCursorsOnDataShards(
                V2Stage::extractTimestampFromDocument(std::get<Document>(tsOrDoc)),
                stdx::unordered_set<ShardId>{{"shardA"}});
        });
    shardTargeterResponses.emplace_back(
        Timestamp(23, 2), ShardTargeterDecision::kContinue, boost::none);

    auto changeStreamReaderBuilder = std::make_shared<ChangeStreamReaderBuilderMock>(
        [=](OperationContext* opCtx, const ChangeStream& changeStream) {
            auto shardTargeter = std::make_unique<ChangeStreamShardTargeterMock>();
            shardTargeter->bufferResponses(shardTargeterResponses);
            return shardTargeter;
        });
    auto dataToShardsAllocationQueryService =
        std::make_unique<DataToShardsAllocationQueryServiceMock>();

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        DocumentSource::GetNextResult::makeAdvancedControlDocument(
            Document::fromBsonWithMetaData(event))};

    auto source = MockWithUndoStage::createForTest(inputDocs, getExpCtx());

    auto params =
        buildParametersForTest(getExpCtx(),
                               V2StageTestHelpers::kDefaultMinAllocationToShardsPollPeriodSecs,
                               changeStreamReaderBuilder.get(),
                               dataToShardsAllocationQueryService.get(),
                               source);

    auto docSource = make_intrusive<V2Stage>(getExpCtx(), params);
    exec::agg::MockStage::setSource_forTest(docSource, source.get());
    docSource->setState_forTest(V2Stage::State::kFetchingNormalGettingChangeEvent,
                                /*validateStateTransition=*/false);

    // Before executing the stage, fake that there is already another data-shard cursor open.
    getCursorManagerMock(params)->openCursorsOnDataShards(
        getExpCtx(), getOpCtx(), Timestamp(23, 0), {ShardId{"shardB"}});

    // Enable 'ShardNotFound' exceptions, so opening the next cursor will throw. This makes the
    // stage go into degraded fetching mode.
    getCursorManagerMock(params)->setThrowShardNotFoundExceptions(1);

    auto result = docSource->runGetNextStateMachine_forTest();
    ASSERT_FALSE(result.has_value());

    ASSERT_EQ(V2Stage::State::kFetchingDegradedGettingChangeEvent, docSource->getState_forTest());
    ASSERT_EQ(Timestamp(23, 2), *docSource->getSegmentEndTimestamp_forTest());

    // Undo mode must have been turned on when entering the degraded fetching state.
    ASSERT_TRUE(*getCursorManagerMock(params)->getUndoNextMode());

    // Only promises before the segment end may advance the client-visible high water mark while
    // reading a bounded segment, as a promise could point beyond the segment end.
    ASSERT_TRUE(getCursorManagerMock(params)->promisedSortKeyHighWaterMarkUpperBoundWasSet());
    ASSERT_EQ(boost::optional<Timestamp>(Timestamp(23, 2)),
              getCursorManagerMock(params)->getPromisedSortKeyHighWaterMarkUpperBound());

    // Calling the state machine will start a new segment.
    getCursorManagerMock(params)->setTimestampForCurrentHighWaterMark(Timestamp(23, 3));

    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_FALSE(result.has_value());
    ASSERT_EQ(V2Stage::State::kFetchingStartingChangeStreamSegment, docSource->getState_forTest());
    ASSERT_EQ(Timestamp(23, 2), *docSource->getSegmentStartTimestamp_forTest());
    ASSERT_EQ(boost::optional<Timestamp>(), docSource->getSegmentEndTimestamp_forTest());

    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_FALSE(result.has_value());
    ASSERT_EQ(V2Stage::State::kFetchingNormalGettingChangeEvent, docSource->getState_forTest());

    // Entering an unbounded segment must allow all promised sort keys to advance the client-visible
    // high water mark again.
    ASSERT_TRUE(getCursorManagerMock(params)->promisedSortKeyHighWaterMarkUpperBoundWasSet());
    ASSERT_FALSE(
        getCursorManagerMock(params)->getPromisedSortKeyHighWaterMarkUpperBound().has_value());

    const stdx::unordered_set<ShardId> expectedShardCursors = {ShardId("shardB")};
    ASSERT_FALSE(params->cursorManager->isCursorOnConfigServerOpen());
    ASSERT_EQ(expectedShardCursors, params->cursorManager->getCurrentlyTargetedDataShards());

    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->isEOF());
    ASSERT_EQ(V2Stage::State::kFetchingNormalGettingChangeEvent, docSource->getState_forTest());
    ASSERT_EQ(Timestamp(23, 2), *docSource->getSegmentStartTimestamp_forTest());
    ASSERT_EQ(boost::optional<Timestamp>(), docSource->getSegmentEndTimestamp_forTest());
}

// Tests state machine for input state kFetching for a control event, when we try to open a new
// cursor on a shard and this fails with 'ShardNotFound' exceptions. When there are no other data
// shard cursors open, the state transitions to starting a new segment.
TEST_F(
    DSV2StateFetchingNormalAndDegradedTest,
    StateFetchingNormalGettingChangeEventControlEventOpenCursorFailsWithShardNotFoundStartNewSegment) {
    getExpCtx()->setChangeStreamSpec(
        buildChangeStreamSpec(Timestamp(23, 0), ChangeStreamReadMode::kIgnoreRemovedShards));

    const BSONObj event =
        BSON("operationType" << "test" << "foo" << "bar" << "_id"
                             << buildHighWaterMarkToken(Timestamp(23, 1)) << "$sortKey"
                             << BSON_ARRAY(buildHighWaterMarkToken(Timestamp(23, 1)))
                             << Document::metaFieldChangeStreamControlEvent << 1);

    // Prepare ShardTargeterMock responses.
    std::vector<ChangeStreamShardTargeterMock::Response> shardTargeterResponses;
    shardTargeterResponses.emplace_back(
        Document{event},
        ShardTargeterDecision::kContinue,
        boost::optional<Timestamp>{},
        [](ChangeStreamShardTargeterMock::TimestampOrDocument tsOrDoc,
           ChangeStreamReaderContext& readerContext) {
            readerContext.closeCursorOnConfigServer();
            readerContext.openCursorsOnDataShards(
                V2Stage::extractTimestampFromDocument(std::get<Document>(tsOrDoc)),
                stdx::unordered_set<ShardId>{{"shardA"}});
        });

    auto changeStreamReaderBuilder = std::make_shared<ChangeStreamReaderBuilderMock>(
        [=](OperationContext* opCtx, const ChangeStream& changeStream) {
            auto shardTargeter = std::make_unique<ChangeStreamShardTargeterMock>();
            shardTargeter->bufferResponses(shardTargeterResponses);
            return shardTargeter;
        });
    auto dataToShardsAllocationQueryService =
        std::make_unique<DataToShardsAllocationQueryServiceMock>();

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        DocumentSource::GetNextResult::makeAdvancedControlDocument(
            Document::fromBsonWithMetaData(event))};

    auto source = MockWithUndoStage::createForTest(inputDocs, getExpCtx());

    auto params =
        buildParametersForTest(getExpCtx(),
                               V2StageTestHelpers::kDefaultMinAllocationToShardsPollPeriodSecs,
                               changeStreamReaderBuilder.get(),
                               dataToShardsAllocationQueryService.get(),
                               source);

    // Before executing the stage, fake that there is already a cursor open for the config server.
    getCursorManagerMock(params)->openCursorOnConfigServer(
        getExpCtx(), getOpCtx(), Timestamp(23, 0), /*opensDataShardsInSameBatch=*/false);

    auto docSource = make_intrusive<V2Stage>(getExpCtx(), params);
    exec::agg::MockStage::setSource_forTest(docSource, source.get());
    docSource->setState_forTest(V2Stage::State::kFetchingNormalGettingChangeEvent,
                                /*validateStateTransition=*/false);

    // Enable 'ShardNotFound' exceptions, so opening the next cursor will throw. This makes the
    // stage start a new segment.
    getCursorManagerMock(params)->setThrowShardNotFoundExceptions(1);

    auto result = docSource->runGetNextStateMachine_forTest();
    ASSERT_FALSE(result.has_value());

    // We must have transitioned to starting a new segment.
    ASSERT_EQ(V2Stage::State::kFetchingStartingChangeStreamSegment, docSource->getState_forTest());
    ASSERT_EQ(Timestamp(23, 1), *docSource->getSegmentStartTimestamp_forTest());
    ASSERT_EQ(boost::optional<Timestamp>(), docSource->getSegmentEndTimestamp_forTest());

    // The cursor on the config server should have been closed, the new data shard cursor should not
    // have been opened.
    ASSERT_FALSE(params->cursorManager->isCursorOnConfigServerOpen());
    ASSERT_TRUE(params->cursorManager->getCurrentlyTargetedDataShards().empty());
}

// Tests state machine for input state kFetchingNormalGettingChangeEvent and the shard targeter
// returning 'kSwitchToV1'.
TEST_F(DSV2StateFetchingNormalAndDegradedTest,
       StateFetchingNormalGettingChangeEventShardTargeterReturnsDowngrading) {
    const Timestamp ts = Timestamp(23, 0);
    const Timestamp segmentEndTimestamp = Timestamp(23, 99);

    getExpCtx()->setChangeStreamSpec(
        buildChangeStreamSpec(ts, ChangeStreamReadMode::kIgnoreRemovedShards));

    const BSONObj event =
        BSON("operationType" << "test1" << "foo" << "bar" << "clusterTime" << Timestamp(23, 2));

    MutableDocument docBuilder(Document::fromBsonWithMetaData(event));
    docBuilder.metadata().setChangeStreamControlEvent(
        DocumentMetadataFields::ChangeStreamControlEventType::kTopology);
    Document doc = docBuilder.freeze();

    // Prepare ShardTargeterMock responses.
    std::vector<ChangeStreamShardTargeterMock::Response> shardTargeterResponses;
    shardTargeterResponses.emplace_back(doc,
                                        ShardTargeterDecision::kSwitchToV1,
                                        boost::optional<Timestamp>{},
                                        V2StageTestHelpers::kEmptyShardTargeterCallback);

    auto changeStreamReaderBuilder = std::make_shared<ChangeStreamReaderBuilderMock>(
        [=](OperationContext* opCtx, const ChangeStream& changeStream) {
            auto shardTargeter = std::make_unique<ChangeStreamShardTargeterMock>();
            shardTargeter->bufferResponses(shardTargeterResponses);
            return shardTargeter;
        });
    auto dataToShardsAllocationQueryService =
        std::make_unique<DataToShardsAllocationQueryServiceMock>();

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        DocumentSource::GetNextResult::makeAdvancedControlDocument(std::move(doc))};

    auto source = MockWithUndoStage::createForTest(inputDocs, getExpCtx());

    auto params =
        buildParametersForTest(getExpCtx(),
                               V2StageTestHelpers::kDefaultMinAllocationToShardsPollPeriodSecs,
                               changeStreamReaderBuilder.get(),
                               dataToShardsAllocationQueryService.get(),
                               source);

    auto docSource = make_intrusive<V2Stage>(getExpCtx(), params);
    exec::agg::MockStage::setSource_forTest(docSource, source.get());

    docSource->setState_forTest(V2Stage::State::kFetchingNormalGettingChangeEvent,
                                /*validateStateTransition=*/false);

    auto result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->isEOF());
    ASSERT_EQ(V2Stage::State::kDowngrading, docSource->getState_forTest());

    ASSERT_THROWS_CODE(docSource->runGetNextStateMachine_forTest(),
                       AssertionException,
                       ErrorCodes::RetryChangeStream);
    ASSERT_EQ(V2Stage::State::kFinal, docSource->getState_forTest());

    // Calling 'getNext()' again should return the same error.
    ASSERT_THROWS_CODE(docSource->getNext(), AssertionException, ErrorCodes::RetryChangeStream);
}

// Tests state machine for input state kFetchingDegradedGettingChangeEvent for non-control events.
TEST_F(DSV2StateFetchingNormalAndDegradedTest,
       StateFetchingDegradedGettingChangeEventNonControlEvents) {
    // The change stream segments in this test are [ts(23, 0), ts(42, 1)) and [ts(42, 1), inf).
    const Timestamp ts = Timestamp(23, 0);
    const Timestamp segmentEndTimestamp = Timestamp(42, 1);

    getExpCtx()->setChangeStreamSpec(
        buildChangeStreamSpec(ts, ChangeStreamReadMode::kIgnoreRemovedShards));

    // Prepare ShardTargeterMock responses.
    std::vector<ChangeStreamShardTargeterMock::Response> shardTargeterResponses;
    shardTargeterResponses.emplace_back(segmentEndTimestamp,
                                        ShardTargeterDecision::kContinue,
                                        boost::optional<Timestamp>{},
                                        V2StageTestHelpers::kEmptyShardTargeterCallback);

    auto changeStreamReaderBuilder = std::make_shared<ChangeStreamReaderBuilderMock>(
        [=](OperationContext* opCtx, const ChangeStream& changeStream) {
            auto shardTargeter = std::make_unique<ChangeStreamShardTargeterMock>();
            shardTargeter->bufferResponses(shardTargeterResponses);
            return shardTargeter;
        });
    auto dataToShardsAllocationQueryService =
        std::make_unique<DataToShardsAllocationQueryServiceMock>();

    // Test that the stage returns all inputs as they are.
    const BSONObj doc1 =
        BSON("operationType" << "test1" << "foo" << "bar" << "_id"
                             << buildHighWaterMarkToken(Timestamp(23, 1)) << "$sortKey"
                             << BSON_ARRAY(buildHighWaterMarkToken(Timestamp(23, 1))));
    const BSONObj doc2 =
        BSON("operationType" << "test2" << "test" << "value" << "_id"
                             << buildHighWaterMarkToken(Timestamp(42, 1)) << "$sortKey"
                             << BSON_ARRAY(buildHighWaterMarkToken(Timestamp(42, 1))));
    const BSONObj doc3 =
        BSON("operationType" << "test3" << "test" << "value" << "_id"
                             << buildHighWaterMarkToken(Timestamp(43, 1)) << "$sortKey"
                             << BSON_ARRAY(buildHighWaterMarkToken(Timestamp(43, 1))));

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        DocumentSource::GetNextResult::makePauseExecution(),
        Document::fromBsonWithMetaData(doc1),
        DocumentSource::GetNextResult::makePauseExecution(),
        Document::fromBsonWithMetaData(doc2),
        Document::fromBsonWithMetaData(doc3),
        DocumentSource::GetNextResult::makeEOF(),
    };

    auto source = MockWithUndoStage::createForTest(inputDocs, getExpCtx());

    auto params =
        buildParametersForTest(getExpCtx(),
                               V2StageTestHelpers::kDefaultMinAllocationToShardsPollPeriodSecs,
                               changeStreamReaderBuilder.get(),
                               dataToShardsAllocationQueryService.get(),
                               source);

    auto docSource = make_intrusive<V2Stage>(getExpCtx(), params);
    exec::agg::MockStage::setSource_forTest(docSource, source.get());

    docSource->setState_forTest(V2Stage::State::kFetchingDegradedGettingChangeEvent,
                                /*validateStateTransition=*/false);
    docSource->setSegmentStartTimestamp_forTest(ts);
    docSource->setSegmentEndTimestamp_forTest(segmentEndTimestamp);
    getCursorManagerMock(params)->setPromisedSortKeyHighWaterMarkUpperBound(segmentEndTimestamp);

    // Check return value 1 (pause).
    getCursorManagerMock(params)->setTimestampForCurrentHighWaterMark(Timestamp(23, 1));
    auto result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->isPaused());
    ASSERT_EQ(V2Stage::State::kFetchingDegradedGettingChangeEvent, docSource->getState_forTest());
    ASSERT_EQ(ts, *docSource->getSegmentStartTimestamp_forTest());
    ASSERT_EQ(segmentEndTimestamp, *docSource->getSegmentEndTimestamp_forTest());

    // Check return value 2 (doc1).
    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->isAdvanced());
    ASSERT_BSONOBJ_EQ(Document::fromBsonWithMetaData(doc1).toBson(),
                      result->getDocument().toBson());
    ASSERT_EQ(V2Stage::State::kFetchingDegradedGettingChangeEvent, docSource->getState_forTest());
    ASSERT_EQ(ts, *docSource->getSegmentStartTimestamp_forTest());
    ASSERT_EQ(segmentEndTimestamp, *docSource->getSegmentEndTimestamp_forTest());

    // Check return value 3 (pause).
    getCursorManagerMock(params)->setTimestampForCurrentHighWaterMark(Timestamp(23, 2));
    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->isPaused());
    ASSERT_EQ(V2Stage::State::kFetchingDegradedGettingChangeEvent, docSource->getState_forTest());
    ASSERT_EQ(ts, *docSource->getSegmentStartTimestamp_forTest());
    ASSERT_EQ(segmentEndTimestamp, *docSource->getSegmentEndTimestamp_forTest());

    // Check return value 4 (doc2). This also transitions the state.
    getCursorManagerMock(params)->setTimestampForCurrentHighWaterMark(Timestamp(42, 1));
    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_FALSE(result.has_value());
    ASSERT_EQ(V2Stage::State::kFetchingStartingChangeStreamSegment, docSource->getState_forTest());

    // The bound is only changed when the next segment is started, not when overfetch is undone.
    ASSERT_EQ(boost::optional<Timestamp>(segmentEndTimestamp),
              getCursorManagerMock(params)->getPromisedSortKeyHighWaterMarkUpperBound());

    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_FALSE(result.has_value());
    ASSERT_EQ(V2Stage::State::kFetchingNormalGettingChangeEvent, docSource->getState_forTest());

    // Starting the unbounded segment clears the bound.
    ASSERT_FALSE(getCursorManagerMock(params)->getPromisedSortKeyHighWaterMarkUpperBound());

    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->isAdvanced());
    ASSERT_BSONOBJ_EQ(Document::fromBsonWithMetaData(doc2).toBson(),
                      result->getDocument().toBson());
    ASSERT_EQ(V2Stage::State::kFetchingNormalGettingChangeEvent, docSource->getState_forTest());

    // Segment start timestamp should change here.
    ASSERT_EQ(Timestamp(42, 1), *docSource->getSegmentStartTimestamp_forTest());
    ASSERT_EQ(boost::optional<Timestamp>{}, docSource->getSegmentEndTimestamp_forTest());

    // 'undoNextReady()' should have been called on the 'CursorManager' for this transition.
    ASSERT_TRUE(getCursorManagerMock(params)->undoGetNextCalled());
    ASSERT_EQ(Timestamp(42, 1), *getCursorManagerMock(params)->getRestoredHighWaterMark());

    // Undo mode must have been turned off when exiting the degraded fetching state.
    ASSERT_FALSE(*getCursorManagerMock(params)->getUndoNextMode());

    // Check return value 5 (doc3).
    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_BSONOBJ_EQ(Document::fromBsonWithMetaData(doc3).toBson(),
                      result->getDocument().toBson());
    ASSERT_EQ(V2Stage::State::kFetchingNormalGettingChangeEvent, docSource->getState_forTest());
    ASSERT_EQ(Timestamp(42, 1), *docSource->getSegmentStartTimestamp_forTest());
    ASSERT_EQ(boost::optional<Timestamp>{}, docSource->getSegmentEndTimestamp_forTest());

    // Check return value 6 (eof).
    getCursorManagerMock(params)->setTimestampForCurrentHighWaterMark(Timestamp(43, 2));
    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->isEOF());
    ASSERT_EQ(V2Stage::State::kFetchingNormalGettingChangeEvent, docSource->getState_forTest());
    ASSERT_EQ(Timestamp(42, 1), *docSource->getSegmentStartTimestamp_forTest());
    ASSERT_EQ(boost::optional<Timestamp>{}, docSource->getSegmentEndTimestamp_forTest());
}

// Tests state machine for input state kFetchingDegradedGettingChangeEvent for Pause and EOF events.
TEST_F(DSV2StateFetchingNormalAndDegradedTest,
       StateFetchingDegradedGettingChangeEventPauseAndEOFEvents) {
    // The change stream segments in this test are [ts(23, 0), ts(23, 1)) and [ts(23, 1), inf).
    const Timestamp ts = Timestamp(23, 0);
    const Timestamp segmentEndTimestamp = Timestamp(23, 1);

    getExpCtx()->setChangeStreamSpec(
        buildChangeStreamSpec(ts, ChangeStreamReadMode::kIgnoreRemovedShards));

    // Prepare ShardTargeterMock responses.
    std::vector<ChangeStreamShardTargeterMock::Response> shardTargeterResponses;
    shardTargeterResponses.emplace_back(segmentEndTimestamp,
                                        ShardTargeterDecision::kContinue,
                                        boost::optional<Timestamp>{},
                                        V2StageTestHelpers::kEmptyShardTargeterCallback);

    auto changeStreamReaderBuilder = std::make_shared<ChangeStreamReaderBuilderMock>(
        [=](OperationContext* opCtx, const ChangeStream& changeStream) {
            auto shardTargeter = std::make_unique<ChangeStreamShardTargeterMock>();
            shardTargeter->bufferResponses(shardTargeterResponses);
            return shardTargeter;
        });
    auto dataToShardsAllocationQueryService =
        std::make_unique<DataToShardsAllocationQueryServiceMock>();

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        DocumentSource::GetNextResult::makePauseExecution(),
        DocumentSource::GetNextResult::makeEOF(),
        DocumentSource::GetNextResult::makePauseExecution(),
        DocumentSource::GetNextResult::makeEOF(),
    };

    auto source = MockWithUndoStage::createForTest(inputDocs, getExpCtx());

    auto params =
        buildParametersForTest(getExpCtx(),
                               V2StageTestHelpers::kDefaultMinAllocationToShardsPollPeriodSecs,
                               changeStreamReaderBuilder.get(),
                               dataToShardsAllocationQueryService.get(),
                               source);

    auto docSource = make_intrusive<V2Stage>(getExpCtx(), params);
    exec::agg::MockStage::setSource_forTest(docSource, source.get());

    // Must enable undo mode when entering the degraded fetching mode.
    getCursorManagerMock(params)->enableUndoNextMode();
    docSource->setState_forTest(V2Stage::State::kFetchingDegradedGettingChangeEvent,
                                /*validateStateTransition=*/false);
    docSource->setSegmentStartTimestamp_forTest(ts);
    docSource->setSegmentEndTimestamp_forTest(segmentEndTimestamp);

    getCursorManagerMock(params)->setTimestampForCurrentHighWaterMark(Timestamp(23, 0));

    // Check return value 1 (pause).
    auto result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->isPaused());
    ASSERT_EQ(V2Stage::State::kFetchingDegradedGettingChangeEvent, docSource->getState_forTest());

    // Undo mode must have been turned on while still in the degraded fetching state.
    ASSERT_TRUE(*getCursorManagerMock(params)->getUndoNextMode());

    ASSERT_EQ(ts, *docSource->getSegmentStartTimestamp_forTest());
    ASSERT_EQ(segmentEndTimestamp, docSource->getSegmentEndTimestamp_forTest());

    // 'undoNextReady()' should not have been called on the 'CursorManager' for pause events.
    ASSERT_FALSE(getCursorManagerMock(params)->undoGetNextCalled());

    // Check return value 2 (EOF).
    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->isEOF());
    ASSERT_EQ(V2Stage::State::kFetchingDegradedGettingChangeEvent, docSource->getState_forTest());

    // Undo mode must have been turned on while still in the degraded fetching state.
    ASSERT_TRUE(*getCursorManagerMock(params)->getUndoNextMode());

    ASSERT_EQ(ts, *docSource->getSegmentStartTimestamp_forTest());
    ASSERT_EQ(segmentEndTimestamp, docSource->getSegmentEndTimestamp_forTest());

    // 'undoNextReady()' should not have been called on the 'CursorManager' for EOF events.
    ASSERT_FALSE(getCursorManagerMock(params)->undoGetNextCalled());

    // Move high water mark forward.
    getCursorManagerMock(params)->setTimestampForCurrentHighWaterMark(Timestamp(23, 1));

    // Consume pause event (it is not undone).
    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_FALSE(result.has_value());
    ASSERT_EQ(V2Stage::State::kFetchingStartingChangeStreamSegment, docSource->getState_forTest());

    // Segment start timestamp should change here.
    ASSERT_EQ(Timestamp(23, 1), *docSource->getSegmentStartTimestamp_forTest());
    ASSERT_EQ(boost::optional<Timestamp>(), docSource->getSegmentEndTimestamp_forTest());

    // 'undoNextReady()' should not have been called.
    ASSERT_FALSE(getCursorManagerMock(params)->undoGetNextCalled());
    ASSERT_EQ(Timestamp(23, 1), getCursorManagerMock(params)->getRestoredHighWaterMark());

    // Undo mode must have been turned off when exiting the degraded fetching state.
    ASSERT_FALSE(*getCursorManagerMock(params)->getUndoNextMode());

    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_FALSE(result.has_value());
    ASSERT_EQ(V2Stage::State::kFetchingNormalGettingChangeEvent, docSource->getState_forTest());
    ASSERT_EQ(Timestamp(23, 1), *docSource->getSegmentStartTimestamp_forTest());
    ASSERT_EQ(boost::optional<Timestamp>{}, docSource->getSegmentEndTimestamp_forTest());

    // Check return value 4 (EOF).
    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->isEOF());
    ASSERT_EQ(V2Stage::State::kFetchingNormalGettingChangeEvent, docSource->getState_forTest());
    ASSERT_EQ(Timestamp(23, 1), *docSource->getSegmentStartTimestamp_forTest());
    ASSERT_EQ(boost::optional<Timestamp>{}, docSource->getSegmentEndTimestamp_forTest());

    // No more results.
    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->isEOF());
    ASSERT_EQ(V2Stage::State::kFetchingNormalGettingChangeEvent, docSource->getState_forTest());
}

// Tests state machine for input state kFetchingDegradedGettingChangeEvent for control events.
TEST_F(DSV2StateFetchingNormalAndDegradedTest,
       StateFetchingDegradedGettingChangeEventControlEvent) {
    // The change stream segments in this test are [ts(23, 0), ts(23, 99)) and [ts(23, 99), inf).
    const Timestamp ts = Timestamp(23, 0);
    const Timestamp segmentEndTimestamp = Timestamp(23, 99);

    getExpCtx()->setChangeStreamSpec(
        buildChangeStreamSpec(ts, ChangeStreamReadMode::kIgnoreRemovedShards));

    const BSONObj event1 =
        BSON("operationType" << "test1" << "foo" << "bar" << "_id"
                             << buildHighWaterMarkToken(Timestamp(23, 2)) << "$sortKey"
                             << BSON_ARRAY(buildHighWaterMarkToken(Timestamp(23, 2))));
    const BSONObj event2 =
        BSON("operationType" << "test2" << "foo" << "bar" << "_id"
                             << buildHighWaterMarkToken(Timestamp(24, 0)) << "$sortKey"
                             << BSON_ARRAY(buildHighWaterMarkToken(Timestamp(24, 0))));

    MutableDocument docBuilder(Document::fromBsonWithMetaData(event1));
    docBuilder.metadata().setChangeStreamControlEvent(
        DocumentMetadataFields::ChangeStreamControlEventType::kTopology);
    Document doc1 = docBuilder.freeze();

    docBuilder.reset(Document::fromBsonWithMetaData(event2));
    docBuilder.metadata().setChangeStreamControlEvent(
        DocumentMetadataFields::ChangeStreamControlEventType::kTopology);
    Document doc2 = docBuilder.freeze();

    // Prepare ShardTargeterMock responses.
    std::vector<ChangeStreamShardTargeterMock::Response> shardTargeterResponses;
    shardTargeterResponses.emplace_back(doc1,
                                        ShardTargeterDecision::kContinue,
                                        boost::optional<Timestamp>{},
                                        V2StageTestHelpers::kEmptyShardTargeterCallback);
    shardTargeterResponses.emplace_back(Timestamp(23, 99),
                                        ShardTargeterDecision::kContinue,
                                        boost::optional<Timestamp>{},
                                        V2StageTestHelpers::kEmptyShardTargeterCallback);
    shardTargeterResponses.emplace_back(doc2,
                                        ShardTargeterDecision::kContinue,
                                        boost::optional<Timestamp>{},
                                        V2StageTestHelpers::kEmptyShardTargeterCallback);

    auto changeStreamReaderBuilder = std::make_shared<ChangeStreamReaderBuilderMock>(
        [=](OperationContext* opCtx, const ChangeStream& changeStream) {
            auto shardTargeter = std::make_unique<ChangeStreamShardTargeterMock>();
            shardTargeter->bufferResponses(shardTargeterResponses);
            return shardTargeter;
        });
    auto dataToShardsAllocationQueryService =
        std::make_unique<DataToShardsAllocationQueryServiceMock>();

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        DocumentSource::GetNextResult::makeAdvancedControlDocument(std::move(doc1)),
        DocumentSource::GetNextResult::makeAdvancedControlDocument(std::move(doc2)),
        DocumentSource::GetNextResult::makeEOF()};

    auto source = MockWithUndoStage::createForTest(inputDocs, getExpCtx());
    auto params =
        buildParametersForTest(getExpCtx(),
                               V2StageTestHelpers::kDefaultMinAllocationToShardsPollPeriodSecs,
                               changeStreamReaderBuilder.get(),
                               dataToShardsAllocationQueryService.get(),
                               source);

    auto docSource = make_intrusive<V2Stage>(getExpCtx(), params);
    exec::agg::MockStage::setSource_forTest(docSource, source.get());

    docSource->setState_forTest(V2Stage::State::kFetchingDegradedGettingChangeEvent,
                                /*validateStateTransition=*/false);
    docSource->setSegmentStartTimestamp_forTest(ts);
    docSource->setSegmentEndTimestamp_forTest(segmentEndTimestamp);

    auto result = docSource->runGetNextStateMachine_forTest();
    ASSERT_FALSE(result.has_value());
    ASSERT_EQ(V2Stage::State::kFetchingDegradedGettingChangeEvent, docSource->getState_forTest());
    ASSERT_EQ(ts, *docSource->getSegmentStartTimestamp_forTest());
    ASSERT_EQ(segmentEndTimestamp, *docSource->getSegmentEndTimestamp_forTest());

    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_FALSE(result.has_value());
    ASSERT_EQ(V2Stage::State::kFetchingStartingChangeStreamSegment, docSource->getState_forTest());
    ASSERT_EQ(Timestamp(23, 99), *docSource->getSegmentStartTimestamp_forTest());
    ASSERT_EQ(boost::optional<Timestamp>{}, docSource->getSegmentEndTimestamp_forTest());

    // 'undoNextReady()' should have been called on the 'CursorManager' for this transition.
    ASSERT_TRUE(getCursorManagerMock(params)->undoGetNextCalled());
    ASSERT_EQ(Timestamp(23, 99), *getCursorManagerMock(params)->getRestoredHighWaterMark());

    // Undo mode must have been turned off when exiting the degraded fetching state.
    ASSERT_FALSE(*getCursorManagerMock(params)->getUndoNextMode());

    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_FALSE(result.has_value());
    ASSERT_EQ(V2Stage::State::kFetchingNormalGettingChangeEvent, docSource->getState_forTest());
    ASSERT_EQ(Timestamp(23, 99), *docSource->getSegmentStartTimestamp_forTest());
    ASSERT_EQ(boost::optional<Timestamp>{}, docSource->getSegmentEndTimestamp_forTest());

    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_EQ(V2Stage::State::kFetchingNormalGettingChangeEvent, docSource->getState_forTest());
    ASSERT_FALSE(result.has_value());

    result = docSource->runGetNextStateMachine_forTest();
    ASSERT_EQ(V2Stage::State::kFetchingNormalGettingChangeEvent, docSource->getState_forTest());
    ASSERT_TRUE(result.has_value());
    ASSERT_TRUE(result->isEOF());
}

// Tests state machine for input state kFetchingDegradedGettingChangeEvent and the shard targeter
// returning 'kSwitchToV1', which it shouldn't.
DEATH_TEST_REGEX_F(DSV2StateFetchingNormalAndDegradedTestDeathTest,
                   StateFetchingDegradedGettingChangeEventShardTargeterReturnsDowngrading,
                   "Tripwire assertion.*10922904") {
    const Timestamp ts = Timestamp(23, 0);
    const Timestamp segmentEndTimestamp = Timestamp(23, 99);

    getExpCtx()->setChangeStreamSpec(
        buildChangeStreamSpec(ts, ChangeStreamReadMode::kIgnoreRemovedShards));

    const BSONObj event =
        BSON("operationType" << "test1" << "foo" << "bar" << "_id"
                             << buildHighWaterMarkToken(Timestamp(23, 2)) << "$sortKey"
                             << BSON_ARRAY(buildHighWaterMarkToken(Timestamp(23, 2))));

    MutableDocument docBuilder(Document::fromBsonWithMetaData(event));
    docBuilder.metadata().setChangeStreamControlEvent(
        DocumentMetadataFields::ChangeStreamControlEventType::kTopology);
    Document doc = docBuilder.freeze();

    // Prepare ShardTargeterMock responses.
    std::vector<ChangeStreamShardTargeterMock::Response> shardTargeterResponses;
    shardTargeterResponses.emplace_back(doc,
                                        ShardTargeterDecision::kSwitchToV1,
                                        boost::optional<Timestamp>{},
                                        V2StageTestHelpers::kEmptyShardTargeterCallback);

    auto changeStreamReaderBuilder = std::make_shared<ChangeStreamReaderBuilderMock>(
        [=](OperationContext* opCtx, const ChangeStream& changeStream) {
            auto shardTargeter = std::make_unique<ChangeStreamShardTargeterMock>();
            shardTargeter->bufferResponses(shardTargeterResponses);
            return shardTargeter;
        });
    auto dataToShardsAllocationQueryService =
        std::make_unique<DataToShardsAllocationQueryServiceMock>();

    std::deque<DocumentSource::GetNextResult> inputDocs = {
        DocumentSource::GetNextResult::makeAdvancedControlDocument(std::move(doc))};

    auto source = MockWithUndoStage::createForTest(inputDocs, getExpCtx());

    auto params =
        buildParametersForTest(getExpCtx(),
                               V2StageTestHelpers::kDefaultMinAllocationToShardsPollPeriodSecs,
                               changeStreamReaderBuilder.get(),
                               dataToShardsAllocationQueryService.get(),
                               source);

    auto docSource = make_intrusive<V2Stage>(getExpCtx(), params);
    exec::agg::MockStage::setSource_forTest(docSource, source.get());

    docSource->setState_forTest(V2Stage::State::kFetchingDegradedGettingChangeEvent,
                                /*validateStateTransition=*/false);
    docSource->setSegmentStartTimestamp_forTest(ts);
    docSource->setSegmentEndTimestamp_forTest(segmentEndTimestamp);

    ASSERT_THROWS_CODE(docSource->runGetNextStateMachine_forTest(), AssertionException, 10922904);
}

// The eviction progress is the client-visible high water mark, not the internal one: the internal
// mark can run ahead on shard promises in a bounded segment and is rewound at segment boundaries.
TEST_F(DSV2StateFetchingNormalAndDegradedTest, EvictionProgressFollowsClientHighWaterMark) {
    getExpCtx()->setChangeStreamSpec(
        buildChangeStreamSpec(Timestamp(23, 0), ChangeStreamReadMode::kIgnoreRemovedShards));
    auto changeStreamReaderBuilder = std::make_shared<ChangeStreamReaderBuilderMock>();
    auto dataToShardsAllocationQueryService =
        std::make_unique<DataToShardsAllocationQueryServiceMock>();
    auto params =
        buildParametersForTest(getExpCtx(),
                               V2StageTestHelpers::kDefaultMinAllocationToShardsPollPeriodSecs,
                               changeStreamReaderBuilder.get(),
                               dataToShardsAllocationQueryService.get());
    auto docSource = make_intrusive<V2Stage>(getExpCtx(), params);

    // No client high water mark yet: no progress.
    ASSERT_TRUE(docSource->getEvictionProgress().isNull());

    // The internal mark is far ahead, e.g. from promises; it must not be used.
    getCursorManagerMock(params)->setTimestampForCurrentHighWaterMark(Timestamp(500, 0));
    getCursorManagerMock(params)->setTimestampForClientHighWaterMark(Timestamp(30, 1));
    ASSERT_EQ(Timestamp(30, 1), docSource->getEvictionProgress());

    // The client mark only moves forward, and so does the progress.
    getCursorManagerMock(params)->setTimestampForClientHighWaterMark(Timestamp(31, 0));
    ASSERT_EQ(Timestamp(31, 0), docSource->getEvictionProgress());
}

// While a bounded segment is active, the progress never reaches the segment end.
TEST_F(DSV2StateFetchingNormalAndDegradedTest, EvictionProgressIsClampedBelowSegmentEnd) {
    getExpCtx()->setChangeStreamSpec(
        buildChangeStreamSpec(Timestamp(23, 0), ChangeStreamReadMode::kIgnoreRemovedShards));
    auto changeStreamReaderBuilder = std::make_shared<ChangeStreamReaderBuilderMock>();
    auto dataToShardsAllocationQueryService =
        std::make_unique<DataToShardsAllocationQueryServiceMock>();
    auto params =
        buildParametersForTest(getExpCtx(),
                               V2StageTestHelpers::kDefaultMinAllocationToShardsPollPeriodSecs,
                               changeStreamReaderBuilder.get(),
                               dataToShardsAllocationQueryService.get());
    auto docSource = make_intrusive<V2Stage>(getExpCtx(), params);
    docSource->setState_forTest(V2Stage::State::kFetchingDegradedGettingChangeEvent,
                                /*validateStateTransition=*/false);
    docSource->setSegmentStartTimestamp_forTest(Timestamp(23, 0));
    docSource->setSegmentEndTimestamp_forTest(Timestamp(40, 5));

    getCursorManagerMock(params)->setTimestampForClientHighWaterMark(Timestamp(39, 9));
    ASSERT_EQ(Timestamp(39, 9), docSource->getEvictionProgress());

    // Exactly one below the segment end is the highest unclamped value.
    getCursorManagerMock(params)->setTimestampForClientHighWaterMark(Timestamp(40, 4));
    ASSERT_EQ(Timestamp(40, 4), docSource->getEvictionProgress());

    getCursorManagerMock(params)->setTimestampForClientHighWaterMark(Timestamp(40, 5));
    ASSERT_EQ(Timestamp(40, 4), docSource->getEvictionProgress());

    getCursorManagerMock(params)->setTimestampForClientHighWaterMark(Timestamp(90, 0));
    ASSERT_EQ(Timestamp(40, 4), docSource->getEvictionProgress());
}

// Tests state machine for input state kDowngrading. The change stream is expected to fail with an
// error in this case.
TEST_F(DSV2StateFetchingNormalAndDegradedTest, StateDowngrading) {
    getExpCtx()->setChangeStreamSpec(
        buildChangeStreamSpec(Timestamp(23, 0), ChangeStreamReadMode::kStrict));

    auto changeStreamReaderBuilder = std::make_shared<ChangeStreamReaderBuilderMock>(
        [](OperationContext* opCtx, const ChangeStream& changeStream) {
            return std::make_unique<ChangeStreamShardTargeterMock>();
        });
    auto dataToShardsAllocationQueryService =
        std::make_unique<DataToShardsAllocationQueryServiceMock>();

    auto params =
        buildParametersForTest(getExpCtx(),
                               V2StageTestHelpers::kDefaultMinAllocationToShardsPollPeriodSecs,
                               changeStreamReaderBuilder.get(),
                               dataToShardsAllocationQueryService.get());

    auto docSource = make_intrusive<V2Stage>(getExpCtx(), params);
    docSource->setState_forTest(V2Stage::State::kDowngrading, /*validateStateTransition=*/false);

    ASSERT_THROWS_CODE(docSource->runGetNextStateMachine_forTest(),
                       AssertionException,
                       ErrorCodes::RetryChangeStream);
    ASSERT_EQ(V2Stage::State::kFinal, docSource->getState_forTest());

    // Calling 'getNext()' again should return the same error.
    ASSERT_THROWS_CODE(docSource->getNext(), AssertionException, ErrorCodes::RetryChangeStream);
}

TEST_F(DSV2StateFetchingNormalAndDegradedTest, TargetedDataShardsFollowsTheOpenCursors) {
    getExpCtx()->setChangeStreamSpec(
        buildChangeStreamSpec(Timestamp(23, 0), ChangeStreamReadMode::kIgnoreRemovedShards));

    auto changeStreamReaderBuilder = std::make_shared<ChangeStreamReaderBuilderMock>(
        [=](OperationContext*, const ChangeStream&) {
            return std::make_unique<ChangeStreamShardTargeterMock>();
        });
    auto dataToShardsAllocationQueryService =
        std::make_unique<DataToShardsAllocationQueryServiceMock>();
    auto source = MockWithUndoStage::createForTest({}, getExpCtx());
    auto params =
        buildParametersForTest(getExpCtx(),
                               V2StageTestHelpers::kDefaultMinAllocationToShardsPollPeriodSecs,
                               changeStreamReaderBuilder.get(),
                               dataToShardsAllocationQueryService.get(),
                               source);
    auto docSource = make_intrusive<V2Stage>(getExpCtx(), params);

    ASSERT_TRUE(docSource->getTargetedDataShards().empty());

    getCursorManagerMock(params)->openCursorsOnDataShards(
        getExpCtx(), getOpCtx(), Timestamp(23, 0), {ShardId{"shardA"}, ShardId{"shardB"}});
    ASSERT_EQ(docSource->getTargetedDataShards(),
              (stdx::unordered_set<ShardId>{ShardId("shardA"), ShardId("shardB")}));

    getCursorManagerMock(params)->closeCursorsOnDataShards({ShardId{"shardB"}});
    ASSERT_EQ(docSource->getTargetedDataShards(),
              (stdx::unordered_set<ShardId>{ShardId("shardA")}));
}

}  // namespace
}  // namespace mongo

