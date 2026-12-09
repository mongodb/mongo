// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/s/change_streams/database_change_stream_db_present_state_event_handler.h"

#include "mongo/db/pipeline/change_stream_reader_context_mock.h"
#include "mongo/db/pipeline/data_to_shards_allocation_query_service_mock.h"
#include "mongo/db/pipeline/historical_placement_fetcher_mock.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/s/change_streams/change_stream_shard_targeter_state_event_handler_mock.h"
#include "mongo/s/change_streams/control_events.h"
#include "mongo/s/change_streams/database_change_stream_db_absent_state_event_handler.h"
#include "mongo/stdx/unordered_set.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"

#include <boost/optional.hpp>

namespace mongo {
namespace {

NamespaceString makeTestNss() {
    return NamespaceString::createNamespaceString_forTest("testDb");
}

template <ChangeStreamReadMode ReadMode>
class DatabaseDbPresentStateEventHandlerFixture : public ServiceContextTest {
public:
    void setUp() override {
        ServiceContextTest::setUp();

        _opCtx = makeOperationContext();
        _ctx = std::make_unique<ChangeStreamShardTargeterStateEventHandlingContextMock>(
            std::make_unique<HistoricalPlacementFetcherMock>());
        if constexpr (ReadMode == ChangeStreamReadMode::kStrict) {
            _readerCtx = std::make_unique<ChangeStreamReaderContextMock>(ChangeStream(
                ChangeStreamReadMode::kStrict, ChangeStreamType::kDatabase, makeTestNss()));
        } else {
            _readerCtx = std::make_unique<ChangeStreamReaderContextMock>(
                ChangeStream(ChangeStreamReadMode::kIgnoreRemovedShards,
                             ChangeStreamType::kDatabase,
                             makeTestNss()));
        }
    }

    OperationContext* opCtx() {
        return _opCtx.get();
    }

    DatabaseChangeStreamShardTargeterDbPresentStateEventHandler& handler() {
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
    DatabaseChangeStreamShardTargeterDbPresentStateEventHandler _handler;
    std::unique_ptr<ChangeStreamShardTargeterStateEventHandlingContextMock> _ctx;
    std::unique_ptr<ChangeStreamReaderContextMock> _readerCtx;
};

using DatabaseDbPresentStateEventHandlerStrictModeFixture =
    DatabaseDbPresentStateEventHandlerFixture<ChangeStreamReadMode::kStrict>;
using DatabaseDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture =
    DatabaseDbPresentStateEventHandlerFixture<ChangeStreamReadMode::kIgnoreRemovedShards>;

using DatabaseDbPresentStateEventHandlerStrictModeFixtureDeathTest =
    DatabaseDbPresentStateEventHandlerStrictModeFixture;
using DatabaseDbPresentStateEventHandlerIgnoreRemovedShardsModeFixtureDeathTest =
    DatabaseDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture;

// Tests for strict mode.
// ----------------------

DEATH_TEST_REGEX_F(DatabaseDbPresentStateEventHandlerStrictModeFixtureDeathTest,
                   Given_DatabaseCreatedControlEvent_When_HandleEventIsCalled_Then_Throws,
                   "Tripwire assertion.*11600503") {
    handler().handleEvent(opCtx(), DatabaseCreatedControlEvent{}, ctx(), readerCtx());
}

TEST_F(
    DatabaseDbPresentStateEventHandlerStrictModeFixture,
    Given_MoveChunkControlEventWithPlacementNotAvailable_When_HandleEventIsCalled_Then_ReturnSwitchToV1) {
    Timestamp clusterTime(20, 1);
    ShardId shardA("shardA");
    ShardId shardB("shardB");

    for (bool allCollectionChunksMigratedFromDonor : {true, false}) {
        MoveChunkControlEvent event{
            clusterTime, shardA, shardB, allCollectionChunksMigratedFromDonor};

        std::vector<HistoricalPlacementFetcherMock::Response> responses{
            {clusterTime, HistoricalPlacement({}, HistoricalPlacementStatus::NotAvailable)}};
        fetcher().bufferResponses(responses);

        auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
        ASSERT_EQ(result, ShardTargeterDecision::kSwitchToV1);
        assertNoCursorOperations();
        ASSERT_TRUE(ctx().setHandlerCalls.empty());
    }
}

DEATH_TEST_REGEX_F(
    DatabaseDbPresentStateEventHandlerStrictModeFixtureDeathTest,
    Given_MoveChunkControlEventWithNotAllChunksMigratedWithPlacementInFuture_When_HandleEventIsCalled_Then_Throws,
    "Tripwire assertion.*10917001") {
    Timestamp clusterTime(20, 1);
    ShardId shardA("shardA");
    ShardId shardB("shardB");
    MoveChunkControlEvent event{
        clusterTime, shardA, shardB, false /* allCollectionChunksMigratedFromDonor */};

    std::vector<HistoricalPlacementFetcherMock::Response> responses{
        {clusterTime, HistoricalPlacement({}, HistoricalPlacementStatus::FutureClusterTime)}};
    fetcher().bufferResponses(responses);

    handler().handleEvent(opCtx(), event, ctx(), readerCtx());
}

DEATH_TEST_REGEX_F(
    DatabaseDbPresentStateEventHandlerStrictModeFixtureDeathTest,
    Given_MoveChunkControlEventWithAllChunksMigratedWithPlacementInFuture_When_HandleEventIsCalled_Then_Throws,
    "Tripwire assertion.*10917001") {
    Timestamp clusterTime(20, 1);
    ShardId shardA("shardA");
    ShardId shardB("shardB");
    MoveChunkControlEvent event{
        clusterTime, shardA, shardB, true /* allCollectionChunksMigratedFromDonor */};

    std::vector<HistoricalPlacementFetcherMock::Response> responses{
        {clusterTime, HistoricalPlacement({}, HistoricalPlacementStatus::FutureClusterTime)}};
    fetcher().bufferResponses(responses);

    handler().handleEvent(opCtx(), event, ctx(), readerCtx());
}

TEST_F(
    DatabaseDbPresentStateEventHandlerStrictModeFixture,
    Given_MoveChunkControlEventWithShardsAndPlacementOnBothShards_When_HandleEventIsCalled_Then_CursorsAreUpdated) {
    Timestamp clusterTime(101, 3);
    ShardId shardA("shardA");
    ShardId shardB("shardB");
    MoveChunkControlEvent event{
        clusterTime, shardA, shardB, false /* allCollectionChunksMigratedFromDonor */};

    readerCtx().currentlyTargetedShards = {shardA};

    std::vector<ShardId> shards = {shardA, shardB};
    stdx::unordered_set<ShardId> shardSet(shards.begin(), shards.end());
    std::vector<HistoricalPlacementFetcherMock::Response> responses{
        {clusterTime, HistoricalPlacement(shards, HistoricalPlacementStatus::OK)}};
    fetcher().bufferResponses(responses);

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kContinue);

    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls.size(), 1);
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls[0].shardSet,
              stdx::unordered_set<ShardId>{shardB});
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls[0].atClusterTime, clusterTime + 1);
    ASSERT_TRUE(readerCtx().closeCursorsOnDataShardsCalls.empty());
}

