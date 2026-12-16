// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once


#include "mongo/base/status.h"
#include "mongo/db/exec/classic/multi_plan_rate_limiter.h"
#include "mongo/db/exec/classic/plan_stage.h"
#include "mongo/db/exec/classic/requires_collection_stage.h"
#include "mongo/db/exec/classic/working_set.h"
#include "mongo/db/exec/plan_stats.h"
#include "mongo/db/exec/trial_period_utils.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/query/canonical_query.h"
#include "mongo/db/query/compiler/optimizer/cost_based_ranker/estimates.h"
#include "mongo/db/query/compiler/physical_model/query_solution/query_solution.h"
#include "mongo/db/query/compiler/physical_model/query_solution/stage_types.h"
#include "mongo/db/query/plan_ranker.h"
#include "mongo/db/query/plan_yield_policy.h"
#include "mongo/util/duration.h"
#include "mongo/util/modules.h"

#include <cstddef>
#include <memory>
#include <string_view>
#include <vector>

#include <boost/optional/optional.hpp>

namespace mongo {
using namespace std::literals::string_view_literals;

extern FailPoint sleepWhileMultiplanning;

/**
 * A PlanStage for performing runtime plan selection. The caller is expected to construct a
 * 'MultiPlanStage', add candidate plans using the 'addPlan()' method, and then trigger runtime plan
 * selection by calling the 'pickBestPlan()' method.
 *
 * Partial result sets for each candidate are maintained in separate buffers. Once plan selection is
 * complete, the 'doWork()' method can be used to execute the winning plan. This will first unspool
 * the buffered results associated with the winning plan and then will continue execution of the
 * winning plan.
 */
class MultiPlanStage final : public RequiresCollectionStage {
public:
    static constexpr std::string_view kStageType = "MULTI_PLAN"sv;

    struct EstimationResult {
        // The total cost of all plans (sum of plan costs).
        cost_based_ranker::CostEstimate totalCost;
        // The productivity of the best plan.
        double bestPlanProductivity;
        // The number of documents retrieved by the best plan.
        size_t bestPlanNumResults;
    };

    /**
     * Callback function which gets called from 'pickBestPlan()'. The 'PlanRankingDecision' and
     * vector of candidate plans describe the outcome of multi-planning.
     */
    using OnPickBestPlan = std::function<void(const CanonicalQuery&,
                                              MultiPlanStage& mps,
                                              std::unique_ptr<plan_ranker::PlanRankingDecision>,
                                              std::vector<plan_ranker::CandidatePlan>&)>;


    /**
     * Constructs a 'MultiPlanStage'.
     *
     * The 'onPickBestPlan()' callback is invoked once plan selection is complete, with parameters
     * passed that describe the result of multi-planning. This ensures that the 'MultiPlanStage'
     * does not interact with either the classic or SBE plan caches directly.
     */
    MultiPlanStage(ExpressionContext* expCtx,
                   CollectionAcquisition collection,
                   const CanonicalQuery* cq,
                   OnPickBestPlan onPickBestPlan,
                   boost::optional<std::string> replanReason = boost::none,
                   bool addingCBRChosenPlanToPlanCache = false);

    bool isEOF() const final;

    StageState doWork(WorkingSetID* out) final;

    StageType stageType() const final {
        return STAGE_MULTI_PLAN;
    }

    std::unique_ptr<PlanStageStats> getStats() final;

    const SpecificStats* getSpecificStats() const final;

    const plan_ranker::CandidatePlan& getCandidate(size_t candidateIdx) const;
    boost::optional<double> getCandidateScore(size_t candidateIdx) const;

    /**
     * Adds a new candidate plan to be considered for selection by the MultiPlanStage trial period.
     */
    void addPlan(std::unique_ptr<QuerySolution> solution,
                 std::unique_ptr<PlanStage> root,
                 WorkingSet* sharedWs);

    size_t numCandidatePlans() const;

    /**
     * Runs the trial period by working all non-rejected candidate plans in round-robin fashion up
     * to a total of 'maxNumWorksPerPlan' works per plan or until one plan hits EOF, returns
     * 'targetNumResults' results, or buffers results reaching 'maxStashSizeBytes'.
     *
     * If Multiplan rate limiting is enabled, the function attempts to obtain a token per candidate
     * plan to proceed with multiplanning. If not enough tokens are available, the function waits
     * until either a plan is cached or the tokens become available. Once unblocked, the function
     * returns a RetryMultiPlanning error, which leads to query replanning. Ideally, a cached plan
     * will be available, avoiding the need for multiplanning.
     *
     * If 'yieldPolicy' is non-null, then all locks may be yielded in between round-robin works of
     * the candidate plans. By default, 'yieldPolicy' is null and no yielding will take place.
     *
     * Returns a non-OK status if query planning fails. In particular, this function returns
     * ErrorCodes::QueryPlanKilled if the query plan was killed during a yield.
     */
    Status runTrials(PlanYieldPolicy* yieldPolicy, trial_period::TrialPhaseConfig trialConfig);
    Status runTrials(PlanYieldPolicy* yieldPolicy);

