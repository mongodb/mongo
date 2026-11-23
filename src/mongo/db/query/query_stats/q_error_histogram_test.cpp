// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/query_stats/q_error_histogram.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/query/query_stats/q_error_histogram_sink.h"
#include "mongo/stdx/thread.h"
#include "mongo/unittest/unittest.h"

#include <cmath>
#include <limits>
#include <vector>

namespace mongo::query_stats {
namespace {

TEST(QErrorMetricHistogramTest, ComputeQErrorIsSymmetricAndAtLeastOne) {
    ASSERT_EQ(computeQError(10.0, 10.0), 1.0);
    ASSERT_EQ(computeQError(10.0, 20.0), 2.0);
    ASSERT_EQ(computeQError(20.0, 10.0), 2.0);
    ASSERT_EQ(computeQError(0.0, 0.0), 1.0);
    ASSERT_TRUE(std::isinf(computeQError(0.0, 5.0)));
    ASSERT_TRUE(std::isinf(computeQError(5.0, 0.0)));
    // Negative inputs are treated as zero.
    ASSERT_EQ(computeQError(-1.0, -1.0), 1.0);
    ASSERT_TRUE(std::isinf(computeQError(-1.0, 5.0)));
}

TEST(QErrorMetricHistogramTest, ComputeQErrorOfTwoInfiniteValuesIsNaN) {
    // Pin the current arithmetic: inf/inf is NaN. The histogram places that in the overflow bucket.
    ASSERT_TRUE(std::isnan(computeQError(std::numeric_limits<double>::infinity(),
                                         std::numeric_limits<double>::infinity())));
}

TEST(QErrorMetricHistogramTest, RecordPlacesValuesInTheExpectedBucket) {
    QErrorMetricHistogram histogram;
    ASSERT_TRUE(histogram.empty());

    // One value per bucket, in bucket order: below 1, then each bound in turn.
    const std::vector<double> values{0.5, 1.0, 1.1, 1.25, 1.5, 2.0, 3.0, 5.0, 10.0, 100.0, 1000.0};
    ASSERT_EQ(values.size(), QErrorMetricHistogram::kNumBuckets);
    for (double value : values) {
        histogram.record(value);
    }
    ASSERT_FALSE(histogram.empty());
    for (size_t i = 0; i < QErrorMetricHistogram::kNumBuckets; ++i) {
        ASSERT_EQ(histogram.count(i), 1u) << "bucket " << i;
    }
}

TEST(QErrorMetricHistogramTest, RecordPlacesBoundaryAndExtremeValuesCorrectly) {
    QErrorMetricHistogram histogram;
    histogram.record(1.0999);                                    // -> "1"
    histogram.record(999.9);                                     // -> "100"
    histogram.record(std::numeric_limits<double>::infinity());   // -> "1000"
    histogram.record(std::numeric_limits<double>::quiet_NaN());  // -> "1000"

    ASSERT_EQ(histogram.count(1), 1u);
    ASSERT_EQ(histogram.count(QErrorMetricHistogram::kNumBuckets - 2), 1u);
    ASSERT_EQ(histogram.count(QErrorMetricHistogram::kNumBuckets - 1), 2u);
}

TEST(QErrorMetricHistogramTest, AddIsBucketWise) {
    QErrorMetricHistogram a;
    QErrorMetricHistogram b;
    a.record(1.0);
    a.record(2.0);
    b.record(2.0);

    a.add(b);
    ASSERT_EQ(a.count(1), 1u);
    ASSERT_EQ(a.count(5), 2u);

    // Adding an empty histogram changes nothing.
    QErrorMetricHistogram empty;
    a.add(empty);
    ASSERT_EQ(a.count(1), 1u);
    ASSERT_EQ(a.count(5), 2u);
    ASSERT_TRUE(empty.empty());
}

TEST(QErrorMetricHistogramTest, SerializationOmitsEmptyBucketsAndHistograms) {
    QErrorHistograms histograms;
    ASSERT_TRUE(histograms.empty());
    ASSERT_BSONOBJ_EQ(histograms.toBSON(), BSONObj{});

    histograms.histogram(QErrorMetric::kIxScanKeys).record(2.0);
    ASSERT_FALSE(histograms.empty());

    const auto obj = histograms.toBSON();
    ASSERT_BSONOBJ_EQ(obj, BSON("ixscanKeys" << BSON("2" << 1LL)));
}

TEST(QErrorMetricHistogramTest, SerializationNamesEveryMetric) {
    QErrorHistograms histograms;
    for (size_t i = 0; i < kNumQErrorMetrics; ++i) {
        histograms.histogram(static_cast<QErrorMetric>(i)).record(1.0);
    }
    const auto obj = histograms.toBSON();
    ASSERT_EQ(static_cast<size_t>(obj.nFields()), kNumQErrorMetrics);
    for (size_t i = 0; i < kNumQErrorMetrics; ++i) {
        const auto name = toQErrorMetricName(static_cast<QErrorMetric>(i));
        ASSERT_TRUE(obj.hasField(std::string{name})) << name;
    }
}

TEST(QErrorMetricHistogramTest, CountsSaturateRatherThanWrap) {
    QErrorMetricHistogram histogram;
    QErrorMetricHistogram huge;
    // Fill one bucket to the maximum by repeated doubling, which saturates on the last add.
    huge.record(1.0);
    for (int i = 0; i < 64; ++i) {
        huge.add(huge);
    }
    ASSERT_EQ(huge.count(1), std::numeric_limits<uint64_t>::max());

    histogram.add(huge);
    histogram.add(huge);
    ASSERT_EQ(histogram.count(1), std::numeric_limits<uint64_t>::max());

    histogram.record(1.0);
    ASSERT_EQ(histogram.count(1), std::numeric_limits<uint64_t>::max());

    // A saturated count must still serialize as a positive BSON int64.
    const auto obj = histogram.toBSON();
    ASSERT_EQ(obj["1"].Long(), std::numeric_limits<int64_t>::max());
}

TEST(QErrorMetricHistogramTest, QErrorHistogramsAddMergesEachMetricBucketWise) {
    QErrorHistograms a;
    QErrorHistograms b;
    a.histogram(QErrorMetric::kIxScanKeys).record(2.0);
    a.histogram(QErrorMetric::kFetchDocs).record(1.0);
    b.histogram(QErrorMetric::kIxScanKeys).record(3.0);
    b.histogram(QErrorMetric::kIxScanKeys).record(2.0);

    a.add(b);

    // "2" and "3" are buckets 5 and 6; both are counted for kIxScanKeys only.
    ASSERT_EQ(a.histogram(QErrorMetric::kIxScanKeys).count(5), 2u);
    ASSERT_EQ(a.histogram(QErrorMetric::kIxScanKeys).count(6), 1u);
    ASSERT_EQ(a.histogram(QErrorMetric::kFetchDocs).count(1), 1u);

    // Adding empty histograms changes nothing.
    a.add(QErrorHistograms{});
    ASSERT_EQ(a.histogram(QErrorMetric::kIxScanKeys).count(5), 2u);
    ASSERT_EQ(a.histogram(QErrorMetric::kIxScanKeys).count(6), 1u);
}

/** A sink for a query that has exactly one publisher, which is the only publishable shape. */
QErrorHistograms makeContribution(QErrorMetric metric, double qError) {
    QErrorHistograms contribution;
    contribution.histogram(metric).record(qError);
    return contribution;
}

TEST(QErrorHistogramSinkTest, SnapshotIsAbsentUntilSomethingIsCommitted) {
    QErrorHistogramSink sink;
    sink.onQueryStatsKeyRegistered();
    ASSERT_FALSE(sink.snapshot());

    // Committing nothing leaves the sink untouched, so an empty contribution cannot turn an
    // absent snapshot into a present-but-empty one.
    sink.commit(QErrorHistograms{});
    ASSERT_FALSE(sink.snapshot());
}

TEST(QErrorHistogramSinkTest, SnapshotIsAbsentWithoutExactlyOnePublisher) {
    const auto contribution = makeContribution(QErrorMetric::kCollScanDocs, 1.0);

    // A query nobody publishes - not sampled for query stats - has nothing to report.
    QErrorHistogramSink unsampled;
    unsampled.commit(contribution);
    ASSERT_FALSE(unsampled.snapshot());

    // A query two keys would publish - a batched write, or a nested command that registered its
    // own key on the parent's lifespan - must not have its total credited to either of them.
    QErrorHistogramSink shared;
    shared.onQueryStatsKeyRegistered();
    shared.onQueryStatsKeyRegistered();
    shared.commit(contribution);
    ASSERT_FALSE(shared.snapshot());
}

TEST(QErrorHistogramSinkTest, SnapshotIsAbsentWithSiblingCursors) {
    const auto contribution = makeContribution(QErrorMetric::kCollScanDocs, 1.0);

    // One cursor is the ordinary case and publishes.
    QErrorHistogramSink single;
    single.onQueryStatsKeyRegistered();
    single.onCursorRegistered();
    single.commit(contribution);
    ASSERT_TRUE(single.snapshot());

    // With siblings, the one cursor holding the key can be disposed while another is still
    // contributing, so the total it would publish is a biased subset.
    QErrorHistogramSink siblings;
    siblings.onQueryStatsKeyRegistered();
    siblings.onCursorRegistered();
    siblings.onCursorRegistered();
    siblings.commit(contribution);
    ASSERT_FALSE(siblings.snapshot());
}

TEST(QErrorHistogramSinkTest, SnapshotIsNonDestructiveAndCommitsAccumulate) {
    QErrorHistogramSink sink;
    sink.onQueryStatsKeyRegistered();

    const auto contribution = makeContribution(QErrorMetric::kCollScanDocs, 1.0);
    sink.commit(contribution);

    auto first = sink.snapshot();
    ASSERT_TRUE(first);
    ASSERT_EQ(first->histogram(QErrorMetric::kCollScanDocs).count(1), 1u);

    // Reading again returns the same data: there is no drain.
    auto second = sink.snapshot();
    ASSERT_TRUE(second);
    ASSERT_EQ(second->histogram(QErrorMetric::kCollScanDocs).count(1), 1u);

    // A second contributor adds to the same total rather than replacing it.
    sink.commit(contribution);
    auto third = sink.snapshot();
    ASSERT_TRUE(third);
    ASSERT_EQ(third->histogram(QErrorMetric::kCollScanDocs).count(1), 2u);
}

TEST(QErrorHistogramSinkTest, ConcurrentCommitsLoseNoObservations) {
    QErrorHistogramSink sink;
    sink.onQueryStatsKeyRegistered();

    const auto contribution = makeContribution(QErrorMetric::kFetchDocs, 3.0);

    constexpr size_t kThreads = 4;
    constexpr size_t kCommitsPerThread = 500;
    std::vector<stdx::thread> threads;
    threads.reserve(kThreads);
    for (size_t i = 0; i < kThreads; ++i) {
        threads.emplace_back([&] {
            for (size_t j = 0; j < kCommitsPerThread; ++j) {
                sink.commit(contribution);
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }

    auto snapshot = sink.snapshot();
    ASSERT_TRUE(snapshot);
    ASSERT_EQ(snapshot->histogram(QErrorMetric::kFetchDocs).count(6), kThreads * kCommitsPerThread);
}

}  // namespace
}  // namespace mongo::query_stats