TEST_F(
    DatabaseDbPresentStateEventHandlerStrictModeFixture,
    Given_MoveChunkControlEventWithShardsAndPlacementOnTheNewShard_When_HandleEventIsCalled_Then_CursorsAreUpdated) {
    Timestamp clusterTime(101, 3);
    ShardId shardA("shardA");
    ShardId shardB("shardB");
    MoveChunkControlEvent event{
        clusterTime, shardA, shardB, true /* allCollectionChunksMigratedFromDonor */};

    readerCtx().currentlyTargetedShards = {shardA};

    std::vector<ShardId> shards = {shardB};
    stdx::unordered_set<ShardId> shardSet(shards.begin(), shards.end());
    std::vector<HistoricalPlacementFetcherMock::Response> responses{
        {clusterTime, HistoricalPlacement(shards, HistoricalPlacementStatus::OK)}};
    fetcher().bufferResponses(responses);

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kContinue);

    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls.size(), 1);
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls[0].shardSet,
              stdx::unordered_set<ShardId>{shardB});
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls[0].atClusterTime, clusterTime + 1);
    ASSERT_EQ(readerCtx().closeCursorsOnDataShardsCalls[0].shardSet,
              stdx::unordered_set<ShardId>{shardA});
}

TEST_F(
    DatabaseDbPresentStateEventHandlerStrictModeFixture,
    Given_MoveChunkControlEventAndPlacementDidNotChange_When_HandleEventIsCalled_Then_CursorsRemainSame) {
    Timestamp clusterTime(101, 3);
    ShardId shardA("shardA");
    ShardId shardB("shardB");
    MoveChunkControlEvent event{
        clusterTime, shardA, shardB, true /* allCollectionChunksMigratedFromDonor */};

    readerCtx().currentlyTargetedShards = {shardA, shardB};

    // Simulate that both shards are still part of the placement. This can happen when targeting
    // a database, as the database can have multiple collections.
    std::vector<ShardId> shards = {shardA, shardB};
    stdx::unordered_set<ShardId> shardSet(shards.begin(), shards.end());
    std::vector<HistoricalPlacementFetcherMock::Response> responses{
        {clusterTime, HistoricalPlacement(shards, HistoricalPlacementStatus::OK)}};
    fetcher().bufferResponses(responses);

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kContinue);
    assertNoCursorOperations();
}

