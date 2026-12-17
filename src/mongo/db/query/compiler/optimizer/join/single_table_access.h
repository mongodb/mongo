// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/op_debug.h"
#include "mongo/db/query/compiler/optimizer/join/fallback_reason.h"
#include "mongo/db/query/compiler/optimizer/join/join_graph.h"
#include "mongo/db/query/compiler/optimizer/join/join_reordering_context.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/db/query/query_planner_params.h"
#include "mongo/util/modules.h"

#pragma once

namespace mongo::join_ordering {

/**
 * Constructor for sampling estimators per collection access. 'joinExpCtx' carries non-array path
 * learnings for all fields checked during join optimization, enabling the PathArraynessChecker to
 * detect arrayness changes during sampling yields. Records the time spent acquiring samples in
 * 'metrics.samplingTimeMicros'.
 */
SamplingEstimatorMap makeSamplingEstimators(
    const MultipleCollectionAccessor& collections,
    const JoinGraph& model,
    PlanYieldPolicy::YieldPolicy yieldPolicy,
    const boost::intrusive_ptr<ExpressionContext>& joinExpCtx,
    OpDebug::JoinOptimizationMetrics::PlanEnumerationMetrics& metrics);

/**
 * Given a JoinGraph 'model' where each node links to a CanonicalQuery and a map of
 * 'SamplingEstimators' keyed by namespace, for each query this function invokes the plan
 * enumerator and uses cost-based ranking (CBR) with sampling-based cardinality estimation. It
 * returns a 'SingleTableAccessPlansResult' containing the winning QuerySolution for each query,
 * an 'EstimateMap' with cardinality and cost estimates for every QSN in the winning plans, and
 * per-NodeId summaries of each winning plan (root output cardinality and CBR CPU cost) plus the
 * catalog-reported cardinality of each base collection. Records the time spent planning in
 * 'metrics.planEnumerationMetrics->cbrPlanningTimeMicros', even if planning fails, and records
 * 'metrics.fallbackReason' on every failure. 'baseOptions' are QueryPlannerParams options (e.g.
 * IGNORE_QUERY_SETTINGS) that are applied to every table's planning in addition to the defaults
 * chosen by this function.
 */
StatusWith<SingleTableAccessPlansResult> singleTableAccessPlans(
    OperationContext* opCtx,
    const MultipleCollectionAccessor& collections,
    const JoinGraph& model,
    const SamplingEstimatorMap& samplingEstimators,
    OpDebug::JoinOptimizationMetrics& metrics,
    size_t baseOptions = QueryPlannerParams::DEFAULT);

}  // namespace mongo::join_ordering
