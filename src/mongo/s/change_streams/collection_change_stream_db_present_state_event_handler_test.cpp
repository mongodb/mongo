// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/s/change_streams/collection_change_stream_db_present_state_event_handler.h"

#include "mongo/db/pipeline/change_stream_reader_context_mock.h"
#include "mongo/db/pipeline/data_to_shards_allocation_query_service_mock.h"
#include "mongo/db/pipeline/historical_placement_fetcher_mock.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/s/change_streams/change_stream_shard_targeter_state_event_handler_mock.h"
#include "mongo/s/change_streams/collection_change_stream_db_absent_state_event_handler.h"
#include "mongo/s/change_streams/control_events.h"
#include "mongo/stdx/unordered_set.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"

namespace mongo {
namespace {

NamespaceString makeTestNss() {
    return NamespaceString::createNamespaceString_forTest("testDb.testColl");
}

template <ChangeStreamReadMode ReadMode>
class CollectionDbPresentStateEventHandlerFixture : public ServiceContextTest {
public:
    void setUp() override {
        ServiceContextTest::setUp();

        _opCtx = makeOperationContext();
        _ctx = std::make_unique<ChangeStreamShardTargeterStateEventHandlingContextMock>(
            std::make_unique<HistoricalPlacementFetcherMock>());
        if constexpr (ReadMode == ChangeStreamReadMode::kStrict) {
            _readerCtx = std::make_unique<ChangeStreamReaderContextMock>(ChangeStream(
                ChangeStreamReadMode::kStrict, ChangeStreamType::kCollection, makeTestNss()));
        } else {
            _readerCtx = std::make_unique<ChangeStreamReaderContextMock>(
                ChangeStream(ChangeStreamReadMode::kIgnoreRemovedShards,
                             ChangeStreamType::kCollection,
                             makeTestNss()));
        }
    }

    OperationContext* opCtx() {
        return _opCtx.get();
    }

    CollectionChangeStreamShardTargeterDbPresentStateEventHandler& handler() {
        return _handler;
    }

    ChangeStreamShardTargeterStateEventHandlingContextMock& ctx() {
        return *_ctx;
    }

    ChangeStreamReaderContextMock& readerCtx() {
        return *_readerCtx;
    }

    HistoricalPlacementFetcherMock& fetcher() {
        return dynamic_cast<HistoricalPlacementFetcherMock&>(_ctx->getHistoricalPlacementFetcher());
    }

    void assertNoCursorOperations() {
        ASSERT_EQ(readerCtx().closeCursorOnConfigServerCount, 0);
        ASSERT_TRUE(readerCtx().closeCursorsOnDataShardsCalls.empty());
        ASSERT_TRUE(readerCtx().openCursorOnConfigServerCalls.empty());
        ASSERT_TRUE(readerCtx().openCursorsOnDataShardsCalls.empty());
    }

private:
    ServiceContext::UniqueOperationContext _opCtx;
    CollectionChangeStreamShardTargeterDbPresentStateEventHandler _handler;
    std::unique_ptr<ChangeStreamShardTargeterStateEventHandlingContextMock> _ctx;
    std::unique_ptr<ChangeStreamReaderContextMock> _readerCtx;
};

using CollectionDbPresentStateEventHandlerStrictModeFixture =
    CollectionDbPresentStateEventHandlerFixture<ChangeStreamReadMode::kStrict>;
using CollectionDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture =
    CollectionDbPresentStateEventHandlerFixture<ChangeStreamReadMode::kIgnoreRemovedShards>;

using CollectionDbPresentStateEventHandlerStrictModeFixtureDeathTest =
    CollectionDbPresentStateEventHandlerStrictModeFixture;
using CollectionDbPresentStateEventHandlerIgnoreRemovedShardsModeFixtureDeathTest =
    CollectionDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture;

// Tests for strict mode.
// ----------------------

DEATH_TEST_REGEX_F(CollectionDbPresentStateEventHandlerStrictModeFixtureDeathTest,
                   Given_DatabaseCreatedControlEvent_When_HandleEventIsCalled_Then_Throws,
                   "Tripwire assertion.*11600503") {
    handler().handleEvent(opCtx(), DatabaseCreatedControlEvent{}, ctx(), readerCtx());
}

TEST_F(
    CollectionDbPresentStateEventHandlerStrictModeFixture,
    Given_MoveChunkControlEventToShardNotYetOpened_When_HandleEventIsCalled_Then_OpensCursorOnToShard) {
    Timestamp clusterTime(101, 3);
    ShardId shardA("shardA");
    ShardId shardB("shardB");
    MoveChunkControlEvent event{
        clusterTime, shardA, shardB, false /* allCollectionChunksMigratedFromDonor */};

    readerCtx().currentlyTargetedShards = {shardA};

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kContinue);

    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls.size(), 1);
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls[0].shardSet,
              stdx::unordered_set<ShardId>{shardB});
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls[0].atClusterTime, clusterTime + 1);
    ASSERT_TRUE(readerCtx().closeCursorsOnDataShardsCalls.empty());
}

