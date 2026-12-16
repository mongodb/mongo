// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/plan_ranking/cost_based_plan_ranking.h"

#include "mongo/base/status_with.h"
#include "mongo/db/curop.h"
#include "mongo/db/exec/runtime_planners/classic_runtime_planner/planner_interface.h"
#include "mongo/db/exec/runtime_planners/planner_interface.h"
#include "mongo/db/query/compiler/ce/sampling/sample_spec.h"
#include "mongo/db/query/compiler/ce/sampling/sampling_estimator_impl.h"
#include "mongo/db/query/compiler/optimizer/cost_based_ranker/estimates.h"
#include "mongo/db/query/plan_ranking/cbr_plan_ranking.h"
#include "mongo/db/query/plan_ranking/plan_ranker.h"
#include "mongo/db/query/plan_ranking/plan_ranker_reason.h"
#include "mongo/db/query/plan_ranking/plan_selection_strategy.h"
#include "mongo/db/query/query_knobs/query_knob_configuration.h"
#include "mongo/db/query/query_optimization_knobs_gen.h"
#include "mongo/logv2/log.h"

#include <utility>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQueryCE

namespace mongo {
namespace plan_ranking {

using namespace cost_based_ranker;

// TODO SERVER-115642 Implement a complete cost model for sampling CE
CostEstimate estimateCBRCost(const CanonicalQuery& query,
                             const std::vector<std::unique_ptr<QuerySolution>>& solutions,
                             const MultipleCollectionAccessor& collections) {
    const auto& qkc = query.getExpCtx()->getQueryKnobConfiguration();
    auto sampleSize = ce::calculateSampleSize(qkc, collections.lookupCollection(query.nss()));

    const auto randomSampleInc = makeCostCoefficient(nsec(1400));
    const auto matchExprInc = makeCostCoefficient(nsec(160));
    const CardinalityEstimate sampleCE{CardinalityType{static_cast<double>(sampleSize)},
                                       EstimationSource::Code};

    auto samplingCost = randomSampleInc * sampleCE;

    // The cost of CBR is proportional to:
    // - the number of plans
    // - the number of nodes per plan that will be estimated
    // - the size of the sample
    // - the cost of estimating one node against one sample document
    // We assume that each plan has 5 nodes that require estimation, and their estimation cost
    // is roughly the same as that of a MatchExpression.
    size_t numPlans = solutions.size();
    constexpr size_t numNodesPerPlan = 5;
    constexpr double matchExprChildCount = 2;
    auto estimationCost =
        numPlans * numNodesPerPlan * sampleCE * matchExprInc * matchExprChildCount;

    return samplingCost + estimationCost;
}

/**
 * Optionally run remaining MP trials, then pick the best plan based on whatever information was
 * collected so far. The function is mostly a wrapper for pickBestPlan, and the logic that extracts
 * the best plan from the MultiPlanner. 'reason' is the rankerChoice.reason set by the caller.
 * Recorded only for explain queries.
 */
StatusWith<PlanRankingResult> getBestMPPlan(
    OperationContext* opCtx,
    classic_runtime_planner::MultiPlanner& mp,
    PlanRankerReason reason,
    boost::optional<trial_period::TrialPhaseConfig> remainingTrialConfig = boost::none) {
    if (remainingTrialConfig) {
        auto status = mp.runTrials(*remainingTrialConfig);
        if (!status.isOK()) {
            return status;
        }
    }
    auto status = mp.pickBestPlan();
    if (!status.isOK()) {
        return status;
    }

    PlanRankingResult out;
    auto soln = mp.extractQuerySolution();
    // TODO SERVER-117118 Reenable this assertion once we can decouple from multiplanner.
    // tassert(11306811, "Expected multi-planner to have returned a solution!", soln);
    out.solutions.push_back(std::move(soln));
    // TODO SERVER-132012, SERVER-132079: implement the general version - create the explain-data
    // carrier at a single point whenever the query is an explain, rather than at each
    // PlanRankingResult construction site.
    if (mp.cq()->getExplain()) {
        out.maybeExplainData.emplace();
        out.maybeExplainData->planRankerReason = reason;
    }
    out.execState = std::move(mp).extractExecState();
    // The multi-planner chose the winner, record its selection strategy.
    out.planSelectionStrategy = PlanSelectionStrategy::kMultiPlanner;
    return out;
}

/**
 * Re-enumerates all solutions and lets the CBR strategy rank them. 'reasonIfChoseWinner' is the
 * rankerChoice.reason recorded by the caller only when CBR chooses a single winner:
 * CBR may instead find plans uncostable and hand back multiple solutions for the multi-planner to
 * finish, in which case the inner strategy has already recorded kCBRInestimableNode and owns the
 * field - the calling branch names an intent, not the outcome.
 */
StatusWith<PlanRankingResult> getBestCBRPlan(OperationContext* opCtx,
                                             CanonicalQuery& query,
                                             QueryPlannerParams& plannerParams,
                                             PlanYieldPolicy::YieldPolicy yieldPolicy,
                                             const MultipleCollectionAccessor& collections,
                                             ce::TopLevelSampleFields topLevelSampleFieldNames,
                                             bool hasRelevantMultikeyIndex,
                                             PlanRankerReason reasonIfChoseWinner) {
    // Multiplanning has already consumed the solutions; re-enumerate them.
    // TODO SERVER-127982: Remove this repeated enumeration by making multiplanner operate on a
    // vector of solutions without taking ownership.
    auto statusWithMultiPlanSolns = QueryPlanner::plan(query, plannerParams);
    if (!statusWithMultiPlanSolns.isOK()) {
        return statusWithMultiPlanSolns.getStatus().withContext(
            str::stream() << "error processing query: " << query.toStringForErrorMsg()
                          << " planner returned error");
    }
    auto solutions = std::move(statusWithMultiPlanSolns.getValue());

    CBRPlanRankingStrategy cbrStrategy;
    auto result = cbrStrategy.rankPlans(opCtx,
                                        query,
                                        plannerParams,
                                        yieldPolicy,
                                        collections,
                                        std::move(solutions),
                                        std::move(topLevelSampleFieldNames),
                                        hasRelevantMultikeyIndex);
    if (result.isOK()) {
        auto& value = result.getValue();
        if (value.needsWorksMeasuredForPlanCache) {
            // needsWorksMeasuredForPlanCache is true if there was no complete multi-plan trial,
            // which means that the winning plan was chosen by CBR.
            if (value.maybeExplainData) {
                value.maybeExplainData->planRankerReason = reasonIfChoseWinner;
            }
        } else if (value.maybeExplainData) {
            tassert(13237705,
                    "expected the inner CBR strategy to have recorded kCBRInestimableNode when it "
                    "could not choose a single winner",
                    value.maybeExplainData->planRankerReason ==
                        PlanRankerReason::kCBRInestimableNode);
        }
    }
    return result;
}

// TODO SERVER-117372. Populate explains output.
StatusWith<PlanRankingResult> CostBasedPlanRankingStrategy::rankPlans(PlannerData& plannerData,
                                                                      RankingContext& rctx) {
    OperationContext* opCtx = plannerData.opCtx;
    CanonicalQuery& query = *plannerData.cq;
    QueryPlannerParams& plannerParams = const_cast<QueryPlannerParams&>(*plannerData.plannerParams);
    PlanYieldPolicy::YieldPolicy yieldPolicy = plannerData.yieldPolicy;
    const MultipleCollectionAccessor& collections = plannerData.collections;

    auto& solutions = rctx.solutions;

    size_t numSolutions = solutions.size();
    // Analyze all solutions for some structural properties
    size_t skipCount = 0;
    // TODO SERVER-115645 use the child of LIMIT/SORT nodes to estimate plan productivity
    // bool hasBlockingStage = false;
    for (auto& soln : solutions) {
        // TODO SERVER-115645: for blocking stages use the productivity of the child node
        // if (soln->hasBlockingStage) {
        //     hasBlockingStage = true;
        // }
        if (soln->root()->getType() == STAGE_SKIP) {
            const auto skipNode = static_cast<const SkipNode*>(soln->root());
            skipCount = skipNode->skip;
        }
    }

    // Estimate the cost of CBR to generate a sample and estimate all plans against that sample.
    // This is done before we move 'solutions' into the new MultiPlanner below.
    const auto cbrCost = estimateCBRCost(query, solutions, collections);
    tassert(11306808, "CBR cannot have 0 cost", approxGt(cbrCost, zeroCost));

    // This MultiPlanner runs the trials; whether MP or CBR ends up choosing the winner is decided
    // below and reported on the returned PlanRankingResult.
    auto mp = classic_runtime_planner::MultiPlanner(std::move(plannerData),
                                                    std::move(solutions),
                                                    PlanExplainerData{},
                                                    /*addingCBRChosenPlanToPlanCache=*/false,
                                                    PlanSelectionStrategy::kMultiPlanner);

    auto trialConfig = mp.getTrialPhaseConfig();
    // These are the trial limits based on MP defaults or user-set requirements.
    const auto numWorksPerPlanMP = trialConfig.maxNumWorksPerPlan;
    const auto numResultsMP = trialConfig.targetNumResults;

    // Number of works that each plan should do in order to collect enough execution stats.
    size_t numWorksPerPlanEst = static_cast<size_t>(
        query.getExpCtx()->getQueryKnobConfiguration().getNumWorksPerPlanForMPEstimation());
    // TODO SERVER-115645 use the child of LIMIT/SORT nodes to estimate plan productivity
    // see comment in MultiPlanStage::estimateAllPlans
    if (skipCount > 0) {
        constexpr double guessedProductivity = 0.3;
        // Add extra works for the skip, but not too many.
        size_t extraSkipWorks = std::min(skipCount / guessedProductivity, 5.0 * numWorksPerPlanEst);
        numWorksPerPlanEst += extraSkipWorks;
    }
    // Typically (numWorksPerPlanEst << numWorksPerPlanMP), but some tests may set the number of
    // works to a very small value.
    numWorksPerPlanEst = std::min(numWorksPerPlanEst, numWorksPerPlanMP);

    // Run a brief MP trial phase to collect execution stats.
    trialConfig.maxNumWorksPerPlan = numWorksPerPlanEst;
    trialConfig.isCappedTrialPhase = true;
    auto trialStatus = mp.runTrials(trialConfig);
    if (!trialStatus.isOK()) {
        return trialStatus;
    }
    auto stats = mp.getSpecificStats();
    if (stats->earlyExit) {
        // We choose MP in order to avoid planning time regressions.
        // Choosing MP due to full batch may miss good plans due to data skew or blocking plans.
        LOGV2_INFO(11306807,
                   "Mixed plan ranker chooses MP (1)",
                   "Reason"_attr = " because of EOF, full batch, or stash limit");
        return getBestMPPlan(opCtx, mp, PlanRankerReason::kMpEarlyExit);
    }

    // Compare the cost of MP vs CBR and decide which strategy to use to estimate all plans.
    tassert(11306806,
            "numWorksPerPlanEst != actual number of works",
            stats->totalWorks / numSolutions == numWorksPerPlanEst);

    // Estimate the cost of MP based on the "estimation" trial.
    auto estResWithStatus = mp.estimateAllPlans();
    if (!estResWithStatus.isOK()) {
        LOGV2_INFO(12023300,
                   "Mixed plan ranker chooses MP (2)",
                   "Reason"_attr = " because plan contains inestimable node(s)");
        return getBestMPPlan(opCtx,
                             mp,
                             PlanRankerReason::kInestimableMP,
                             trial_period::TrialPhaseConfig{
                                 .maxNumWorksPerPlan = numWorksPerPlanMP - numWorksPerPlanEst,
                                 .targetNumResults = numResultsMP,
                                 .maxStashSizeBytes = trialConfig.maxStashSizeBytes});
    }
    auto estRes = estResWithStatus.getValue();
    tassert(11306805,
            "The MP estimation phase should not have filled a full batch",
            numResultsMP > estRes.bestPlanNumResults);

    LOGV2_INFO(11093900,
               "Mixed plan ranker begin: ",
               "numWorksPerPlanMP"_attr = numWorksPerPlanMP,
               "numResultsMP"_attr = numResultsMP,
               "numWorksPerPlanEst"_attr = numWorksPerPlanEst,
               "cbrCost"_attr = cbrCost.toString(),
               "estRes.totalCost"_attr = estRes.totalCost.toString(),
               "estRes.bestPlanProductivity"_attr = estRes.bestPlanProductivity,
               "estRes.bestPlanNumResults"_attr = estRes.bestPlanNumResults);

    // If productivity is worse than this ratio, it is guaranteed that MP can not fill a batch
    // within numWorksPerPlanMP works (default 10k). Choose CBR in this case.
    const double minProductivityForMP = static_cast<double>(numResultsMP) / numWorksPerPlanMP;
    if (estRes.bestPlanProductivity <= minProductivityForMP) {
        LOGV2_INFO(11306804,
                   "Mixed plan ranker chooses CBR (3)",
                   "Reason"_attr = "very low productivity",
                   "Condition"_attr = "estRes.bestPlanProductivity < minProductivityForMP",
                   "minProductivityForMPAdjusted"_attr = minProductivityForMP,
                   "minProductivityForMP"_attr =
                       static_cast<double>(numResultsMP) / numWorksPerPlanMP);
        mp.emitAccumulatedStatsForCBRChosenPlan();
        return getBestCBRPlan(opCtx,
                              query,
                              plannerParams,
                              yieldPolicy,
                              collections,
                              std::move(rctx.topLevelSampleFieldNames),
                              rctx.hasRelevantMultikeyIndex,
                              PlanRankerReason::kCbrCheaperThanMp);
    }

    // Remaining number of documents to fill a batch, that is, to end MP.
    size_t numDocsRem = numResultsMP - estRes.bestPlanNumResults;
    // Estimate the number of works needed to fill a batch.
    double remNumWorks = estRes.bestPlanProductivity > 0.0
        ? numDocsRem / estRes.bestPlanProductivity
        : numWorksPerPlanMP - numWorksPerPlanEst;
    // Total estimated MP cost until a full batch, including the work done during the estimation
    // trial (estRes.totalCost).
    auto totalCostPerEstWork = estRes.totalCost * (1.0 / numWorksPerPlanEst);
    // The cost that will be incurred by MP if run until it fills a batch, starting where the
    // previous run stopped.
    auto remMPCost = remNumWorks * totalCostPerEstWork;

    double minRequiredImprovementRatio =
        query.getExpCtx()
            ->getQueryKnobConfiguration()
            .getMinRequiredImprovementRatioForCostBasedRankerChoice();
    double maxAchievableImprovementRatio = ratio(remMPCost, cbrCost);
    LOGV2_INFO(11306803,
               "Comparing MP with CBR:",
               "remMPCost"_attr = remMPCost.toString(),
               "remNumWorks"_attr = remNumWorks,
               "maxAchievableImprovementRatio"_attr = maxAchievableImprovementRatio,
               "minRequiredImprovementRatio"_attr = minRequiredImprovementRatio);

    if (maxAchievableImprovementRatio < minRequiredImprovementRatio) {
        LOGV2_INFO(11306802,
                   "Mixed plan ranker chooses MP (4)",
                   "Reason"_attr = "the required improvement is not achievable",
                   "Condition"_attr =
                       "maxAchievableImprovementRatio < minRequiredImprovementRatio");
        return getBestMPPlan(opCtx,
                             mp,
                             PlanRankerReason::kMpCheaperThanCbr,
                             trial_period::TrialPhaseConfig{
                                 .maxNumWorksPerPlan = numWorksPerPlanMP - numWorksPerPlanEst,
                                 .targetNumResults = numResultsMP,
                                 .maxStashSizeBytes = trialConfig.maxStashSizeBytes});
    }

    // CBR is substantially more efficient than the remaining MP, choose the best plan using CBR
    LOGV2_INFO(
        11306800, "Mixed plan ranker chooses CBR (5)", "Reason"_attr = "it is cheaper than MP");
    mp.emitAccumulatedStatsForCBRChosenPlan();
    return getBestCBRPlan(opCtx,
                          query,
                          plannerParams,
                          yieldPolicy,
                          collections,
                          std::move(rctx.topLevelSampleFieldNames),
                          rctx.hasRelevantMultikeyIndex,
                          PlanRankerReason::kCbrCheaperThanMp);
}

}  // namespace plan_ranking
}  // namespace mongo
