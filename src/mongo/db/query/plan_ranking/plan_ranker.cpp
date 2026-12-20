// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/plan_ranking/plan_ranker.h"

#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/query/canonical_query.h"
#include "mongo/db/query/compiler/ce/sampling/sampling_estimator_impl.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/db/query/plan_ranking/cbr_for_no_mp_results.h"
#include "mongo/db/query/plan_ranking/cbr_plan_ranking.h"
#include "mongo/db/query/plan_ranking/cost_based_plan_ranking.h"
#include "mongo/db/query/plan_ranking/mp_plan_ranking.h"
#include "mongo/db/query/plan_yield_policy.h"
#include "mongo/db/query/planner_analysis.h"
#include "mongo/db/query/query_optimization_knobs_gen.h"
#include "mongo/db/query/query_planner_params.h"

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

#include <boost/optional/optional.hpp>

namespace mongo {
namespace plan_ranking {

namespace {
/**
 * Aggregation of the total number of times the plan ranker was invoked to choose a plan.
 *
 * A ranker invocation dispatches exactly one ranking strategy, which may be the multiplanner, CBR,
 * or one of the mixed strategies that can run both inside a single invocation. The counter is
 * incremented once per dispatch, independently of which strategy (and how many fallbacks) resolved
 * the plan, which is what 'query.multiPlanner.classicCount' and 'query.cbr.count' cannot tell on
 * their own.
 *
 * It is not a strict denominator for those two counters: they also record multiplanning that the
 * ranker never dispatched. Every multiplanned branch of a rooted $or runs its own MultiPlanStage,
 * and a single solution that is only multiplanned to populate the plan cache is not ranked.
 *
 * Calls answered without ranking are not counted: a cached plan, and a single solution that is
 * returned unranked. A single-solution explain that dispatches the strategy only to cost the lone
 * plan for the explain output is excluded as well, since no ranking decision is made.
 * Configurations that bypass the ranker by always running the multi-planner
 * ('internalQueryPlanRanker: multiPlanning') are not counted either; those invocations are counted
 * by 'query.multiPlanner.classicCount'. Rooted $or queries are answered by the SubPlanner, which
 * ranks each branch directly ('QueryPlanner::planWithCostBasedRanking' for cost-based branches, a
 * branch MultiPlanStage for multiplanned ones) instead of dispatching the ranker, so their
 * per-branch ranking is outside this counter.
 *
 * This is distinct from 'query.planning.invocationCount', which is incremented once per planning
 * attempt, including single solutions that are returned unranked and rooted $or queries dispatched
 * to the SubPlanner. A single solution that is not ranked (whether returned directly or costed only
 * for explain output) therefore increments planning.invocationCount but not planRanker.count;
 * executions served from the plan cache increment neither counter.
 */
auto& rankerCallCount = *MetricBuilder<Counter64>{"query.planRanker.count"};
}  // namespace

std::unique_ptr<PlanRankingStrategy> makeStrategy(QueryPlanRankerEnum planRanker,
                                                  QueryMixedPlanRankingStrategyEnum mixedStrategy) {
    using MixedStrategy = QueryMixedPlanRankingStrategyEnum;
    switch (planRanker) {
        case QueryPlanRankerEnum::kCostBased: {
            return std::make_unique<CBRPlanRankingStrategy>();
        }
        case QueryPlanRankerEnum::kMixed: {
            switch (mixedStrategy) {
                case MixedStrategy::kNoMultiplanningResults: {
                    return std::make_unique<CBRForNoMPResultsStrategy>();
                }
                case MixedStrategy::kEstimateRankingEffort: {
                    return std::make_unique<CostBasedPlanRankingStrategy>();
                }
                default:
                    MONGO_UNREACHABLE;
            }
        }
        case QueryPlanRankerEnum::kMultiPlanner:
        default:
            MONGO_UNREACHABLE;
    }
}

StatusWith<PlanRankingResult> PlanRanker::rankPlans(OperationContext* opCtx,
                                                    CanonicalQuery& query,
                                                    QueryPlannerParams& plannerParams,
                                                    PlanYieldPolicy::YieldPolicy yieldPolicy,
                                                    const MultipleCollectionAccessor& collections,
                                                    PlannerData plannerData,
                                                    bool isClassic) {
    auto mixedStrategy =
        query.getExpCtx()->getQueryKnobConfiguration().getMixedPlanRankingStrategy();

    const bool canUseCBR = plannerParams.isCBREnabled() && isClassic;

    RankingContext rctx;

    rctx.topLevelSampleFieldNames =
        ce::extractTopLevelFieldsFromMatchExpression(query.getPrimaryMatchExpression());

    // Populating the 'topLevelSampleFields' requires 2 steps:
    //  1. Extract the fields of the relevant indexes from the plan() function by passing in
    //  the pointer to 'topLevelSampleFieldNames' as an output parameter.
    //  We do this also for trivially estimable queries, as the presence of relevant multikey
    //  indices prevent us from switching to heuristicCE.
    //  2. Extract the set of top level fields from the filter, sort and project
    //  components of the CanonicalQuery. We do this only for CE methods which might use sampling.
    //
    // Whenever CBR can run, the enumeration also produces the CBR-only candidate plans.
    const bool includeCBROnlyPlans = canUseCBR && plannerParams.enumerateCBROnlyPlans;
    auto statusWithMultiPlanSolns =
        QueryPlanner::plan(query,
                           plannerParams,
                           &rctx.topLevelSampleFieldNames,
                           boost::optional<bool&>(rctx.hasRelevantMultikeyIndex),
                           includeCBROnlyPlans);
    if (!statusWithMultiPlanSolns.isOK()) {
        return statusWithMultiPlanSolns.getStatus().withContext(
            str::stream() << "error enumerating plans for query: " << query.toStringForErrorMsg()
                          << " planner returned error");
    }

    rctx.solutions = std::move(statusWithMultiPlanSolns.getValue());
    auto& solutions = rctx.solutions;

    auto getSingleSolution = [&] {
        PlanRankingResult out;
        out.solutions.push_back(std::move(solutions.front()));
        return out;
    };

    const bool isSingleSolution = solutions.size() == 1;

    if (isSingleSolution) {
        const bool isExplain = query.getExplain().has_value();
        // TODO(SERVER-118659): Remove this disjunction once we support costing count_scan
        const bool isKnownUncostableSingleQuery =
            QueryPlannerAnalysis::isCountScan(solutions[0].get()) ||
            query.getExpCtx()->isTailable();

        const bool canSkipRanking = (
            // If CBR is disabled, single solutions will never need costing/ranking.
            // The caller will independently apply multiplanning if plan caching is required.
            !canUseCBR ||
            // Must skip any strategy if the solution is a count scan or a tailable collscan.
            // CBR cannot cost count scans, and exactCE would loop forever on tailable
            // collscans which never reach isEOF(). Both are inherently single
            // solution cases. Count scan plans are generated by an early heuristic that replaces
            // all other solutions.
            isKnownUncostableSingleQuery ||
            // Otherwise, can avoid wasted work by skipping costing single solutions if not
            // in explain, as there are no other solutions to rank against, and the costing
            // info will not be used or displayed.
            !isExplain);

        if (canSkipRanking) {
            return getSingleSolution();
        }
    }

    // CBR-only plans are never multiplanned. When exactly one plan is eligible for multiplanning,
    // only CBR can compare it with the CBR-only plans, whatever the configured strategy: a
    // one-candidate trial cannot choose anything. Otherwise the mixed strategies multiplan the
    // eligible plans first and enumerate the CBR-only plans again when they invoke CBR.
    // Without CBR-only plans there is nothing to separate. Otherwise one pass moves them to the
    // tail, so the eligible plans are the first 'numMPEligible'.
    size_t numMPEligible = solutions.size();
    if (includeCBROnlyPlans) {
        numMPEligible = std::stable_partition(solutions.begin(),
                                              solutions.end(),
                                              [](const auto& soln) { return !soln->cbrOnly; }) -
            solutions.begin();
    }
    const bool loneMPEligiblePlan = !isSingleSolution && numMPEligible == 1;
    std::unique_ptr<PlanRankingStrategy> strategy;
    if (!canUseCBR) {
        strategy = std::make_unique<MPPlanRankingStrategy>();
    } else if (loneMPEligiblePlan) {
        strategy = std::make_unique<CBRPlanRankingStrategy>();
    } else {
        if (plannerParams.planRanker == QueryPlanRankerEnum::kMixed) {
            solutions.resize(numMPEligible);
        }
        strategy = makeStrategy(plannerParams.planRanker, mixedStrategy);
    }

    // From here on a ranking strategy runs, but a single-solution explain only costs the lone plan
    // for display: there is no ranking decision, so it is not counted.
    if (!isSingleSolution) {
        rankerCallCount.increment();
    }
    auto swRankingResult = strategy->rankPlans(plannerData, rctx);
    if (swRankingResult.isOK() && loneMPEligiblePlan &&
        plannerParams.planRanker == QueryPlanRankerEnum::kMixed) {
        // The mixed strategy that would have recorded why CBR decided was bypassed. Under the
        // strict cost-based ranker the configuration reason is recorded instead.
        auto& result = swRankingResult.getValue();
        if (result.maybeExplainData && !result.maybeExplainData->planRankerReason &&
            result.planSelectionStrategy == PlanSelectionStrategy::kCostBasedRanker) {
            result.maybeExplainData->planRankerReason = PlanRankerReason::kOnlyCbrCanRank;
        }
    }
    return swRankingResult;
}
}  // namespace plan_ranking
}  // namespace mongo