TEST_F(
    CollectionDbPresentStateEventHandlerStrictModeFixture,
    Given_MoveChunkControlEventAllChunksMigrated_When_HandleEventIsCalled_Then_ClosesCursorOnFromShard) {
    Timestamp clusterTime(102, 3);
    ShardId shardA("shardA");
    ShardId shardB("shardB");
    MoveChunkControlEvent event{
        clusterTime, shardA, shardB, true /* allCollectionChunksMigratedFromDonor */};

    readerCtx().currentlyTargetedShards = {shardA, shardB};

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kContinue);

    // Confirm close occurred on "shardA".
    ASSERT_FALSE(readerCtx().closeCursorsOnDataShardsCalls.empty());
    ASSERT_EQ(readerCtx().closeCursorsOnDataShardsCalls[0].shardSet,
              stdx::unordered_set<ShardId>{shardA});
}

DEATH_TEST_REGEX_F(
    CollectionDbPresentStateEventHandlerStrictModeFixtureDeathTest,
    Given_MoveChunkControlEventAllChunksMigratedAndCursorNotOpened_When_HandleEventIsCalled_Then_Throws,
    "Tripwire assertion.*10917003") {
    Timestamp clusterTime(102, 3);
    ShardId shardA("shardA");
    ShardId shardB("shardB");
    MoveChunkControlEvent event{
        clusterTime, shardA, shardB, true /* allCollectionChunksMigratedFromDonor */};
    readerCtx().currentlyTargetedShards = {shardB};

    handler().handleEvent(opCtx(), event, ctx(), readerCtx());
}

TEST_F(
    CollectionDbPresentStateEventHandlerStrictModeFixture,
    Given_MovePrimaryControlEventWithPlacementNotAvailable_When_HandleEventIsCalled_Then_ReturnSwitchToV1) {
    Timestamp clusterTime(20, 1);
    MovePrimaryControlEvent event{clusterTime};

    std::vector<HistoricalPlacementFetcherMock::Response> responses{
        {clusterTime, HistoricalPlacement({}, HistoricalPlacementStatus::NotAvailable)}};
    fetcher().bufferResponses(responses);

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kSwitchToV1);
    ASSERT_TRUE(readerCtx().closeCursorsOnDataShardsCalls.empty());
    ASSERT_TRUE(readerCtx().openCursorsOnDataShardsCalls.empty());
    ASSERT_TRUE(ctx().setHandlerCalls.empty());
}

DEATH_TEST_REGEX_F(
    CollectionDbPresentStateEventHandlerStrictModeFixtureDeathTest,
    Given_MovePrimaryControlEventWithPlacementInFuture_When_HandleEventIsCalled_Then_Throws,
    "Tripwire assertion.*10917001") {
    Timestamp clusterTime(101, 0);
    MovePrimaryControlEvent event;
    event.clusterTime = clusterTime;

    std::vector<HistoricalPlacementFetcherMock::Response> responses{
        {clusterTime, HistoricalPlacement({}, HistoricalPlacementStatus::FutureClusterTime)}};
    fetcher().bufferResponses(responses);

    handler().handleEvent(opCtx(), event, ctx(), readerCtx());
}

