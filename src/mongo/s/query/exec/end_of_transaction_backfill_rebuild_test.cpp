// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/s/query/exec/end_of_transaction_backfill_rebuild.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/json.h"
#include "mongo/db/change_stream_metrics_util.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/query/client_cursor/cursor_id.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"

namespace mongo {
namespace {

const NamespaceString kNss = NamespaceString::createNamespaceString_forTest("test.coll");

// If the rebuilt namespace or shard is gone, the nested aggregate returns an empty, already-closed
// result (cursor id 0, no resume token, no status) that the getMore treats as a closed cursor.
TEST(EndOfTransactionBackfillRebuildTest,
     ParseChangeStreamRebuildResponseAcceptsEmptyResultWithoutCommandStatus) {
    const BSONObj emptyResult =
        fromjson("{cursor: {id: NumberLong(0), ns: \"test.coll\", firstBatch: []}}");

    auto response = parseChangeStreamRebuildResponse(kNss, emptyResult);
    ASSERT_EQ(CursorId(0), response.getCursorId());
    ASSERT_FALSE(response.getPostBatchResumeToken().has_value());
    ASSERT_TRUE(response.getBatch().empty());
}

// A normal rebuild reply carries the command status and is parsed as usual.
TEST(EndOfTransactionBackfillRebuildTest, ParseChangeStreamRebuildResponseParsesNormalResult) {
    const BSONObj okResult =
        fromjson("{ok: 1, cursor: {id: NumberLong(0), ns: \"test.coll\", firstBatch: []}}");

    auto response = parseChangeStreamRebuildResponse(kNss, okResult);
    ASSERT_EQ(CursorId(0), response.getCursorId());
}

// A successful rebuild bumps the success counter.
TEST(EndOfTransactionBackfillRebuildTest, RecordSucceededBumpsSuccessCounter) {
    otel::metrics::OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        return;
    }

    ASSERT_EQ(0,
              capturer.readInt64Counter(
                  otel::metrics::MetricNames::kChangeStreamEndOfTransactionRebuildsSucceeded));
    change_stream::recordEndOfTransactionRebuildSucceeded();
    ASSERT_EQ(1,
              capturer.readInt64Counter(
                  otel::metrics::MetricNames::kChangeStreamEndOfTransactionRebuildsSucceeded));
}

// The latency sample is recorded independently of the outcome, so a failed partial rebuild still
// contributes its latency.
TEST(EndOfTransactionBackfillRebuildTest, RecordLatencyRecordsHistogramSample) {
    otel::metrics::OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        return;
    }

    constexpr int64_t kLatencyMicros = 12345;
    change_stream::recordEndOfTransactionRebuildLatency(kLatencyMicros);

    const auto histogram = capturer.readInt64Histogram(
        otel::metrics::MetricNames::kChangeStreamEndOfTransactionRebuildTimeMicros);
    ASSERT_EQ(uint64_t{1}, histogram.count);
    ASSERT_EQ(kLatencyMicros, histogram.sum);
    ASSERT_EQ(kLatencyMicros, histogram.min);
    ASSERT_EQ(kLatencyMicros, histogram.max);

    // Recording latency does not touch the success counter.
    ASSERT_EQ(0,
              capturer.readInt64Counter(
                  otel::metrics::MetricNames::kChangeStreamEndOfTransactionRebuildsSucceeded));
}

// Reaching the rebuild cap bumps only the failed counter.
TEST(EndOfTransactionBackfillRebuildTest, RecordFailedBumpsFailedCounter) {
    otel::metrics::OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        return;
    }

    ASSERT_EQ(0,
              capturer.readInt64Counter(
                  otel::metrics::MetricNames::kChangeStreamEndOfTransactionRebuildsFailed));
    change_stream::recordEndOfTransactionRebuildFailed();
    ASSERT_EQ(1,
              capturer.readInt64Counter(
                  otel::metrics::MetricNames::kChangeStreamEndOfTransactionRebuildsFailed));
}

// A further kickback resolves the in-flight rebuild before the next one starts. Both attempts
// resumed at the consumer's position, so each is a separate success with its own latency sample.
TEST(EndOfTransactionBackfillRebuildTest, TrackerCountsConsecutiveRebuildsAsSeparateSuccesses) {
    otel::metrics::OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        return;
    }

    // Histograms are registered lazily on the first record, so seed one before reading a baseline.
    change_stream::recordEndOfTransactionRebuildLatency(0);
    const auto succeededBefore = capturer.readInt64Counter(
        otel::metrics::MetricNames::kChangeStreamEndOfTransactionRebuildsSucceeded);
    const auto failedBefore = capturer.readInt64Counter(
        otel::metrics::MetricNames::kChangeStreamEndOfTransactionRebuildsFailed);
    const auto latencyCountBefore =
        capturer
            .readInt64Histogram(
                otel::metrics::MetricNames::kChangeStreamEndOfTransactionRebuildTimeMicros)
            .count;

    {
        EndOfTransactionBackfillRebuildTracker tracker;
        tracker.startRebuild(100);
        // The replacement hit a further kickback in its forward pass, at or after the consumer's
        // resume position: the first rebuild resumed and is a success.
        tracker.resolve(true);
        tracker.startRebuild(200);
        tracker.resolve(true);
    }

    ASSERT_EQ(succeededBefore + 2,
              capturer.readInt64Counter(
                  otel::metrics::MetricNames::kChangeStreamEndOfTransactionRebuildsSucceeded));
    ASSERT_EQ(failedBefore,
              capturer.readInt64Counter(
                  otel::metrics::MetricNames::kChangeStreamEndOfTransactionRebuildsFailed));
    ASSERT_EQ(latencyCountBefore + 2,
              capturer
                  .readInt64Histogram(
                      otel::metrics::MetricNames::kChangeStreamEndOfTransactionRebuildTimeMicros)
                  .count);
}

}  // namespace
}  // namespace mongo
