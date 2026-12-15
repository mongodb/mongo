// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/exec/agg/change_stream_end_of_transaction_stage.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/pipeline/change_stream_stage_test_fixture.h"
#include "mongo/db/pipeline/change_stream_test_helpers.h"
#include "mongo/db/pipeline/document_source_change_stream.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/duration.h"
#include "mongo/util/time_support.h"

#include <cstdint>
#include <limits>
#include <set>
#include <string_view>
#include <vector>

namespace mongo {
namespace {

using namespace change_stream_test_helper;

using exec::agg::EndOfTransactionAggregator;
using exec::agg::EndOfTransactionControlEvent;
using exec::agg::EndOfTransactionTxnId;

// The default test expression context watches 'unittests.change_stream', so a record from either
// shard completes a transaction only once both shards have been seen.
EndOfTransactionControlEvent makeRecord(std::string_view shardId,
                                        Timestamp clusterTime,
                                        long long txnNumber = 7) {
    const BSONObj scopes =
        BSON("shardId" << shardId << "collectionParticipants"
                       << BSON("unittests.change_stream" << BSON_ARRAY(0 << 1))
                       << "databaseParticipants" << BSON("unittests" << BSON_ARRAY(0 << 1))
                       << "clusterParticipants" << BSON_ARRAY("shardA" << "shardB"));
    return EndOfTransactionControlEvent::createFromDocument(Document(
        BSON("_id" << BSON("_data" << "resume-token") << "operationType"
                   << DocumentSourceChangeStream::kEndOfTransactionOpType << "clusterTime"
                   << clusterTime << "wallTime" << Date_t() << "lsid" << testLsid().toBSON()
                   << "txnNumber" << txnNumber << "endOfTransactionScopes" << scopes)));
}

// Feeds 'record' to the aggregator with a sort key derived from its cluster time. These tests only
// exercise eviction, so the sort key just has to be a deterministic stream position.
boost::optional<exec::agg::CompletedEndOfTransaction> track(
    EndOfTransactionAggregator& aggregator, const EndOfTransactionControlEvent& record) {
    return aggregator.tryCompleteTransaction(record, Value(record.clusterTime));
}

class EndOfTransactionAggregatorEvictionTest : public ChangeStreamStageTest {
protected:
    void assertIndexConsistent(const EndOfTransactionAggregator& aggregator) {
        ASSERT_EQ(aggregator.size(), aggregator.ageIndexSize_forTest());
    }
};

TEST_F(EndOfTransactionAggregatorEvictionTest, NothingToEvictWhenEmpty) {
    EndOfTransactionAggregator aggregator(getExpCtx());
    ASSERT_TRUE(aggregator.evictOlderThan(Timestamp(1000, 0), Seconds(10)).empty());
    assertIndexConsistent(aggregator);
}

TEST_F(EndOfTransactionAggregatorEvictionTest, EvictionBoundaryIsStrictOnWholeSeconds) {
    EndOfTransactionAggregator aggregator(getExpCtx());
    ASSERT_FALSE(track(aggregator, makeRecord("shardA", Timestamp(100, 5))));
    ASSERT_EQ(aggregator.size(), 1UL);
    assertIndexConsistent(aggregator);

    // Strictly less than the delay, then exactly the delay in whole seconds: not evicted, whatever
    // the increments. Real time within a second is unknown, so the age is not yet known to exceed
    // the delay.
    ASSERT_TRUE(aggregator.evictOlderThan(Timestamp(109, 99), Seconds(10)).empty());
    ASSERT_TRUE(aggregator.evictOlderThan(Timestamp(110, 99), Seconds(10)).empty());
    ASSERT_EQ(aggregator.size(), 1UL);

    // maxTs + delay < merge position (in seconds): evicted.
    auto evicted = aggregator.evictOlderThan(Timestamp(111, 0), Seconds(10));
    ASSERT_EQ(evicted.size(), 1UL);
    ASSERT_EQ(evicted[0].maxTs, Timestamp(100, 5));
    // shardA's record was observed, so only shardB is missing.
    ASSERT_EQ(evicted[0].missingShards, std::set<ShardId>{ShardId("shardB")});
    ASSERT_EQ(aggregator.size(), 0UL);
    assertIndexConsistent(aggregator);
}

TEST_F(EndOfTransactionAggregatorEvictionTest, EvictsInTimestampOrderAndKeepsYoungerEntries) {
    EndOfTransactionAggregator aggregator(getExpCtx());
    // Insert out of order of txnNumber vs timestamp to prove the index orders by timestamp.
    ASSERT_FALSE(track(aggregator, makeRecord("shardA", Timestamp(300, 0), 1)));
    ASSERT_FALSE(track(aggregator, makeRecord("shardA", Timestamp(100, 0), 2)));
    ASSERT_FALSE(track(aggregator, makeRecord("shardA", Timestamp(200, 0), 3)));
    assertIndexConsistent(aggregator);

    auto evicted = aggregator.evictOlderThan(Timestamp(211, 0), Seconds(10));
    ASSERT_EQ(evicted.size(), 2UL);
    ASSERT_EQ(evicted[0].maxTs, Timestamp(100, 0));
    ASSERT_EQ(evicted[0].txnId.second, 2);
    ASSERT_EQ(evicted[1].maxTs, Timestamp(200, 0));
    ASSERT_EQ(evicted[1].txnId.second, 3);
    ASSERT_EQ(aggregator.size(), 1UL);
    assertIndexConsistent(aggregator);
}

TEST_F(EndOfTransactionAggregatorEvictionTest, SameTimestampEntriesAreAllEvicted) {
    EndOfTransactionAggregator aggregator(getExpCtx());
    ASSERT_FALSE(track(aggregator, makeRecord("shardA", Timestamp(100, 1), 1)));
    ASSERT_FALSE(track(aggregator, makeRecord("shardA", Timestamp(100, 1), 2)));
    assertIndexConsistent(aggregator);

    ASSERT_EQ(aggregator.evictOlderThan(Timestamp(111, 0), Seconds(10)).size(), 2UL);
    ASSERT_EQ(aggregator.size(), 0UL);
    assertIndexConsistent(aggregator);
}

TEST_F(EndOfTransactionAggregatorEvictionTest, AgeFollowsLargestTimestampSeen) {
    EndOfTransactionAggregator aggregator(getExpCtx());
    ASSERT_FALSE(track(aggregator, makeRecord("shardA", Timestamp(100, 0))));
    // A newer record for the same transaction (here the same shard, so it does not complete it)
    // moves the entry's age forward.
    ASSERT_FALSE(track(aggregator, makeRecord("shardA", Timestamp(150, 0))));
    ASSERT_EQ(aggregator.size(), 1UL);
    assertIndexConsistent(aggregator);

    // Measured from the original timestamp the entry would be overdue, from the new one it is not.
    ASSERT_TRUE(aggregator.evictOlderThan(Timestamp(120, 0), Seconds(10)).empty());
    auto evicted = aggregator.evictOlderThan(Timestamp(161, 0), Seconds(10));
    ASSERT_EQ(evicted.size(), 1UL);
    ASSERT_EQ(evicted[0].maxTs, Timestamp(150, 0));
    assertIndexConsistent(aggregator);
}

TEST_F(EndOfTransactionAggregatorEvictionTest, CompletionRemovesEntryFromIndex) {
    EndOfTransactionAggregator aggregator(getExpCtx());
    ASSERT_FALSE(track(aggregator, makeRecord("shardA", Timestamp(100, 1))));
    ASSERT_TRUE(track(aggregator, makeRecord("shardB", Timestamp(100, 2))));
    ASSERT_EQ(aggregator.size(), 0UL);
    assertIndexConsistent(aggregator);
    // A completed transaction is never evicted.
    ASSERT_TRUE(aggregator.evictOlderThan(Timestamp(1000, 0), Seconds(10)).empty());
}

TEST_F(EndOfTransactionAggregatorEvictionTest, DoesNotOverflowNearMaxTimestamp) {
    EndOfTransactionAggregator aggregator(getExpCtx());
    ASSERT_FALSE(track(
        aggregator, makeRecord("shardA", Timestamp(std::numeric_limits<uint32_t>::max() - 1, 0))));
    ASSERT_TRUE(aggregator.evictOlderThan(Timestamp(1000, 0), Seconds(600)).empty());
    ASSERT_EQ(aggregator.size(), 1UL);
}

TEST_F(EndOfTransactionAggregatorEvictionTest, AgeFloorDelaysEvictionOfEarlierEntries) {
    EndOfTransactionAggregator aggregator(getExpCtx());
    aggregator.setAgeFloor(Timestamp(2000, 10));

    // The record is 1000s before the floor, so it is aged from the floor.
    ASSERT_FALSE(track(aggregator, makeRecord("shardA", Timestamp(1000, 1))));
    assertIndexConsistent(aggregator);
    ASSERT_TRUE(aggregator.evictOlderThan(Timestamp(2000, 10), Seconds(600)).empty());
    ASSERT_TRUE(aggregator.evictOlderThan(Timestamp(2600, 0), Seconds(600)).empty());

    auto evicted = aggregator.evictOlderThan(Timestamp(2601, 0), Seconds(600));
    ASSERT_EQ(evicted.size(), 1UL);
    // The report names the record's own timestamp, not the floor.
    ASSERT_EQ(evicted[0].maxTs, Timestamp(1000, 1));
    assertIndexConsistent(aggregator);
}

TEST_F(EndOfTransactionAggregatorEvictionTest, AgeFloorDoesNotAffectEntriesAfterIt) {
    EndOfTransactionAggregator aggregator(getExpCtx());
    aggregator.setAgeFloor(Timestamp(2000, 10));

    ASSERT_FALSE(track(aggregator, makeRecord("shardA", Timestamp(3000, 1))));
    ASSERT_TRUE(aggregator.evictOlderThan(Timestamp(3600, 0), Seconds(600)).empty());
    ASSERT_EQ(aggregator.evictOlderThan(Timestamp(3601, 0), Seconds(600)).size(), 1UL);
}

TEST_F(EndOfTransactionAggregatorEvictionTest, RemovedParticipantCompletesTransaction) {
    EndOfTransactionAggregator aggregator(getExpCtx());
    aggregator.setIsShardAvailableFn(
        [](const ShardId& shard) { return shard != ShardId("shardB"); });

    // shardB was removed, so shardA's record alone completes the transaction.
    auto completed = track(aggregator, makeRecord("shardA", Timestamp(100, 1)));
    ASSERT_TRUE(completed);
    ASSERT_EQ(completed->removedShards, std::set<ShardId>{ShardId("shardB")});
    ASSERT_EQ(aggregator.size(), 0UL);
    assertIndexConsistent(aggregator);
}

TEST_F(EndOfTransactionAggregatorEvictionTest, AvailableParticipantStillHoldsTransactionBack) {
    EndOfTransactionAggregator aggregator(getExpCtx());
    aggregator.setIsShardAvailableFn([](const ShardId&) { return true; });

    ASSERT_FALSE(track(aggregator, makeRecord("shardA", Timestamp(100, 1))));
    ASSERT_EQ(aggregator.size(), 1UL);

    auto completed = track(aggregator, makeRecord("shardB", Timestamp(100, 2)));
    ASSERT_TRUE(completed);
    ASSERT_TRUE(completed->removedShards.empty());
}

}  // namespace
}  // namespace mongo