    trial_period::TrialPhaseConfig getTrialPhaseConfig() const;

    /**
     * Picks a best plan based on the statistics collected during trials. All further calls to
     * doWork() will return results from the best plan. Ignores rejected plans.
     */
    Status pickBestPlan();

    /**
     * Returns true if a best plan has been chosen.
     */
    bool bestPlanChosen() const;

    /**
     * Returns the index of the best plan chosen, or boost::none if there is no such plan.
     */
    boost::optional<size_t> bestPlanIdx() const;

    /**
     * Returns the QuerySolution for the best plan, or NULL if no best plan.
     *
     * The MultiPlanStage retains ownership of the winning QuerySolution and returns an
     * unowned pointer.
     */
    const QuerySolution* bestSolution() const;

    /**
     * Returns the QuerySolution for the best plan, or NULL if no best plan.
     *
     * The MultiPlanStage does not retain ownership of the winning QuerySolution and returns
     * a unique pointer.
     */
    std::unique_ptr<QuerySolution> extractBestSolution();

    /**
     * Restores a previously extracted best solution back into the MultiPlanStage.
     */
    void restoreBestSolution(std::unique_ptr<QuerySolution> solution);

    /**
     * Returns true if the winning plan reached EOF during its trial period and false otherwise.
     * Illegal to call if the best plan has not yet been selected.
     */
    bool bestSolutionEof() const;

    /**
     * Estimate the cost and productivity of all plans based on actual execution statistics
     * collected during multi-planning.
     * Return:
     * - the total cost of all plans
     * - its productivity
     * - the number of retrieved documents
     */
    StatusWith<EstimationResult> estimateAllPlans() const;

    /**
     * Returns true if a backup plan was picked.
     * This is the case when the best plan has a blocking stage.
     * Exposed for testing.
     */
    bool hasBackupPlan() const;

    /**
     * Extracts all rejected plans along with their PlanStages for explain purposes.
     * Also extracts multiplanning stats of the winning plan, if any.
     */
    [[nodiscard]] PlanExplainerData extractPlanExplainerData();

    /**
     * Rejects all candidate plans except those with the given hashes without picking a best plan.
     * Rejecting a plan keeps it from being run in further calls to runTrials() and being considered
     * by pickBestPlan().
     * Needed before extracting rejected plans for explain when no best plan was chosen via MP.
     * Cannot be used if a best plan was already chosen.
     */
    void abandonTrialsExceptHashes(const boost::container::flat_set<size_t>& hashes);

    bool isStateSaved() {
        return _isStateSaved;
    }

    // Call when CBR has chosen the winning plan, before the finishing-up trial runs. Emits the
    // accumulated stats from the capped trial, then suppresses all further metric collection so
    // the finishing-up trial's work/time are not counted.
    void markCBRChoseWinner();

    // Emits the accumulated multi-planner metrics for a planning invocation whose winning plan was
    // chosen by CBR without running a new trial. Only the stats of the capped trial phase that ran
    // before CBR decided are emitted, and they are recorded as CBR-chosen rather than as
    // multiplanner-chosen works/time. Used by strategies that run a capped estimation trial
    // followed by a non-MP ranker (e.g., CBR), ensuring metrics are emitted exactly once per
    // planning invocation even when no finishing-up trial runs.
    void emitAccumulatedStatsForCBRChosenPlan();

    // Call when this MultiPlanStage is planning a subquery (e.g. a branch of an $or query).
    // Prevents increment of multiPlannerChoseWinningPlan counter.
    void markBranchPlanner() {
        _isBranchPlanner = true;
    }

protected:
    void doSaveStateRequiresCollection() final {
        _isStateSaved = true;
    }

    void doRestoreStateRequiresCollection() final {
        _isStateSaved = false;
    }

private:
    //
    // Have all our candidate plans do something.
    // If all our candidate plans fail, *objOut will contain
    // information on the failure.
    //

    /**
     * Calls work on each child plan in a round-robin fashion. We stop when any plan hits EOF,
     * returns targetNumResults results, or buffers results whose total size reaches the
     * maxStashSizeBytes budget.
     *
     * Returns true if we need to keep working the plans and false otherwise.
     */
    bool workAllPlans(const trial_period::TrialPhaseConfig& trialConfig,
                      PlanYieldPolicy* yieldPolicy);