TEST_F(CollectionDbPresentStateEventHandlerStrictModeFixture,
       Given_MovePrimaryControlEventWithShards_When_HandleEventIsCalled_Then_CursorsAreUpdated) {
    Timestamp clusterTime(60, 10);
    ShardId shardA("shardA");
    ShardId shardB("shardB");
    MovePrimaryControlEvent event{clusterTime, shardA, shardB};

    readerCtx().currentlyTargetedShards = {shardA};

    std::vector<ShardId> shards = {shardB};
    stdx::unordered_set<ShardId> shardSet(shards.begin(), shards.end());
    std::vector<HistoricalPlacementFetcherMock::Response> responses{
        {clusterTime, HistoricalPlacement(shards, HistoricalPlacementStatus::OK)}};
    fetcher().bufferResponses(responses);

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kContinue);

    // Expect 'shardB' to be opened and 'shardA' to be closed.
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls.size(), 1);
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls[0].atClusterTime, clusterTime + 1);
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls[0].shardSet,
              stdx::unordered_set<ShardId>{shardB});

    ASSERT_EQ(readerCtx().closeCursorsOnDataShardsCalls.size(), 1);
    ASSERT_EQ(readerCtx().closeCursorsOnDataShardsCalls[0].shardSet,
              stdx::unordered_set<ShardId>{shardA});
}

TEST_F(
    CollectionDbPresentStateEventHandlerStrictModeFixture,
    Given_NamespacePlacementChangedControlEventWithPlacementNotAvailable_When_HandleEventIsCalled_Then_ReturnSwitchToV1) {
    Timestamp clusterTime(20, 1);
    NamespacePlacementChangedControlEvent event{clusterTime};

    std::vector<HistoricalPlacementFetcherMock::Response> responses{
        {clusterTime, HistoricalPlacement({}, HistoricalPlacementStatus::NotAvailable)}};
    fetcher().bufferResponses(responses);

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kSwitchToV1);
    ASSERT_TRUE(readerCtx().closeCursorsOnDataShardsCalls.empty());
    ASSERT_TRUE(readerCtx().openCursorsOnDataShardsCalls.empty());
    ASSERT_TRUE(ctx().setHandlerCalls.empty());
}

DEATH_TEST_REGEX_F(
    CollectionDbPresentStateEventHandlerStrictModeFixtureDeathTest,
    Given_NamespacePlacementChangedControlEventWithPlacementInFuture_When_HandleEventIsCalled_Then_Throws,
    "Tripwire assertion.*10917001") {
    Timestamp clusterTime(101, 0);
    NamespacePlacementChangedControlEvent event{clusterTime};

    std::vector<HistoricalPlacementFetcherMock::Response> responses{
        {clusterTime, HistoricalPlacement({}, HistoricalPlacementStatus::FutureClusterTime)}};
    fetcher().bufferResponses(responses);

    handler().handleEvent(opCtx(), event, ctx(), readerCtx());
}

TEST_F(
    CollectionDbPresentStateEventHandlerStrictModeFixture,
    Given_NamespacePlacementChangedControlEventWithShards_When_HandleEventIsCalled_Then_CursorsAreUpdated) {
    Timestamp clusterTime(60, 10);
    NamespacePlacementChangedControlEvent event{clusterTime, makeTestNss()};

    ShardId shardA("shardA");
    ShardId shardB("shardB");
    ShardId shardC("shardC");
    ShardId shardD("shardD");
    readerCtx().currentlyTargetedShards = {shardA, shardD};

    std::vector<ShardId> shards = {shardA, shardB, shardC};
    stdx::unordered_set<ShardId> shardSet(shards.begin(), shards.end());
    std::vector<HistoricalPlacementFetcherMock::Response> responses{
        {clusterTime, HistoricalPlacement(shards, HistoricalPlacementStatus::OK)}};
    fetcher().bufferResponses(responses);

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kContinue);

    // Expect 'shardB' and 'shardC' to be opened and 'shardD' to be closed.
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls.size(), 1);
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls[0].atClusterTime, clusterTime + 1);
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls[0].shardSet,
              (stdx::unordered_set<ShardId>{shardB, shardC}));

    ASSERT_EQ(readerCtx().closeCursorsOnDataShardsCalls.size(), 1);
    ASSERT_EQ(readerCtx().closeCursorsOnDataShardsCalls[0].shardSet,
              (stdx::unordered_set<ShardId>{shardD}));
}

