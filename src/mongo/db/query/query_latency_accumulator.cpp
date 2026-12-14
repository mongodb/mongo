// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/query_latency_accumulator.h"

#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/query/latency_histogram_metric.h"
#include "mongo/db/query/query_lifespan.h"
#include "mongo/db/topology/cluster_role.h"

#include <fmt/format.h>

namespace mongo {

namespace {
auto getQueryLatencyAccumulator = QueryLifespan::declareOpCtxDecoration<QueryLatencyAccumulator>();

using QueryLatencyMetrics = LatencyHistogramMetric;

QueryLatencyMetrics& makeQueryLatencyMetrics(std::string_view strategyName) {
    return *CustomMetricBuilder<QueryLatencyMetrics>{fmt::format("queryLatencies.{}", strategyName)}
                .setRole(ClusterRole::ShardServer);
}

// Register metrics for all plan selection strategies.
QueryLatencyMetrics& multiPlannerMetrics = makeQueryLatencyMetrics("multiPlanner");
QueryLatencyMetrics& costBasedMetrics = makeQueryLatencyMetrics("costBased");
QueryLatencyMetrics& singlePlanMetrics = makeQueryLatencyMetrics("singlePlan");
QueryLatencyMetrics& cachedPlanMetrics = makeQueryLatencyMetrics("cachedPlan");
QueryLatencyMetrics& joinOptimizationMetrics = makeQueryLatencyMetrics("joinOptimization");
QueryLatencyMetrics& joinCachedPlanMetrics = makeQueryLatencyMetrics("joinCachedPlan");
QueryLatencyMetrics& expressMetrics = makeQueryLatencyMetrics("express");

// No default case: a new PlanSelectionStrategy fails to compile until it names its metrics.
QueryLatencyMetrics& queryLatencyMetricsFor(PlanSelectionStrategy strategy) {
    switch (strategy) {
        case PlanSelectionStrategy::kMultiPlanner:
            return multiPlannerMetrics;
        case PlanSelectionStrategy::kCostBasedRanker:
            return costBasedMetrics;
        case PlanSelectionStrategy::kSinglePlan:
            return singlePlanMetrics;
        case PlanSelectionStrategy::kCachedPlan:
            return cachedPlanMetrics;
        case PlanSelectionStrategy::kJoinOptimization:
            return joinOptimizationMetrics;
        case PlanSelectionStrategy::kJoinCachedPlan:
            return joinCachedPlanMetrics;
        case PlanSelectionStrategy::kExpress:
            return expressMetrics;
    }
    MONGO_UNREACHABLE_TASSERT(12765301);
}
}  // namespace

QueryLatencyAccumulator& QueryLatencyAccumulator::get(OperationContext* opCtx) {
    return getQueryLatencyAccumulator(opCtx);
}

QueryLatencyAccumulator::~QueryLatencyAccumulator() {
    // One measurement per logical query. Skipped when excluded, when plan selection never ran (no
    // strategy), or when no time was recorded.
    if (_excluded || !_strategy || _total <= Microseconds{0}) {
        return;
    }
    queryLatencyMetricsFor(*_strategy).record(_total);
}

void QueryLatencyAccumulator::recordStrategy(PlanSelectionStrategy strategy) {
    if (!_strategy) {
        _strategy = strategy;
    }
}

void QueryLatencyAccumulator::addLatency(Microseconds elapsed) {
    if (_excluded || !_strategy) {
        return;
    }
    _total += elapsed;
}

void QueryLatencyAccumulator::exclude() {
    _excluded = true;
}

}  // namespace mongo
