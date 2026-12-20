// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/plan_ranking/cbr_for_no_mp_results.h"

#include "mongo/db/curop.h"
#include "mongo/db/exec/runtime_planners/classic_runtime_planner/planner_interface.h"
#include "mongo/db/query/canonical_query.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/db/query/plan_ranking/cbr_plan_ranking.h"
#include "mongo/db/query/plan_ranking/plan_ranker_reason.h"
#include "mongo/db/query/plan_ranking/plan_selection_strategy.h"
#include "mongo/db/query/plan_yield_policy.h"
#include "mongo/db/query/query_knobs/query_knob_configuration.h"
#include "mongo/db/query/query_planner.h"
#include "mongo/db/query/query_planner_params.h"
#include "mongo/logv2/log.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQueryCE

namespace mongo {
namespace plan_ranking {
namespace {

/**
 * Walks two QSN trees (which must have identical structure) in parallel and adds entries keyed
 * by MP's QSN pointers into the estimates map (which already contains entries keyed by CBR's QSN
 * pointers). This allows the explain output to connect MP's PlanStage tree (via planStageQsnMap)
 * to CBR's cost/cardinality estimates.
 */
void addRemappedEstimates(const QuerySolutionNode* mpNode,
                          const QuerySolutionNode* cbrNode,
                          cost_based_ranker::EstimateMap& estimates) {
    auto it = estimates.find(cbrNode);
    if (it != estimates.end()) {
        // Copy the value before inserting. We cannot write `estimates[mpNode] = ...` in one
        // expression because operator[] may rehash the map (invalidating 'it') before
        // it->second is read — their evaluation order is indeterminate in an overloaded
        // operator= call.
        auto estimate = std::make_unique<cost_based_ranker::QSNEstimate>(*it->second);
        estimates[mpNode] = std::move(estimate);
    }
    tassert(11763502,
            "QSN tree structure mismatch between MP and CBR plans",
            mpNode->children.size() == cbrNode->children.size());
    for (size_t i = 0; i < mpNode->children.size(); ++i) {
        tassert(11763505,
                "Expected non-null MP child QSN node for estimate remapping",
                mpNode->children[i]);
        tassert(11763506,
                "Expected non-null CBR child QSN node for estimate remapping",
                cbrNode->children[i]);
        addRemappedEstimates(mpNode->children[i].get(), cbrNode->children[i].get(), estimates);
    }
}

}  // namespace

StatusWith<PlanRankingResult> CBRForNoMPResultsStrategy::rankPlans(PlannerData& plannerData,
                                                                   RankingContext& rctx) {
    OperationContext* opCtx = plannerData.opCtx;
    CanonicalQuery& query = *plannerData.cq;
    QueryPlannerParams& plannerParams = *plannerData.plannerParams;
    PlanYieldPolicy::YieldPolicy yieldPolicy = plannerData.yieldPolicy;
    const MultipleCollectionAccessor& collections = plannerData.collections;

    auto& solutions = rctx.solutions;

    // This strategy uses MultiPlanStage internally, which changes explain output
    // (allPlansExecution) and can make explain fail if the trial phase hits an execution error
    // (e.g. sort memory limit). Single solutions don't need ranking anyway.
    if (solutions.size() == 1) {
        PlanRankingResult out;
        out.solutions.push_back(std::move(solutions.front()));
        return out;
    }

    auto solutionsSize = solutions.size();  // Caching the value before moving it.
    // This MultiPlanner runs the trials; whether MP or CBR ends up choosing the winner is decided
    // below and reported on the returned PlanRankingResult.
    _multiPlanner.emplace(std::move(plannerData),
                          std::move(solutions),
                          PlanExplainerData{},
                          /*addingCBRChosenPlanToPlanCache=*/false,
                          PlanSelectionStrategy::kMultiPlanner);
    // Cap the number of works per plan during this first trials phase so that the total works
    // across all plans does not exceed internalQueryPlanEvaluationWorks.
    auto trialsConfig = _multiPlanner->getTrialPhaseConfig();
    auto cappedTrialsConfig = trial_period::TrialPhaseConfig{
        .maxNumWorksPerPlan =
            static_cast<size_t>(
                query.getExpCtx()->getQueryKnobConfiguration().getPlanEvaluationWorks()) /
            solutionsSize,
        .targetNumResults = trialsConfig.targetNumResults,
        .isCappedTrialPhase = true};
    auto mpTrialsStatus = _multiPlanner->runTrials(cappedTrialsConfig);
    if (!mpTrialsStatus.isOK()) {
        return mpTrialsStatus;
    }
    auto stats = _multiPlanner->getSpecificStats();
    bool isExplain = query.getExplain().has_value();

    // We're using CBR to pick a plan only if multiplanner did not produce any results during the
    // trials phase and did not exit early either.
    //
    // Specifically applied as follows:
    // 1. Try multiplanner first: If it produced any results during trials phase or exited early,
    //    pick best plan from it.
    // 2. Otherwise, try CBR: If CBR picks a single best plan, return that.
    // 3. Otherwise, resume multiplanner to completion and pick best plan from it.
    if (stats->earlyExit || stats->numResultsFound > 0) {
        LOGV2_INFO(13237701,
                   "NoMPResults plan ranker chooses MP (1)",
                   "Reason"_attr = "the trial exited early or found results");
        auto remainingMultiPlannerWorksPerPlan =
            trialsConfig.maxNumWorksPerPlan - cappedTrialsConfig.maxNumWorksPerPlan;
        // The best plan, once chosen by the multiplanner, will be inserted into the plan cache by
        // the multiplanner here. Early exit takes precedence over found results, mirroring this
        // branch's condition.
        return resumeMultiPlannerAndPickBestPlan(
            opCtx,
            {.maxNumWorksPerPlan = remainingMultiPlannerWorksPerPlan,
             .targetNumResults = trialsConfig.targetNumResults},
            isExplain,
            stats->earlyExit ? PlanRankerReason::kMpEarlyExit : PlanRankerReason::kMpFoundResult);
    }
    tassert(11737001,
            "Expected multi-planner to have produced zero results during trials phase",
            stats->numResultsFound == 0);

    // No plan produced any results during the trials phase.
    auto cbrResult = getBestCBRPlan(opCtx,
                                    query,
                                    plannerParams,
                                    yieldPolicy,
                                    collections,
                                    std::move(rctx.topLevelSampleFieldNames),
                                    rctx.hasRelevantMultikeyIndex,
                                    PlanRankerReason::kNoMultiplanningResults);
    if (!cbrResult.isOK()) {
        return cbrResult.getStatus();
    }

    if (cbrResult.getValue().solutions.size() == 1) {
        auto resultValue = std::move(cbrResult.getValue());
        auto& cbrWinningSolution = resultValue.solutions[0];

        LOGV2_INFO(13237702,
                   "NoMPResults plan ranker chooses CBR (2)",
                   "Reason"_attr = "MP found no results within the trial budget");

        if (cbrWinningSolution->cbrOnly) {
            // A CBR-only winner is not among the multi-planner's candidates, so no trial can be
            // reused. The caller runs it directly, after the one-candidate works trial when
            // 'needsWorksMeasuredForPlanCache' asks for one.
            _multiPlanner->emitAccumulatedStatsForCBRChosenPlan();
            return resultValue;
        }

        // Notify the multi-planner that CBR has chosen a plan. The finishing-up trial's work/time
        // will be excluded from the multiplanning stats.
        _multiPlanner->markCBRChoseWinner();

        // TODO(SERVER-104684): Avoid abandoning the backup plan.
        _multiPlanner->abandonTrialsExceptHashes({cbrWinningSolution->hash()});
        auto remainingMultiPlannerWorksPerPlan =
            trialsConfig.maxNumWorksPerPlan - cappedTrialsConfig.maxNumWorksPerPlan;
        auto status =
            _multiPlanner->runTrials({.maxNumWorksPerPlan = remainingMultiPlannerWorksPerPlan,
                                      .targetNumResults = trialsConfig.targetNumResults});
        if (!status.isOK()) {
            return status;
        }
        // This call will put the CBR-chosen plan into the plan cache. Because we ran additional
        // trials above, we are caching the plan with the same number of works as if
        // multiplanning had picked the plan. Calling 'pickBestPlan' here also ensures that later
        // calls to 'doWork' function correctly.
        status = _multiPlanner->pickBestPlan();
        if (!status.isOK()) {
            return status;
        }

        if (query.getExplain()) {
            // Add MP-keyed entries into the estimates map so the explain output can connect
            // MP's PlanStage tree to CBR's cost/cardinality estimates. CBR re-enumerates plans
            // internally, so its QSN objects differ from MP's even though the plans are
            // structurally identical (matched by hash).
            const auto* mpWinningRoot = _multiPlanner->querySolution()->root();
            const auto* cbrWinningRoot = cbrWinningSolution->root();
            tassert(11763503,
                    "Expected non-null MP winning QSN root for estimate remapping",
                    mpWinningRoot);
            tassert(11763504,
                    "Expected non-null CBR winning QSN root for estimate remapping",
                    cbrWinningRoot);
            addRemappedEstimates(
                mpWinningRoot, cbrWinningRoot, resultValue.maybeExplainData->estimates);

            // Provide the planStageQsnMap so the explain output can look up QSN nodes for
            // each PlanStage. The multi-planner will take care of the rest of the explain data.
            resultValue.maybeExplainData->planStageQsnMap =
                std::move(_multiPlanner->planStageQsnMap());
        }

        resultValue.execState = std::move(*_multiPlanner).extractExecState();

        return resultValue;
    }

    // CBR could not decide either (there are uncostable solutions).
    // Abandon all plans not among the ones returned by CBR.
    // Unlike the branches above, this one sets no planRankerReason to co-locate the log with: the
    // reason for this outcome (kCBRInestimableNode) was already recorded by the inner CBR strategy
    // and is carried into the returned result by the merge below. The log stays at the branch
    // point so the decision is visible even if resuming the multi-planner fails.
    LOGV2_INFO(13237703,
               "NoMPResults plan ranker chooses MP (3)",
               "Reason"_attr = "plan contains inestimable node(s)");
    auto computeCBRSolutionHashes = [&]() {
        boost::container::flat_set<size_t> cbrSolutionHashes;
        std::transform(cbrResult.getValue().solutions.begin(),
                       cbrResult.getValue().solutions.end(),
                       std::inserter(cbrSolutionHashes, cbrSolutionHashes.end()),
                       [](const std::unique_ptr<QuerySolution>& sol) { return sol->hash(); });
        return cbrSolutionHashes;
    };
    _multiPlanner->abandonTrialsExceptHashes(computeCBRSolutionHashes());

    if (isExplain) {
        // Move solutions from cbrResult into maybeExplainData.rejectedPlansWithStages.
        for (size_t i = 0; i < cbrResult.getValue().solutions.size(); i++) {
            cbrResult.getValue().maybeExplainData->rejectedPlansWithStages.push_back(
                {std::move(cbrResult.getValue().solutions[i]), nullptr});
        }
    }

    // Resume trials on the remainder of the plans.
    auto remainingMultiPlannerWorksPerPlan =
        trialsConfig.maxNumWorksPerPlan - cappedTrialsConfig.maxNumWorksPerPlan;
    // The best plan, once chosen by the multiplanner, will be inserted into the plan cache by the
    // multiplanner here.
    auto result =
        resumeMultiPlannerAndPickBestPlan(opCtx,
                                          {.maxNumWorksPerPlan = remainingMultiPlannerWorksPerPlan,
                                           .targetNumResults = trialsConfig.targetNumResults},
                                          isExplain,
                                          PlanRankerReason::kCBRInestimableNode);
    if (!result.isOK()) {
        return result;
    }

    // Both sides carry kCBRInestimableNode - recorded at this branch point on the multi-planner
    // result, and by the inner CBR strategy on cbrResult; the keep-first merge keeps the branch's
    // value.
    result.getValue().maybeExplainData << std::move(cbrResult.getValue().maybeExplainData);
    return std::move(result.getValue());
}

StatusWith<PlanRankingResult> CBRForNoMPResultsStrategy::resumeMultiPlannerAndPickBestPlan(
    OperationContext* opCtx,
    const trial_period::TrialPhaseConfig& trialsConfig,
    bool isExplain,
    PlanRankerReason reason) {
    auto stats = _multiPlanner->getSpecificStats();

    if (!stats->earlyExit) {
        auto status = _multiPlanner->runTrials(trialsConfig);
        if (!status.isOK()) {
            return status;
        }
    }
    auto status = _multiPlanner->pickBestPlan();
    if (!status.isOK()) {
        return status;
    }

    PlanRankingResult result;
    result.solutions.push_back(_multiPlanner->extractQuerySolution());
    tassert(
        11540202, "Expected multi-planner to have returned a solution!", !result.solutions.empty());

    if (isExplain) {
        result.maybeExplainData.emplace(_multiPlanner->extractExplainData());
        result.maybeExplainData->planRankerReason = reason;
    }
    result.execState = std::move(*_multiPlanner).extractExecState();
    // The multi-planner chose the winner, record its selection strategy.
    result.planSelectionStrategy = PlanSelectionStrategy::kMultiPlanner;
    return std::move(result);
}
}  // namespace plan_ranking
}  // namespace mongo