TEST_F(
    CollectionDbPresentStateEventHandlerStrictModeFixture,
    Given_NamespacePlacementChangedControlEventWithEmptyPlacement_When_HandleEventIsCalled_Then_ConfigsvrCursorOpenedAndHandlerIsSet) {
    Timestamp clusterTime(250, 3);
    NamespacePlacementChangedControlEvent event{clusterTime};

    std::vector<HistoricalPlacementFetcherMock::Response> responses{
        {clusterTime, HistoricalPlacement({}, HistoricalPlacementStatus::OK)}};
    fetcher().bufferResponses(responses);

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kContinue);

    // Ensure cursor on configsvr is opened.
    ASSERT_EQ(readerCtx().openCursorOnConfigServerCalls.size(), 1);

    // Ensure that the event handler changed to DbAbsent for collection change streams.
    ASSERT_EQ(ctx().setHandlerCalls.size(), 1);
    ASSERT_TRUE(dynamic_cast<CollectionChangeStreamShardTargeterDbAbsentStateEventHandler*>(
        ctx().lastSetEventHandler()));
}

TEST_F(
    CollectionDbPresentStateEventHandlerStrictModeFixture,
    Given_MovePrimaryControlEventBelowResumePointWithUsableOlderPlacement_When_HandleEventIsCalled_Then_RetargetsAtEventTime) {
    // A usable event-time placement must drive the retargeting even below the resume point.
    // Otherwise control events on a shard that held the data only inside the lookback window are
    // never read.
    const Timestamp eventClusterTime(90, 1);

    const ShardId shardA("shardA");
    const ShardId shardB("shardB");
    readerCtx().currentlyTargetedShards = {shardA};

    MovePrimaryControlEvent event{eventClusterTime};
    fetcher().bufferResponseForTime(
        eventClusterTime, HistoricalPlacement({shardA, shardB}, HistoricalPlacementStatus::OK));

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kContinue);
    ASSERT_EQ(fetcher().queriedClusterTimes, std::vector<Timestamp>{eventClusterTime});
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls.size(), 1);
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls[0].shardSet,
              stdx::unordered_set<ShardId>{shardB});
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls[0].atClusterTime, eventClusterTime + 1);
    ASSERT_TRUE(readerCtx().closeCursorsOnDataShardsCalls.empty());
    ASSERT_TRUE(ctx().setHandlerCalls.empty());
}

TEST_F(
    CollectionDbPresentStateEventHandlerStrictModeFixture,
    Given_MovePrimaryControlEventBelowResumePointWithUnavailableOlderPlacement_When_HandleEventIsCalled_Then_ReturnSwitchToV1) {
    const Timestamp eventClusterTime(90, 1);

    const ShardId shardA("shardA");
    readerCtx().currentlyTargetedShards = {shardA};

    MovePrimaryControlEvent event{eventClusterTime};
    fetcher().bufferResponseForTime(
        eventClusterTime, HistoricalPlacement({}, HistoricalPlacementStatus::NotAvailable));

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kSwitchToV1);
    ASSERT_EQ(fetcher().queriedClusterTimes, std::vector<Timestamp>{eventClusterTime});
    assertNoCursorOperations();
    ASSERT_TRUE(ctx().setHandlerCalls.empty());
}

// Tests for ignoreRemovedShards mode.
// -----------------------------------