TEST_F(
    DatabaseDbPresentStateEventHandlerStrictModeFixture,
    Given_MovePrimaryControlEventWithPlacementNotAvailable_When_HandleEventIsCalled_Then_ReturnSwitchToV1) {
    Timestamp clusterTime(20, 1);
    MovePrimaryControlEvent event{clusterTime};

    std::vector<HistoricalPlacementFetcherMock::Response> responses{
        {clusterTime, HistoricalPlacement({}, HistoricalPlacementStatus::NotAvailable)}};
    fetcher().bufferResponses(responses);

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kSwitchToV1);
    assertNoCursorOperations();
    ASSERT_TRUE(ctx().setHandlerCalls.empty());
}

DEATH_TEST_REGEX_F(
    DatabaseDbPresentStateEventHandlerStrictModeFixtureDeathTest,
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

TEST_F(DatabaseDbPresentStateEventHandlerStrictModeFixture,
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
    DatabaseDbPresentStateEventHandlerStrictModeFixture,
    Given_NamespacePlacementChangedControlEventWithPlacementNotAvailable_When_HandleEventIsCalled_Then_ReturnSwitchToV1) {
    Timestamp clusterTime(20, 1);
    NamespacePlacementChangedControlEvent event{clusterTime};

    std::vector<HistoricalPlacementFetcherMock::Response> responses{
        {clusterTime, HistoricalPlacement({}, HistoricalPlacementStatus::NotAvailable)}};
    fetcher().bufferResponses(responses);

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kSwitchToV1);
    assertNoCursorOperations();
    ASSERT_TRUE(ctx().setHandlerCalls.empty());
}

DEATH_TEST_REGEX_F(
    DatabaseDbPresentStateEventHandlerStrictModeFixtureDeathTest,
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
    DatabaseDbPresentStateEventHandlerStrictModeFixture,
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

    // Ensure that the event handler changed to DbAbsent for collection change streams
    ASSERT_EQ(ctx().setHandlerCalls.size(), 1);
    ASSERT_TRUE(dynamic_cast<DatabaseChangeStreamShardTargeterDbAbsentStateEventHandler*>(
        ctx().lastSetEventHandler()));
}

TEST_F(
    DatabaseDbPresentStateEventHandlerStrictModeFixture,
    Given_NamespacePlacementChangedControlEventBelowResumePointWithUsableOlderPlacement_When_HandleEventIsCalled_Then_RetargetsAtEventTime) {
    const Timestamp eventClusterTime(90, 1);

    const ShardId shardA("shardA");
    const ShardId shardB("shardB");
    readerCtx().currentlyTargetedShards = {shardA};

    NamespacePlacementChangedControlEvent event{eventClusterTime, makeTestNss()};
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
    DatabaseDbPresentStateEventHandlerStrictModeFixture,
    Given_NamespacePlacementChangedControlEventBelowResumePointWithUnavailableOlderPlacement_When_HandleEventIsCalled_Then_ReturnSwitchToV1) {
    const Timestamp eventClusterTime(90, 1);

    const ShardId shardA("shardA");
    readerCtx().currentlyTargetedShards = {shardA};

    NamespacePlacementChangedControlEvent event{eventClusterTime, makeTestNss()};
    fetcher().bufferResponseForTime(
        eventClusterTime, HistoricalPlacement({}, HistoricalPlacementStatus::NotAvailable));

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kSwitchToV1);
    ASSERT_EQ(fetcher().queriedClusterTimes, std::vector<Timestamp>{eventClusterTime});
    assertNoCursorOperations();
    ASSERT_TRUE(ctx().setHandlerCalls.empty());
}

DEATH_TEST_REGEX_F(DatabaseDbPresentStateEventHandlerStrictModeFixtureDeathTest,
                   When_HandleEventInDegradedModeIsCalled_Then_AlwaysThrows,
                   "Tripwire assertion.*10922909") {
    handler().handleEventInDegradedMode(opCtx(), MovePrimaryControlEvent{}, ctx(), readerCtx());
}

// Tests for ignoreRemovedShards mode.
// -----------------------------------

DEATH_TEST_REGEX_F(DatabaseDbPresentStateEventHandlerIgnoreRemovedShardsModeFixtureDeathTest,
                   Given_DatabaseCreatedControlEvent_When_HandleEventIsCalled_Then_Throws,
                   "Tripwire assertion.*11600503") {
    handler().handleEvent(opCtx(), DatabaseCreatedControlEvent{}, ctx(), readerCtx());
}