    /**
     * Checks whether we need to perform either a timing-based yield or a yield for a document
     * fetch. If so, then uses 'yieldPolicy' to actually perform the yield.
     *
     * Throws an exception if yield recovery fails.
     */
    void tryYield(PlanYieldPolicy* yieldPolicy);

    /**
     * Controls the number of threads concurrently multiplanning for the same shape. More details
     * can be found in multi_plan_rate_limiter.h.
     */
    MultiPlanTicket rateLimit(PlanYieldPolicy* yieldPolicy, size_t candidatesSize);

    /**
     * Increments the multi-planner metrics with the accumulated trial-phase stats. The works/time
     * are attributed to CBR when CBR chose the winning plan, and to the multiplanner otherwise.
     */
    void emitAccumulatedStats(bool cbrChoseWinner);

    /**
     * Deletes all children, except for best and backup plans.
     *
     * This is necessary to release any resources that rejected plans might have.
     * For example, if multi-update can be done by scanning several indexes,
     * it will be slowed down by rejected index scans because of index cursors
     * that need to be reopeneed after every update.
     */
    void removeRejectedPlans();
    void rejectPlan(size_t planIdx);
    void switchToBackupPlan();
    void removeBackupPlan();

    static const int kNoSuchPlan = -1;

    // The query that we're trying to figure out the best solution to.
    // not owned here
    const CanonicalQuery* _query;

    // Callback provided by the caller to invoke, passing the results of the plan selection trial
    // period.
    OnPickBestPlan _onPickBestPlan;

    // Candidate plans. Each candidate includes a child PlanStage tree and QuerySolution. Ownership
    // of all QuerySolutions is retained here, and will *not* be transferred to the PlanExecutor
    // that wraps this stage. Ownership of the PlanStages will be in PlanStage::_children which maps
    // one-to-one with _candidates for the not-rejected plans. Rejected plans follow. See _rejected.
    std::vector<plan_ranker::CandidatePlan> _candidates;

    // Rejected plans in saved and detached state. Each element corresponds one-to-one to a
    // candidate in _candidates, following the not-rejected plans.
    std::vector<std::unique_ptr<PlanStage>> _rejected;

    // index into _candidates, of the winner of the plan competition
    // uses -1 / kNoSuchPlan when best plan is not (yet) known
    int _bestPlanIdx;

    // Because best solution may be "extracted", we need to cache best plan score for explain.
    boost::optional<double> _bestPlanScore;

    // index into _candidates, of the backup plan for sort
    // uses -1 / kNoSuchPlan when best plan is not (yet) known
    int _backupPlanIdx;

    // Count of the number of candidate plans that have failed during the trial period. The
    // multi-planner swallows resource exhaustion errors (QueryExceededMemoryLimitNoDiskUseAllowed).
    // This means that if one candidate involves a blocking sort, and the other does not, the entire
    // query will not fail if the blocking sort hits the limit on its allowed memory footprint.
    //
    // Arbitrary error codes are not swallowed by the multi-planner, since it is not know whether it
    // is safe for the query to continue executing.
    size_t _failureCount = 0u;

    // Stats
    MultiPlanStats _specificStats;

    bool _isStateSaved = false;

    // When planning is performed by CBR, sometimes the winning plan is wrapped in a MultiPlanStage
    // after being chosen in order to add the plan to the plan cache.
    // In this case planning is already complete in the sense that a winning plan has already been
    // chosen, so we do not want to collect metrics from this multiplanning stage (eg.
    // query.multiplanner.choseWinningPlan does not make sense to update, because the winning plan
    // had already been chosen by CBR). This boolean is used to conditionally increment metrics in
    // order to prevent this.
    // Also set by markCBRChoseWinner() (after emitting capped-trial stats) to suppress all metric
    // collection in the finishing-up trial.
    bool _shouldNotCollectMetrics = false;

    // Set by markBranchPlanner() when this MP is planning a subquery.
    // Prevents incrementing multiPlannerChoseWinningPlan since it does not choose the overall
    // winning plan. Does NOT affect accumulation of stats (time, works).
    bool _isBranchPlanner = false;

    // Counters accumulated across all runTrials() phases. Emitted once on the finishing-up trial
    // (!isCappedTrialPhase) or on the capped trial if it finishes with an early exit. When CBR
    // chooses the winner, only the capped trial's values are accumulated and they are emitted by
    // emitAccumulatedStatsForCBRChosenPlan().
    size_t _accumulatedNumPlans{0};
    size_t _accumulatedWorks{0};
    Microseconds _accumulatedMicros{0};
};

}  // namespace mongo