DEATH_TEST_REGEX_F(CollectionDbPresentStateEventHandlerIgnoreRemovedShardsModeFixtureDeathTest,
                   Given_DatabaseCreatedControlEvent_When_HandleEventIsCalled_Then_Throws,
                   "Tripwire assertion.*11600503") {
    handler().handleEvent(opCtx(), DatabaseCreatedControlEvent{}, ctx(), readerCtx());
}

TEST_F(
    CollectionDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
    Given_MoveChunkControlEventToShardNotYetOpened_When_HandleEventIsCalled_Then_OpensCursorOnToShard) {
    Timestamp clusterTime(101, 3);
    ShardId shardA("shardA");
    ShardId shardB("shardB");
    MoveChunkControlEvent event{
        clusterTime, shardA, shardB, false /* allCollectionChunksMigratedFromDonor */};

    readerCtx().currentlyTargetedShards = {shardA};

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kContinue);

    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls.size(), 1);
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls[0].shardSet,
              stdx::unordered_set<ShardId>{shardB});
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls[0].atClusterTime, clusterTime + 1);
    ASSERT_TRUE(readerCtx().closeCursorsOnDataShardsCalls.empty());
}

TEST_F(
    CollectionDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
    Given_MoveChunkControlEventAllChunksMigrated_When_HandleEventIsCalled_Then_ClosesCursorOnFromShard) {
    Timestamp clusterTime(102, 3);
    ShardId shardA("shardA");
    ShardId shardB("shardB");
    MoveChunkControlEvent event{
        clusterTime, shardA, shardB, true /* allCollectionChunksMigratedFromDonor */};

    readerCtx().currentlyTargetedShards = {shardA, shardB};

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kContinue);

    // Confirm close occurred on "shardA".
    ASSERT_FALSE(readerCtx().closeCursorsOnDataShardsCalls.empty());
    ASSERT_EQ(readerCtx().closeCursorsOnDataShardsCalls[0].shardSet,
              stdx::unordered_set<ShardId>{shardA});
}

DEATH_TEST_REGEX_F(
    CollectionDbPresentStateEventHandlerIgnoreRemovedShardsModeFixtureDeathTest,
    Given_MoveChunkControlEventAllChunksMigratedAndCursorNotOpened_When_HandleEventIsCalled_Then_Throws,
    "Tripwire assertion.*10917003") {
    Timestamp clusterTime(102, 3);
    ShardId shardA("shardA");
    ShardId shardB("shardB");
    MoveChunkControlEvent event{
        clusterTime, shardA, shardB, true /* allCollectionChunksMigratedFromDonor */};
    readerCtx().currentlyTargetedShards = {shardB};

    handler().handleEvent(opCtx(), event, ctx(), readerCtx());
}

TEST_F(
    CollectionDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
    Given_MovePrimaryControlEventWithPlacementNotAvailable_When_HandleEventIsCalled_Then_ReturnSwitchToV1) {
    Timestamp clusterTime(20, 1);
    MovePrimaryControlEvent event{clusterTime};

    std::vector<HistoricalPlacementFetcherMock::Response> responses{
        {clusterTime, HistoricalPlacement({}, HistoricalPlacementStatus::NotAvailable)}};
    fetcher().bufferResponses(responses);

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kSwitchToV1);
    ASSERT_TRUE(readerCtx().closeCursorsOnDataShardsCalls.empty());
    ASSERT_TRUE(readerCtx().openCursorsOnDataShardsCalls.empty());
    ASSERT_TRUE(ctx().setHandlerCalls.empty());
}

DEATH_TEST_REGEX_F(
    CollectionDbPresentStateEventHandlerIgnoreRemovedShardsModeFixtureDeathTest,
    Given_MovePrimaryControlEventWithPlacementInFuture_When_HandleEventIsCalled_Then_Throws,
    "Tripwire assertion.*10917001") {
    Timestamp clusterTime(101, 0);
    MovePrimaryControlEvent event;
    event.clusterTime = clusterTime;

    std::vector<HistoricalPlacementFetcherMock::Response> responses{
        {clusterTime, HistoricalPlacement({}, HistoricalPlacementStatus::FutureClusterTime)}};
    fetcher().bufferResponses(responses);

    handler().handleEvent(opCtx(), event, ctx(), readerCtx());
}

