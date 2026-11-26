// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/agg/change_stream_end_of_transaction_stage.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/exec/document_value/document_value_test_util.h"
#include "mongo/db/pipeline/aggregation_context_fixture.h"
#include "mongo/db/pipeline/resume_token.h"
#include "mongo/db/session/logical_session_id_helpers.h"
#include "mongo/unittest/unittest.h"

namespace mongo {
namespace {

using exec::agg::EndOfTransactionAggregator;
using exec::agg::EndOfTransactionControlEvent;

const ShardId kShard0{"shard0"};
const ShardId kShard1{"shard1"};

// Builds an accounting control event for 'shardId', committing at 'clusterTime', whose scope covers
// the two-shard collection "testdb.coll".
EndOfTransactionControlEvent makeControlEvent(const ShardId& shardId,
                                              Timestamp clusterTime,
                                              const LogicalSessionId& lsid) {
    EndOfTransactionControlEvent event;
    event.clusterTime = clusterTime;
    event.wallTime = Date_t::now();
    event.lsid = lsid;
    event.txnNumber = 0;
    event.commitTimestamp = Timestamp(1, 1);
    event.scopes.shardId = shardId;
    event.scopes.collectionParticipants["testdb.coll"] = {kShard0, kShard1};
    event.scopes.clusterParticipants = {kShard0, kShard1};
    return event;
}

// Builds the sort key (resume token) that an endOfTransaction accounting control event carries.
// 'identity' distinguishes tokens that share a cluster time, so a larger value sorts later.
Value makeSortKey(Timestamp clusterTime, long long identity = 0) {
    const ResumeTokenData data{
        clusterTime,
        ResumeTokenData::kDefaultTokenVersion,
        kEndOfTransactionTxnOpIndex,
        boost::none,
        Value(BSON("opType" << "endOfTransaction" << "txnNumber" << identity))};
    return Value(ResumeToken(data).toDocument());
}

class EndOfTransactionAggregatorTest : public AggregationContextFixture {
public:
    EndOfTransactionAggregatorTest()
        : AggregationContextFixture(NamespaceString::createNamespaceString_forTest("testdb.coll")) {
    }
};

// A transaction's accounting records are not guaranteed to arrive in ascending clusterTime order.
// The aggregator must use the record with the largest commit-entry timestamp as the completing
// record so the synthesized event sorts at or after the resume point; using the last-observed
// (smaller) record would suppress a live event.
TEST_F(EndOfTransactionAggregatorTest,
       CompletingRecordIsLargestClusterTimeWhenHigherRecordArrivesFirst) {
    EndOfTransactionAggregator aggregator(getExpCtx());
    const LogicalSessionId lsid = makeLogicalSessionIdForTest();

    // The higher-timestamped record arrives first and does not complete the transaction.
    auto higher = makeControlEvent(kShard0, Timestamp(20, 1), lsid);
    const Value higherSortKey = makeSortKey(Timestamp(20, 1));
    ASSERT_FALSE(aggregator.tryCompleteTransaction(higher, higherSortKey).has_value());

    // The lower-timestamped record arrives second and completes the transaction. The completing
    // record must remain the higher one, and its sort key must be the one returned.
    auto lower = makeControlEvent(kShard1, Timestamp(10, 1), lsid);
    const Value lowerSortKey = makeSortKey(Timestamp(10, 1));
    auto completed = aggregator.tryCompleteTransaction(lower, lowerSortKey);
    ASSERT_TRUE(completed.has_value());
    ASSERT_EQ(Timestamp(20, 1), completed->record.clusterTime);
    ASSERT_VALUE_EQ(higherSortKey, completed->sortKey);
}

// The symmetric case: records arrive in ascending order and the completing record is the last one.
TEST_F(EndOfTransactionAggregatorTest,
       CompletingRecordIsLargestClusterTimeWhenLowerRecordArrivesFirst) {
    EndOfTransactionAggregator aggregator(getExpCtx());
    const LogicalSessionId lsid = makeLogicalSessionIdForTest();

    auto lower = makeControlEvent(kShard0, Timestamp(10, 1), lsid);
    ASSERT_FALSE(
        aggregator.tryCompleteTransaction(lower, makeSortKey(Timestamp(10, 1))).has_value());

    auto higher = makeControlEvent(kShard1, Timestamp(20, 1), lsid);
    const Value higherSortKey = makeSortKey(Timestamp(20, 1));
    auto completed = aggregator.tryCompleteTransaction(higher, higherSortKey);
    ASSERT_TRUE(completed.has_value());
    ASSERT_EQ(Timestamp(20, 1), completed->record.clusterTime);
    ASSERT_VALUE_EQ(higherSortKey, completed->sortKey);
}

// When two records of a transaction share a cluster time, the completing record is the one with the
// larger stream position, so the choice does not depend on arrival order and cannot suppress a live
// event.
TEST_F(EndOfTransactionAggregatorTest, CompletingRecordIsLargerSortKeyAtEqualClusterTime) {
    const Timestamp t0(20, 1);
    const Value lowerSortKey = makeSortKey(t0, /*identity=*/1);
    const Value higherSortKey = makeSortKey(t0, /*identity=*/2);

    // The higher sort key arrives first.
    {
        EndOfTransactionAggregator aggregator(getExpCtx());
        const LogicalSessionId lsid = makeLogicalSessionIdForTest();
        ASSERT_FALSE(
            aggregator.tryCompleteTransaction(makeControlEvent(kShard0, t0, lsid), higherSortKey)
                .has_value());
        auto completed =
            aggregator.tryCompleteTransaction(makeControlEvent(kShard1, t0, lsid), lowerSortKey);
        ASSERT_TRUE(completed.has_value());
        ASSERT_VALUE_EQ(higherSortKey, completed->sortKey);
    }

    // The lower sort key arrives first; the completing record is unchanged.
    {
        EndOfTransactionAggregator aggregator(getExpCtx());
        const LogicalSessionId lsid = makeLogicalSessionIdForTest();
        ASSERT_FALSE(
            aggregator.tryCompleteTransaction(makeControlEvent(kShard0, t0, lsid), lowerSortKey)
                .has_value());
        auto completed =
            aggregator.tryCompleteTransaction(makeControlEvent(kShard1, t0, lsid), higherSortKey);
        ASSERT_TRUE(completed.has_value());
        ASSERT_VALUE_EQ(higherSortKey, completed->sortKey);
    }
}

}  // namespace
}  // namespace mongo
