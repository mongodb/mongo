// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonobj.h"
#include "mongo/util/modules.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace mongo {
class OperationContext;
}  // namespace mongo

namespace mongo::query_stats {

using namespace std::literals;

/**
 * One metric per cardinality CBR estimates for a scan:
 *   - collection scans (including clustered scans and scans with filters): documents produced,
 *   - index scans: documents produced ('outCE'), keys scanned ('inCE'), seeks ('indexSeekCE'),
 *   - fetch (with filters): documents produced.
 */
enum class QErrorMetric : size_t {
    kCollScanDocs = 0,
    kIxScanDocs,
    kIxScanKeys,
    kIxScanSeeks,
    kFetchDocs,
    kNumMetrics,
};

inline constexpr size_t kNumQErrorMetrics = static_cast<size_t>(QErrorMetric::kNumMetrics);

/** The field name under which 'metric's histogram is serialized. */
std::string_view toQErrorMetricName(QErrorMetric metric);

/**
 * Bucket boundaries, derived by evaluating SyntheticBenchmarks with CBR forced on. A q-error is
 * placed in the last bucket whose boundary it is greater than or equal to.
 */
inline constexpr std::array kQErrorBounds{1.0, 1.1, 1.25, 1.5, 2.0, 3.0, 5.0, 10.0, 100.0, 1000.0};

/**
 * Wire labels, one per bucket. Each label is the lower bound of its [lower, upper) bucket; "lt1"
 * is the (-inf, 1) bucket, which a well-formed q-error never falls into but which exists so that
 * the bucket list is total.
 */
inline constexpr std::array kQErrorBucketNames{
    "lt1"sv, "1"sv, "1.1"sv, "1.25"sv, "1.5"sv, "2"sv, "3"sv, "5"sv, "10"sv, "100"sv, "1000"sv};

/**
 * One q-error histogram: a fixed-size array of bucket counts and nothing else.
 *
 * The type deliberately owns no heap memory. Several of these are embedded by value in a
 * QueryStatsEntry, so 'sizeof(QueryStatsEntry)' alone accounts for their cost and the query-stats
 * store's budget for an entry cannot drift as the entry is updated or as a feature flag is
 * toggled.
 */
class QErrorMetricHistogram {
public:
    static constexpr size_t kNumBuckets = kQErrorBucketNames.size();
    static_assert(kNumBuckets == kQErrorBounds.size() + 1);

    /** Adds one observation. Counts saturate rather than wrap. */
    void record(double qError);

    /** Adds 'other's counts bucket-wise. Counts saturate rather than wrap. */
    void add(const QErrorMetricHistogram& other);

    bool empty() const;

    uint64_t count(size_t bucket) const {
        return _buckets.at(bucket);
    }

    const std::array<uint64_t, kNumBuckets>& counts() const {
        return _buckets;
    }

    /** Serializes the non-zero buckets; an empty histogram serializes to an empty object. */
    BSONObj toBSON() const;

private:
    /** The index of the bucket 'qError' belongs to. NaN is treated as the overflow bucket. */
    static size_t bucketFor(double qError);

    std::array<uint64_t, kNumBuckets> _buckets{};
};

/** One histogram per QErrorMetric, by value. */
struct QErrorHistograms {
    QErrorMetricHistogram& histogram(QErrorMetric metric) {
        return histograms[static_cast<size_t>(metric)];
    }
    const QErrorMetricHistogram& histogram(QErrorMetric metric) const {
        return histograms[static_cast<size_t>(metric)];
    }

    void add(const QErrorHistograms& other);
    bool empty() const;

    /** Serializes the non-empty histograms; empty 'QErrorHistograms' serialize to an empty object.
     */
    BSONObj toBSON() const;

    std::array<QErrorMetricHistogram, kNumQErrorMetrics> histograms{};
};

/**
 * qError = 1 when both values are zero, +inf when exactly one of them is zero, and
 * max(actual/estimated, estimated/actual) otherwise. Negative inputs are treated as zero.
 */
double computeQError(double estimated, double actual);

/**
 * Whether q-error histograms are enabled for 'opCtx'. The decision combines the q-error feature
 * flag with the CBR-metrics flag that gates the '$queryStats' subsection the histograms live in,
 * and honors any operation FCV pinned on 'opCtx'.
 *
 * This is the only place the live feature state is consulted. It is read exactly twice per query:
 * once when the planner decides whether to retain the stage-to-node mapping, and once when the
 * plan's recorder is built. Everything downstream of the recorder - execution, getMore, cursor
 * teardown and publication - uses the decision captured in the recorder, so a flag or FCV change
 * mid-query cannot make two parts of the same query disagree.
 */
bool qErrorHistogramsEnabled(OperationContext* opCtx);

}  // namespace mongo::query_stats