TEST_F(CollectionDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
       Given_MovePrimaryControlEventWithShards_When_HandleEventIsCalled_Then_CursorsAreUpdated) {
    Timestamp clusterTime(60, 10);
    ShardId shardA("shardA");
    ShardId shardB("shardB");
    MovePrimaryControlEvent event{clusterTime, shardA, shardB};

    readerCtx().currentlyTargetedShards = {shardA};

    std::vector<ShardId> shards = {shardB};
    stdx::unordered_set<ShardId> shardSet(shards.begin(), shards.end());
    std::vector<HistoricalPlacementFetcherMock::Response> responses{
        {clusterTime, HistoricalPlacement(shards, HistoricalPlacementStatus::OK)}};
    fetcher().bufferResponses(responses);

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kContinue);

    // Expect 'shardB' to be opened and 'shardA' to be closed.
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls.size(), 1);
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls[0].atClusterTime, clusterTime + 1);
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls[0].shardSet,
              stdx::unordered_set<ShardId>{shardB});

    ASSERT_EQ(readerCtx().closeCursorsOnDataShardsCalls.size(), 1);
    ASSERT_EQ(readerCtx().closeCursorsOnDataShardsCalls[0].shardSet,
              stdx::unordered_set<ShardId>{shardA});
}

TEST_F(
    CollectionDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
    Given_NamespacePlacementChangedControlEventWithShards_When_HandleEventIsCalled_Then_CursorsAreUpdated) {
    Timestamp clusterTime(60, 10);
    NamespacePlacementChangedControlEvent event{clusterTime, makeTestNss()};

    ShardId shardA("shardA");
    ShardId shardB("shardB");
    ShardId shardC("shardC");
    ShardId shardD("shardD");
    readerCtx().currentlyTargetedShards = {shardA, shardD};

    std::vector<ShardId> shards = {shardA, shardB, shardC};
    stdx::unordered_set<ShardId> shardSet(shards.begin(), shards.end());
    std::vector<HistoricalPlacementFetcherMock::Response> responses{
        {clusterTime, HistoricalPlacement(shards, HistoricalPlacementStatus::OK)}};
    fetcher().bufferResponses(responses);

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kContinue);

    // Expect 'shardB' to be opened and 'shardA' to be closed.
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls.size(), 1);
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls[0].atClusterTime, clusterTime + 1);
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls[0].shardSet,
              (stdx::unordered_set<ShardId>{shardB, shardC}));

    ASSERT_EQ(readerCtx().closeCursorsOnDataShardsCalls.size(), 1);
    ASSERT_EQ(readerCtx().closeCursorsOnDataShardsCalls[0].shardSet,
              (stdx::unordered_set<ShardId>{shardD}));
}

TEST_F(
    CollectionDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
    Given_NamespacePlacementChangedControlEventWithEmptyPlacement_When_HandleEventIsCalled_Then_ConfigsvrCursorOpenedAndHandlerIsSet) {
    Timestamp clusterTime(250, 3);
    NamespacePlacementChangedControlEvent event{clusterTime};

    std::vector<HistoricalPlacementFetcherMock::Response> responses{
        {clusterTime, HistoricalPlacement({}, HistoricalPlacementStatus::OK)}};
    fetcher().bufferResponses(responses);

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kContinue);

    // Ensure cursor on configsvr is opened.
    ASSERT_EQ(readerCtx().openCursorOnConfigServerCalls.size(), 1);

    // Ensure that the event handler changed to DbAbsent for collection change streams.
    ASSERT_EQ(ctx().setHandlerCalls.size(), 1);
    ASSERT_TRUE(dynamic_cast<CollectionChangeStreamShardTargeterDbAbsentStateEventHandler*>(
        ctx().lastSetEventHandler()));
}

