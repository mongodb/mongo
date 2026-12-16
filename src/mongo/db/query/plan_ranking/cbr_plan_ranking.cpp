// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/plan_ranking/cbr_plan_ranking.h"

#include "mongo/db/commands/server_status/histogram_server_status_metric.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/curop.h"
#include "mongo/db/query/compiler/ce/exact/exact_cardinality.h"
#include "mongo/db/query/compiler/ce/exact/exact_cardinality_impl.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats_estimator.h"
#include "mongo/db/query/compiler/ce/sampling/sampling_estimator.h"
#include "mongo/db/query/compiler/ce/sampling/sampling_estimator_impl.h"
#include "mongo/db/query/compiler/optimizer/cost_based_ranker/ce_utils.h"
#include "mongo/db/query/compiler/optimizer/cost_based_ranker/estimates.h"
#include "mongo/db/query/compiler/stats/stats_catalog.h"
#include "mongo/db/query/plan_ranking/plan_ranker_reason.h"
#include "mongo/db/query/planner_analysis.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/query/query_knobs/query_knob_configuration.h"
#include "mongo/db/server_options.h"
#include "mongo/db/stats/counters.h"
#include "mongo/db/version_context.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo {

namespace {
/**
 * Aggregation of the total number of microseconds spent in CBR.
 * This includes both sampling and ranking time.
 */
auto& microsTotal = *MetricBuilder<DurationCounter64<Microseconds>>{"query.cbr.micros"};

/**
 * Aggregation of the total number of microseconds spent sampling in CBR.
 */
auto& samplingMicrosTotal =
    *MetricBuilder<DurationCounter64<Microseconds>>{"query.cbr.samplingMicros"};

/**
 * Aggregation of the total number of invocations of CBR.
 */
auto& invocationCount = *MetricBuilder<Counter64>{"query.cbr.count"};

/**
 * Aggregation of the total number of candidate plans.
 */
auto& numPlansTotal = *MetricBuilder<Counter64>{"query.cbr.numPlans"};

/**
 * An element in this histogram is the number of microseconds spent in an invocation of CBR.
 * This includes both sampling and ranking time.
 */
auto& microsHistogram =
    *MetricBuilder<HistogramServerStatusMetric>{"query.cbr.histograms.micros"}.bind(
        HistogramServerStatusMetric::computeBounds<uint64_t>(11, 1024, 4));

/**
 * An element in this histogram is the number of microseconds spent sampling in an invocation of
 * CBR.
 */
auto& samplingMicrosHistogram =
    *MetricBuilder<HistogramServerStatusMetric>{"query.cbr.histograms.samplingMicros"}.bind(
        HistogramServerStatusMetric::computeBounds<uint64_t>(11, 1024, 4));

/**
 * An element in this histogram is the number of plans in the candidate set of an invocation of CBR.
 */
auto& numPlansHistogram =
    *MetricBuilder<HistogramServerStatusMetric>{"query.cbr.histograms.numPlans"}.bind(
        HistogramServerStatusMetric::computeBounds<uint64_t>(5, 2, 2));

}  // namespace

namespace {
bool isTriviallyEstimable(const CanonicalQuery& cq) {
    const auto pme = cq.getPrimaryMatchExpression();
    return pme->isTriviallyTrue() || pme->isTriviallyFalse();
}

/**
 * Returns a FieldStatsEstimator for the main collection of 'query' if persisted field statistics
 * are enabled, or nullptr otherwise. The estimator fetches the statistics lazily from the shared
 * StatsCatalog, which converts and caches them.
 */
std::unique_ptr<ce::FieldStatsEstimator> makeFieldStatsEstimator(
    OperationContext* opCtx,
    const CanonicalQuery& query,
    const MultipleCollectionAccessor& collections) {
    const bool enabled = feature_flags::gFeatureFlagPersistentStats.isEnabled(
                             VersionContext::getDecoration(opCtx),
                             serverGlobalParams.featureCompatibility.acquireFCVSnapshot()) &&
        query.getExpCtx()->getQueryKnobConfiguration().getEnablePersistentNDVStats();
    const CollectionPtr& collection = collections.getMainCollection();
    if (!enabled || !collection) {
        return nullptr;
    }

    auto& statsCatalog = stats::StatsCatalog::get(opCtx);
    const auto* collator = query.getCollator();
    auto singleLoader = [opCtx,
                         &statsCatalog,
                         dbName = collection->ns().dbName(),
                         uuid = collection->uuid(),
                         collator](std::string_view path) {
        return statsCatalog.getSingleFieldStats(opCtx, dbName, uuid, path, collator);
    };
    return std::make_unique<ce::FieldStatsEstimator>(std::move(singleLoader), collator);
}
}  // namespace

