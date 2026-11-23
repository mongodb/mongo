// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/query_stats/q_error_histogram.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/server_options.h"
#include "mongo/db/version_context.h"
#include "mongo/util/assert_util.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace mongo::query_stats {
namespace {

/** Adds 'count' to '*bucket', clamping at the maximum representable count. */
void saturatingAdd(uint64_t* bucket, uint64_t count) {
    *bucket = (*bucket > std::numeric_limits<uint64_t>::max() - count)
        ? std::numeric_limits<uint64_t>::max()
        : *bucket + count;
}

}  // namespace

std::string_view toQErrorMetricName(QErrorMetric metric) {
    switch (metric) {
        case QErrorMetric::kCollScanDocs:
            return "collscanDocs";
        case QErrorMetric::kIxScanDocs:
            return "ixscanDocs";
        case QErrorMetric::kIxScanKeys:
            return "ixscanKeys";
        case QErrorMetric::kIxScanSeeks:
            return "ixscanSeeks";
        case QErrorMetric::kFetchDocs:
            return "fetchDocs";
        case QErrorMetric::kNumMetrics:
            break;
    }
    MONGO_UNREACHABLE_TASSERT(13700100);
}

size_t QErrorMetricHistogram::bucketFor(double qError) {
    // A NaN compares false against every bound, so it would otherwise land in bucket 0 alongside
    // genuinely tiny values. Put it in the overflow bucket instead: a q-error that cannot be
    // computed is unbounded error, not zero error.
    if (std::isnan(qError)) {
        return kNumBuckets - 1;
    }
    // 'kQErrorBounds' is tiny and sorted; a linear scan from the top is both correct and faster
    // than a binary search here.
    for (size_t i = kQErrorBounds.size(); i > 0; --i) {
        if (qError >= kQErrorBounds[i - 1]) {
            return i;
        }
    }
    return 0;
}

void QErrorMetricHistogram::record(double qError) {
    saturatingAdd(&_buckets[bucketFor(qError)], 1);
}

void QErrorMetricHistogram::add(const QErrorMetricHistogram& other) {
    for (size_t i = 0; i < kNumBuckets; ++i) {
        saturatingAdd(&_buckets[i], other._buckets[i]);
    }
}

bool QErrorMetricHistogram::empty() const {
    return std::all_of(_buckets.begin(), _buckets.end(), [](uint64_t count) { return count == 0; });
}

BSONObj QErrorMetricHistogram::toBSON() const {
    BSONObjBuilder builder;
    for (size_t i = 0; i < kNumBuckets; ++i) {
        if (_buckets[i] != 0) {
            // Counts saturate at uint64_t's maximum, which is not representable as a BSON int64.
            // Clamp to the largest value that is, rather than emitting a negative count.
            builder.append(kQErrorBucketNames[i],
                           static_cast<long long>(std::min<uint64_t>(
                               _buckets[i], std::numeric_limits<int64_t>::max())));
        }
    }
    return builder.obj();
}

void QErrorHistograms::add(const QErrorHistograms& other) {
    for (size_t i = 0; i < kNumQErrorMetrics; ++i) {
        histograms[i].add(other.histograms[i]);
    }
}

bool QErrorHistograms::empty() const {
    return std::all_of(histograms.begin(),
                       histograms.end(),
                       [](const QErrorMetricHistogram& histogram) { return histogram.empty(); });
}

BSONObj QErrorHistograms::toBSON() const {
    BSONObjBuilder builder;
    for (size_t i = 0; i < kNumQErrorMetrics; ++i) {
        if (!histograms[i].empty()) {
            builder.append(toQErrorMetricName(static_cast<QErrorMetric>(i)),
                           histograms[i].toBSON());
        }
    }
    return builder.obj();
}

double computeQError(double estimated, double actual) {
    if (estimated <= 0.0 && actual <= 0.0) {
        return 1.0;
    }
    if (estimated <= 0.0 || actual <= 0.0) {
        return std::numeric_limits<double>::infinity();
    }
    return std::max(actual / estimated, estimated / actual);
}

bool qErrorHistogramsEnabled(OperationContext* opCtx) {
    if (!feature_flags::gFeatureFlagQueryStatsQErrorHistogram.checkEnabled()) {
        return false;
    }
    // The histograms are published inside the '$queryStats' costBasedRanker subsection, which is
    // itself FCV-gated. Reading the same gate here - with the same operation FCV that the
    // '$queryStats' stage uses - keeps collection and output from disagreeing.
    return feature_flags::gFeatureFlagQueryStatsCBRMetrics.isEnabledUseLastLTSFCVWhenUninitialized(
        VersionContext::getDecoration(opCtx),
        serverGlobalParams.featureCompatibility.acquireFCVSnapshot());
}

}  // namespace mongo::query_stats