DEATH_TEST_REGEX_F(CollectionDbPresentStateEventHandlerIgnoreRemovedShardsModeFixtureDeathTest,
                   Given_NonDegradedMode_When_HandleEventInDegradedModeIsCalled_Then_Throws,
                   "Tripwire assertion.*10922909") {
    Timestamp clusterTime(101, 0);
    MovePrimaryControlEvent event;
    event.clusterTime = clusterTime;

    readerCtx().setDegradedMode(false);
    handler().handleEventInDegradedMode(opCtx(), event, ctx(), readerCtx());
}

DEATH_TEST_REGEX_F(CollectionDbPresentStateEventHandlerIgnoreRemovedShardsModeFixtureDeathTest,
                   When_HandleEventInDegradedModeIsCalledForDatabaseCreated_Then_Throws,
                   "Tripwire assertion.*11600501") {
    readerCtx().setDegradedMode(true);
    handler().handleEventInDegradedMode(opCtx(), DatabaseCreatedControlEvent{}, ctx(), readerCtx());
}

TEST_F(CollectionDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
       When_HandleEventInDegradedModeIsCalledForMovePrimary_Then_DoesNotModifyCursors) {
    readerCtx().setDegradedMode(true);
    auto result =
        handler().handleEventInDegradedMode(opCtx(), MovePrimaryControlEvent{}, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kContinue);

    assertNoCursorOperations();

    ASSERT_EQ(ctx().setHandlerCalls.size(), 0);
}

TEST_F(CollectionDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
       When_HandleEventInDegradedModeIsCalledForMoveChunk_Then_DoesNotModifyCursors) {
    Timestamp clusterTime(101, 3);
    ShardId shardA("shardA");
    ShardId shardB("shardB");
    MoveChunkControlEvent event{
        clusterTime, shardA, shardB, false /* allCollectionChunksMigratedFromDonor */};

    readerCtx().setDegradedMode(true);
    auto result = handler().handleEventInDegradedMode(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kContinue);

    assertNoCursorOperations();

    ASSERT_EQ(ctx().setHandlerCalls.size(), 0);
}


TEST_F(
    CollectionDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
    When_HandleEventInDegradedModeIsCalledForNamespacePlacementChangedWithNonEmptyNamespace_Then_DoesNotModifyCursors) {
    Timestamp clusterTime(60, 10);
    NamespacePlacementChangedControlEvent event{clusterTime, makeTestNss()};

    readerCtx().setDegradedMode(true);
    auto result = handler().handleEventInDegradedMode(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kContinue);

    assertNoCursorOperations();

    ASSERT_EQ(ctx().setHandlerCalls.size(), 0);
}

TEST_F(
    CollectionDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
    When_HandleEventInDegradedModeIsCalledForNamespacePlacementChangedWithEmptyNamespace_Then_QueriesShardAllocationAndReturnsContinue) {
    Timestamp clusterTime(60, 10);
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock(clusterTime,
                                                                  AllocationToShardsStatus::kOk);

    NamespacePlacementChangedControlEvent event{clusterTime,
                                                NamespaceString::createNamespaceString_forTest("")};

    readerCtx().setDegradedMode(true);
    auto result = handler().handleEventInDegradedMode(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kContinue);

    assertNoCursorOperations();

    ASSERT_EQ(ctx().setHandlerCalls.size(), 0);
}

TEST_F(
    CollectionDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
    When_HandleEventInDegradedModeIsCalledForNamespacePlacementChangedWithEmptyNamespaceAndNoAllocationAvailable_Then_ReturnsSwitchToV1) {
    Timestamp clusterTime(60, 10);
    ScopedDataToShardsAllocationQueryServiceMock queryServiceMock(
        clusterTime, AllocationToShardsStatus::kNotAvailable);

    NamespacePlacementChangedControlEvent event{clusterTime,
                                                NamespaceString::createNamespaceString_forTest("")};

    readerCtx().setDegradedMode(true);
    auto result = handler().handleEventInDegradedMode(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kSwitchToV1);

    assertNoCursorOperations();

    ASSERT_EQ(ctx().setHandlerCalls.size(), 0);
}

}  // namespace
}  // namespace mongo