namespace plan_ranking {

StatusWith<PlanRankingResult> CBRPlanRankingStrategy::rankPlans(PlannerData& pd,
                                                                RankingContext& rctx) {
    return rankPlans(pd.opCtx,
                     *pd.cq,
                     *pd.plannerParams,
                     pd.yieldPolicy,
                     pd.collections,
                     std::move(rctx.solutions),
                     std::move(rctx.topLevelSampleFieldNames),
                     rctx.hasRelevantMultikeyIndex);
}

StatusWith<PlanRankingResult> CBRPlanRankingStrategy::rankPlans(
    OperationContext* opCtx,
    CanonicalQuery& query,
    QueryPlannerParams& plannerParams,
    PlanYieldPolicy::YieldPolicy yieldPolicy,
    const MultipleCollectionAccessor& collections,
    QuerySolutionVector solutions,
    ce::TopLevelSampleFields topLevelSampleFieldNames,
    bool hasRelevantMultikeyIndex) const {
    using namespace cost_based_ranker;

    size_t numSolutions = solutions.size();

    // Make sure to use samplingCE when called from Mixed plan ranker.
    QueryCBRCEModeEnum ceMode = plannerParams.planRanker == QueryPlanRankerEnum::kMixed
        ? QueryCBRCEModeEnum::kSamplingCE
        : query.getExpCtx()->getQueryKnobConfiguration().getCBRCEMode();

    const bool isTrivialQuery = isTriviallyEstimable(query);

    if (isTrivialQuery && !hasRelevantMultikeyIndex) {
        // For trivially estimable queries, heuristic CE is sufficient.
        // Note that it does not need top-level field names.
        // We restrict this optimization to plans with no relevant multikey
        // indices, as we cannot estimate the number of keys a multikey index
        // scan would scan without sampling.
        ceMode = QueryCBRCEModeEnum::kHeuristicCE;
    }

    // mcvNdvCE estimates a query only if every predicate is an equality the persisted statistics
    // can answer. Otherwise the whole query falls back to samplingCE, before any sample is taken.
    std::unique_ptr<ce::FieldStatsEstimator> fieldStatsEstimator;
    if (ceMode == QueryCBRCEModeEnum::kMcvNdvCE) {
        fieldStatsEstimator = makeFieldStatsEstimator(opCtx, query, collections);
        if (!fieldStatsEstimator ||
            !fieldStatsEstimator->canEstimate(query.getPrimaryMatchExpression())) {
            fieldStatsEstimator.reset();
            ceMode = QueryCBRCEModeEnum::kSamplingCE;
        }
    }

    if (ceMode == QueryCBRCEModeEnum::kSamplingCE) {
        topLevelSampleFieldNames.merge(
            ce::extractTopLevelFieldsFromMatchExpression(query.getPrimaryMatchExpression()));
    }

    // Start timer for server status metrics
    auto tickSource = opCtx->getServiceContext()->getTickSource();
    auto startTicks = tickSource->getTicks();

    numPlansHistogram.increment(numSolutions);
    numPlansTotal.increment(numSolutions);
    invocationCount.increment();

    std::unique_ptr<ce::SamplingEstimator> samplingEstimator{nullptr};
    std::unique_ptr<ce::ExactCardinalityEstimator> exactCardinality{nullptr};
    if (ceMode == QueryCBRCEModeEnum::kExactCE) {
        exactCardinality = std::make_unique<ce::ExactCardinalityImpl>(
            collections.getMainCollectionAcquisition(), query, opCtx);
    } else if (ceMode == QueryCBRCEModeEnum::kSamplingCE) {
        samplingEstimator = ce::SamplingEstimatorImpl::makeDefaultSamplingEstimator(
            query,
            CardinalityEstimate{
                CardinalityType{plannerParams.mainCollectionInfo.collStats->getCardinality()},
                EstimationSource::Metadata},
            yieldPolicy,
            collections);

        // Start timer for sampling server status metrics
        auto startSamplingTicks = tickSource->getTicks();

        ce::ensureIdForUniqueDocumentCount(topLevelSampleFieldNames, solutions);

        // If we do not have any fields that we want to sample then we just include all the
        // fields in the sample. This can occur for primary match expressions which are
        // not trivially estimable yet have no top-level fields (eg. $geoNear or $expr).
        samplingEstimator->generateSample(std::move(topLevelSampleFieldNames).toProjectionParams());

        auto samplingDurationMicros =
            tickSource->ticksTo<Microseconds>(tickSource->getTicks() - startSamplingTicks);

        samplingMicrosTotal.increment(samplingDurationMicros);
        samplingMicrosHistogram.increment(durationCount<Microseconds>(samplingDurationMicros));

        auto n = samplingEstimator->getSampleSize();
        CurOp::get(opCtx)->debug().getAdditiveMetrics().nDocsSampled = static_cast<uint64_t>(n);
    }

    auto planRankingResult =
        QueryPlanner::planWithCostBasedRanking(plannerParams,
                                               samplingEstimator.get(),
                                               exactCardinality.get(),
                                               std::move(solutions),
                                               query,
                                               ceMode,
                                               /*considerZeroCESampledIXScanNonEstimable=*/true,
                                               fieldStatsEstimator.get());

    // Calculate duration for server status metrics
    auto durationMicros = tickSource->ticksTo<Microseconds>(tickSource->getTicks() - startTicks);
    microsHistogram.increment(durationCount<Microseconds>(durationMicros));
    microsTotal.increment(durationMicros);

    // planWithCostBasedRanking() sets planSelectionStrategy from whether CBR chose a winner among
    // competing candidates; a sole candidate is kSinglePlan, as there was nothing to rank. Only the
    // rankerChoice.reason is recorded here.
    if (planRankingResult.isOK()) {
        auto& result = planRankingResult.getValue();
        if (result.needsWorksMeasuredForPlanCache) {
            // CBR chose a single winning plan.
            // When CBR choice was prescribed by configuration (planRanker == kCostBased) record
            // that fact as rankerChoice.reason = kQueryPlanRankerKnob.
            // When running as the inner engine of a mixed strategy (planRanker == kMixed, called
            // via getBestCBRPlan) the config reason resolves to none and the calling strategy
            // records the reason for its own decision.
            if (result.maybeExplainData) {
                const auto reason = plannerParams.getPlanRankerReasonFromConfig();
                if (reason.has_value()) {
                    result.maybeExplainData->planRankerReason = reason;
                }
            }
        } else if (result.solutions.size() > 1) {
            // CBR could not estimate all plans (a node rejected with UnsupportedCbrNode or
            // ZeroCEEstimate) and returned multiple solutions to be ranked by the multi-planner,
            // so MP - not CBR - decides the winner.
            // All three callers of this strategy - the strict costBased knob, and the two mixed
            // strategies (NoMultiplanningResults, EstimateRankingEffort) calling via
            // getBestCBRPlan - report the same reason for this outcome, so this inner site
            // records it unconditionally; the callers leave it untouched when the multi-planner
            // finishes ranking downstream.
            if (result.maybeExplainData) {
                result.maybeExplainData->planRankerReason = PlanRankerReason::kCBRInestimableNode;
            }
        }
    }

    return planRankingResult;
}
}  // namespace plan_ranking
}  // namespace mongo
