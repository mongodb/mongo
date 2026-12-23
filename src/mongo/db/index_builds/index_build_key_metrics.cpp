// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/index_builds/index_build_key_metrics.h"

#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/otel/metrics/metric_unit.h"
#include "mongo/otel/metrics/metrics_counter.h"
#include "mongo/otel/metrics/metrics_service.h"
#include "mongo/util/assert_util.h"

#include <string_view>
#include <tuple>

#include <fmt/format.h>

namespace mongo::index_builds {
namespace {

otel::metrics::AttributeDefinition<std::string_view> makeIndexBuildPhaseAttribute() {
    return {.name = "phase",
            .values = {idl::serialize(IndexBuildPhaseEnum::kCollectionScan),
                       idl::serialize(IndexBuildPhaseEnum::kBulkLoad),
                       idl::serialize(IndexBuildPhaseEnum::kDrainWrites)}};
}

auto& keysProcessedCounter =
    otel::metrics::MetricsService::instance().createInt64Counter<std::string_view>(
        otel::metrics::MetricNames::kIndexBuildKeysProcessed,
        "Total number of index keys processed during index builds",
        otel::metrics::MetricUnit::kCount,
        makeIndexBuildPhaseAttribute(),
        otel::metrics::CounterOptions{
            .serverStatusOptions =
                otel::metrics::ServerStatusOptions{.dottedPath = "indexBuilds.keysProcessed",
                                                   .role = ClusterRole::None},
            .reportingPolicy = otel::metrics::ReportingPolicy::kUnconditionally});

auto& bytesProcessedCounter =
    otel::metrics::MetricsService::instance().createInt64Counter<std::string_view>(
        otel::metrics::MetricNames::kIndexBuildBytesProcessed,
        "Total number of index key bytes processed during index builds",
        otel::metrics::MetricUnit::kBytes,
        makeIndexBuildPhaseAttribute(),
        otel::metrics::CounterOptions{
            .serverStatusOptions =
                otel::metrics::ServerStatusOptions{.dottedPath = "indexBuilds.bytesProcessed",
                                                   .role = ClusterRole::None},
            .reportingPolicy = otel::metrics::ReportingPolicy::kUnconditionally});

auto& indexBuildPhasesDurationCounter =
    otel::metrics::MetricsService::instance().createInt64Counter<std::string_view>(
        otel::metrics::MetricNames::kIndexBuildPhasesDuration,
        "The cumulative amount of time spent during index build phases.",
        otel::metrics::MetricUnit::kMicroseconds,
        makeIndexBuildPhaseAttribute(),
        otel::metrics::CounterOptions{
            .serverStatusOptions =
                otel::metrics::ServerStatusOptions{.dottedPath = "indexBuilds.phaseDurationMicros",
                                                   .role = ClusterRole::None},
            .reportingPolicy = otel::metrics::ReportingPolicy::kUnconditionally});

struct IndexBuildPhaseCounters {
    Counter64& keysProcessed;
    Counter64& bytesProcessed;
    Counter64& phaseDurationMicros;
};

/*
 * Create counters for the duration, number of bytes processed, and number of keys processed for a
 * given index build phase.
 */
IndexBuildPhaseCounters makePhaseSSCounters(std::string_view phaseField) {
    return {
        *MetricBuilder<Counter64>{fmt::format("indexBuilds.{}.keysProcessed", phaseField)},
        *MetricBuilder<Counter64>{fmt::format("indexBuilds.{}.bytesProcessed", phaseField)},
        *MetricBuilder<Counter64>{fmt::format("indexBuilds.{}.phaseDurationMicros", phaseField)},
    };
}

IndexBuildPhaseCounters collectionScanServerStatusCounters = makePhaseSSCounters("collectionScan");
IndexBuildPhaseCounters bulkLoadServerStatusCounters = makePhaseSSCounters("bulkLoad");
IndexBuildPhaseCounters drainWritesServerStatusCounters = makePhaseSSCounters("drainWrites");

IndexBuildPhaseCounters& ssCountersForPhase(IndexBuildPhaseEnum phase) {
    switch (phase) {
        case IndexBuildPhaseEnum::kCollectionScan:
            return collectionScanServerStatusCounters;
        case IndexBuildPhaseEnum::kBulkLoad:
            return bulkLoadServerStatusCounters;
        case IndexBuildPhaseEnum::kDrainWrites:
            return drainWritesServerStatusCounters;
        case IndexBuildPhaseEnum::kInitialized:
            break;
    }
    MONGO_UNREACHABLE;
}

constexpr int32_t kMetricUpdateIntervalKeyCount = 1000;
constexpr int32_t kMetricUpdateIntervalBytes = 1024 * 1024;  // 1 MiB

}  // namespace

void updatePhaseStats(IndexBuildPhaseEnum phase,
                      int64_t keysProcessed,
                      int64_t bytesProcessed,
                      int64_t durationMicros) {
    auto attr = std::tuple{idl::serialize(phase)};
    keysProcessedCounter.add(keysProcessed, attr);
    bytesProcessedCounter.add(bytesProcessed, attr);
    indexBuildPhasesDurationCounter.add(durationMicros, attr);

    auto& serverStatusCounters = ssCountersForPhase(phase);
    serverStatusCounters.keysProcessed.increment(keysProcessed);
    serverStatusCounters.bytesProcessed.increment(bytesProcessed);
    serverStatusCounters.phaseDurationMicros.increment(durationMicros);
}

void updateProcessedMetrics(IndexBuildPhaseEnum phase,
                            const Timer& timer,
                            int64_t* const keysCounted,
                            int64_t* const bytesCounted,
                            Microseconds* const durationLastUpdated,
                            bool force) {
    if (force || *keysCounted >= kMetricUpdateIntervalKeyCount ||
        *bytesCounted >= kMetricUpdateIntervalBytes) {
        auto timeElapsed = timer.elapsed();
        updatePhaseStats(phase,
                         *keysCounted,
                         *bytesCounted,
                         durationCount<Microseconds>(timeElapsed - *durationLastUpdated));
        *durationLastUpdated = timeElapsed;
        *keysCounted = 0;
        *bytesCounted = 0;
    }
}

}  // namespace mongo::index_builds