TEST_F(
    DatabaseDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
    Given_MoveChunkControlEventToShardNotYetOpened_When_HandleEventIsCalled_Then_OpensCursorOnToShard) {
    Timestamp clusterTime(101, 3);
    ShardId shardA("shardA");
    ShardId shardB("shardB");
    MoveChunkControlEvent event{
        clusterTime, shardA, shardB, false /* allCollectionChunksMigratedFromDonor */};

    readerCtx().currentlyTargetedShards = {shardA};

    std::vector<ShardId> shards = {shardB};
    stdx::unordered_set<ShardId> shardSet(shards.begin(), shards.end());
    std::vector<HistoricalPlacementFetcherMock::Response> responses{
        {clusterTime, HistoricalPlacement(shards, HistoricalPlacementStatus::OK)}};
    fetcher().bufferResponses(responses);

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kContinue);

    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls.size(), 1);
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls[0].shardSet,
              stdx::unordered_set<ShardId>{shardB});
    ASSERT_EQ(readerCtx().openCursorsOnDataShardsCalls[0].atClusterTime, clusterTime + 1);
    ASSERT_EQ(readerCtx().closeCursorsOnDataShardsCalls.size(), 1);
    ASSERT_EQ(readerCtx().closeCursorsOnDataShardsCalls[0].shardSet,
              stdx::unordered_set<ShardId>{shardA});
}

TEST_F(
    DatabaseDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
    Given_MoveChunkControlEventAllChunksMigrated_When_HandleEventIsCalled_Then_ClosesCursorOnFromShard) {
    Timestamp clusterTime(102, 3);
    ShardId shardA("shardA");
    ShardId shardB("shardB");
    MoveChunkControlEvent event{
        clusterTime, shardA, shardB, true /* allCollectionChunksMigratedFromDonor */};

    readerCtx().currentlyTargetedShards = {shardA, shardB};

    std::vector<ShardId> shards = {shardB};
    stdx::unordered_set<ShardId> shardSet(shards.begin(), shards.end());
    std::vector<HistoricalPlacementFetcherMock::Response> responses{
        {clusterTime, HistoricalPlacement(shards, HistoricalPlacementStatus::OK)}};
    fetcher().bufferResponses(responses);

    auto result = handler().handleEvent(opCtx(), event, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kContinue);

    // Confirm close occurred on "shardA".
    ASSERT_FALSE(readerCtx().closeCursorsOnDataShardsCalls.empty());
    ASSERT_EQ(readerCtx().closeCursorsOnDataShardsCalls[0].shardSet,
              stdx::unordered_set<ShardId>{shardA});
}

TEST_F(
    DatabaseDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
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
    DatabaseDbPresentStateEventHandlerIgnoreRemovedShardsModeFixtureDeathTest,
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

TEST_F(DatabaseDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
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
    DatabaseDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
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
    DatabaseDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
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
    ASSERT_TRUE(dynamic_cast<DatabaseChangeStreamShardTargeterDbAbsentStateEventHandler*>(
        ctx().lastSetEventHandler()));
}

DEATH_TEST_REGEX_F(DatabaseDbPresentStateEventHandlerIgnoreRemovedShardsModeFixtureDeathTest,
                   Given_NonDegradedMode_When_HandleEventInDegradedModeIsCalled_Then_Throws,
                   "Tripwire assertion.*10922909") {
    Timestamp clusterTime(101, 0);
    MovePrimaryControlEvent event;
    event.clusterTime = clusterTime;

    readerCtx().setDegradedMode(false);
    handler().handleEventInDegradedMode(opCtx(), event, ctx(), readerCtx());
}

DEATH_TEST_REGEX_F(DatabaseDbPresentStateEventHandlerIgnoreRemovedShardsModeFixtureDeathTest,
                   When_HandleEventInDegradedModeIsCalledForDatabaseCreated_Then_Throws,
                   "Tripwire assertion.*11600501") {
    readerCtx().setDegradedMode(true);
    handler().handleEventInDegradedMode(opCtx(), DatabaseCreatedControlEvent{}, ctx(), readerCtx());
}

TEST_F(DatabaseDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
       When_HandleEventInDegradedModeIsCalledForMovePrimary_Then_DoesNotModifyCursors) {
    readerCtx().setDegradedMode(true);
    auto result =
        handler().handleEventInDegradedMode(opCtx(), MovePrimaryControlEvent{}, ctx(), readerCtx());
    ASSERT_EQ(result, ShardTargeterDecision::kContinue);

    assertNoCursorOperations();

    ASSERT_EQ(ctx().setHandlerCalls.size(), 0);
}

TEST_F(DatabaseDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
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
    DatabaseDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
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
    DatabaseDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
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
    DatabaseDbPresentStateEventHandlerIgnoreRemovedShardsModeFixture,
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
