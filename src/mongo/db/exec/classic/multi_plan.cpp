// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/db/exec/classic/multi_plan.h"

#include "mongo/base/error_codes.h"
#include "mongo/db/commands/server_status/histogram_server_status_metric.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/exec/classic/multi_plan_rate_limiter.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/collection_query_info.h"
#include "mongo/db/query/compiler/ce/exact/exact_cardinality_impl.h"
#include "mongo/db/query/compiler/optimizer/cost_based_ranker/cost_estimator.h"
#include "mongo/db/query/compiler/optimizer/cost_based_ranker/estimates.h"
#include "mongo/db/query/compiler/optimizer/cost_based_ranker/estimates_storage.h"
#include "mongo/db/query/plan_cache/classic_plan_cache.h"
#include "mongo/db/query/plan_cache/plan_cache_key_factory.h"
#include "mongo/db/query/plan_explainer.h"
#include "mongo/db/query/plan_explainer_factory.h"
#include "mongo/db/query/plan_ranker.h"
#include "mongo/db/query/plan_ranker_util.h"
#include "mongo/db/query/query_knobs/query_knob_configuration.h"
#include "mongo/db/query/query_optimization_knobs_gen.h"
#include "mongo/db/query/restore_context.h"
#include "mongo/db/service_context.h"
#include "mongo/db/stats/counters.h"
#include "mongo/db/storage/exceptions.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/atomic.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/duration.h"
#include "mongo/util/str.h"
#include "mongo/util/tick_source.h"

#include <algorithm>
#include <deque>
#include <memory>
#include <string>
#include <utility>

#include <boost/optional/optional.hpp>
#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery


namespace mongo {
using namespace cost_based_ranker;
using std::unique_ptr;


namespace {
/**
 * Approximate per-result byte accounting for working set members that hold no document (e.g.
 * RID_AND_IDX members produced by a covered index scan). Only the flat proxy fields are counted,
 * matching the intent of the trial stash byte budget without deep WorkingSet accounting.
 */
constexpr size_t kNonObjMemberProxyBytes = sizeof(RecordId) + sizeof(WorkingSetID);

void markShouldCollectTimingInfoOnSubtree(PlanStage* root) {
    root->markShouldCollectTimingInfo();
    for (auto&& child : root->getChildren()) {
        markShouldCollectTimingInfoOnSubtree(child.get());
    }
}

/**
 * Aggregation of the total number of microseconds spent (in the classic multiplanner) on planning
 * invocations whose winning plan was chosen by the multiplanner itself.
 */
auto& classicMicrosTotal =
    *MetricBuilder<DurationCounter64<Microseconds>>{"query.multiPlanner.classicMicros"};

/**
 * Aggregation of the total number of microseconds spent (in the classic multiplanner) on the capped
 * trial phase of planning invocations whose winning plan was chosen by CBR. The finishing-up trial
 * that runs after CBR picks a plan is not measured here.
 */
auto& cbrChosenMicrosTotal =
    *MetricBuilder<DurationCounter64<Microseconds>>{"query.multiPlanner.cbrChosenMicros"};

/**
 * Aggregation of the total number of "works" performed (in the classic multiplanner) on planning
 * invocations whose winning plan was chosen by the multiplanner itself.
 */
auto& classicWorksTotal = *MetricBuilder<Counter64>{"query.multiPlanner.classicWorks"};

/**
 * Aggregation of the total number of "works" performed during the capped trial phase of planning
 * invocations whose winning plan was chosen by CBR. The finishing-up trial that runs after CBR
 * picks a plan is not measured here.
 */
auto& cbrChosenWorksTotal = *MetricBuilder<Counter64>{"query.multiPlanner.cbrChosenWorks"};

/**
 * Aggregation of the total number of invocations (of the classic multiplanner).
 */
auto& classicCount = *MetricBuilder<Counter64>{"query.multiPlanner.classicCount"};

/**
 * Aggregation of the total number of candidate plans.
 */
auto& classicNumPlansTotal = *MetricBuilder<Counter64>{"query.multiPlanner.classicNumPlans"};

/**
 * An element in this histogram is the number of microseconds spent in an invocation (of the
 * classic multiplanner) whose winning plan was chosen by the multiplanner itself.
 */
auto& classicMicrosHistogram =
    *MetricBuilder<HistogramServerStatusMetric>{"query.multiPlanner.histograms.classicMicros"}.bind(
        HistogramServerStatusMetric::computeBounds<uint64_t>(11, 1024, 4));

/**
 * An element in this histogram is the number of microseconds spent in the capped trial phase of an
 * invocation (of the classic multiplanner) whose winning plan was chosen by CBR.
 */
auto& cbrChosenMicrosHistogram =
    *MetricBuilder<HistogramServerStatusMetric>{"query.multiPlanner.histograms.cbrChosenMicros"}
         .bind(HistogramServerStatusMetric::computeBounds<uint64_t>(11, 1024, 4));

/**
 * An element in this histogram is the number of "works" performed during an invocation (of the
 * classic multiplanner) whose winning plan was chosen by the multiplanner itself.
 */
auto& classicWorksHistogram =
    *MetricBuilder<HistogramServerStatusMetric>{"query.multiPlanner.histograms.classicWorks"}.bind(
        HistogramServerStatusMetric::computeBounds<uint64_t>(9, 128, 2));

/**
 * An element in this histogram is the number of "works" performed during the capped trial phase of
 * an invocation (of the classic multiplanner) whose winning plan was chosen by CBR.
 */
auto& cbrChosenWorksHistogram =
    *MetricBuilder<HistogramServerStatusMetric>{"query.multiPlanner.histograms.cbrChosenWorks"}
         .bind(HistogramServerStatusMetric::computeBounds<uint64_t>(9, 128, 2));

/**
 * An element in this histogram is the number of plans in the candidate set of an invocation (of the
 * classic multiplanner).
 */
auto& classicNumPlansHistogram =
    *MetricBuilder<HistogramServerStatusMetric>{"query.multiPlanner.histograms.classicNumPlans"}
         .bind(HistogramServerStatusMetric::computeBounds<uint64_t>(5, 2, 2));

/**
 * Total number of times multiplanning stopped because a plan hit EOF.
 */
auto& multiPlannerHitEofTotal =
    *MetricBuilder<Counter64>{"query.multiPlanner.stoppingCondition.hitEof"};

/**
 * Total number of times multiplanning stopped because a plan hit the numResults limit.
 */
auto& multiPlannerHitResultsLimitTotal =
    *MetricBuilder<Counter64>{"query.multiPlanner.stoppingCondition.hitResultsLimit"};

/**
 * Total number of times multiplanning stopped because a plan hit the stash byte limit.
 */
auto& multiPlannerHitStashSizeLimitTotal =
    *MetricBuilder<Counter64>{"query.multiPlanner.stoppingCondition.hitStashSizeLimit"};

/**
 * Total number of times multiplanning stopped because a plan hit the numWorks limit.
 */
auto& multiPlannerHitWorksLimitTotal =
    *MetricBuilder<Counter64>{"query.multiPlanner.stoppingCondition.hitWorksLimit"};

/**
 * Total number of times multiplanning failed because all candidates hit the memory limit.
 */
auto& multiPlannerAllPlansHitMemoryLimitTotal =
    *MetricBuilder<Counter64>{"query.multiPlanner.allPlansHitMemoryLimit"};

/**
 * Aggregation of the total number of times multiplanning chose the winning plan. With the
 * introduction of the mixed plan ranker, this may differ from the number of times multiplanning is
 * invoked.
 */
auto& multiPlannerChoseWinningPlan =
    *MetricBuilder<Counter64>{"query.multiPlanner.choseWinningPlan"};

/**
 * Total number of times the winning plan errored and we switched to the backup plan.
 */
auto& multiPlannerSwitchedToBackupPlan =
    *MetricBuilder<Counter64>{"query.multiPlanner.switchedToBackupPlan"};
}  // namespace

MONGO_FAIL_POINT_DEFINE(sleepWhileMultiplanning);

MultiPlanStage::MultiPlanStage(ExpressionContext* expCtx,
                               CollectionAcquisition collection,
                               const CanonicalQuery* cq,
                               OnPickBestPlan onPickBestPlan,
                               boost::optional<std::string> replanReason,
                               bool addingCBRChosenPlanToPlanCache)
    : RequiresCollectionStage(kStageType, expCtx, collection),
      _query(cq),
      _onPickBestPlan(std::move(onPickBestPlan)),
      _bestPlanIdx(kNoSuchPlan),
      _backupPlanIdx(kNoSuchPlan),
      _shouldNotCollectMetrics(addingCBRChosenPlanToPlanCache) {
    _specificStats.replanReason = replanReason;
}

void MultiPlanStage::addPlan(std::unique_ptr<QuerySolution> solution,
                             std::unique_ptr<PlanStage> root,
                             WorkingSet* ws) {
    _children.emplace_back(std::move(root));
    _candidates.push_back({std::move(solution), _children.back().get(), ws});

    // Tell the new candidate plan that it must collect timing info. This timing info will
    // later be stored in the plan cache, and may be used for explain output.
    PlanStage* newChild = _children.back().get();
    markShouldCollectTimingInfoOnSubtree(newChild);
}

bool MultiPlanStage::isEOF() const {
    // If _bestPlanIdx hasn't been found, can't be at EOF
    if (!bestPlanChosen()) {
        return false;
    }

    // We must have returned all our cached results
    // and there must be no more results from the best plan.
    auto& bestPlan = _candidates[_bestPlanIdx];
    return bestPlan.results.empty() && bestPlan.root->isEOF();
}

PlanStage::StageState MultiPlanStage::doWork(WorkingSetID* out) {
    auto& bestPlan = _candidates[_bestPlanIdx];

    // Look for an already produced result that provides the data the caller wants.
    if (!bestPlan.results.empty()) {
        *out = bestPlan.results.front();
        bestPlan.results.pop_front();
        return PlanStage::ADVANCED;
    }

    // best plan had no (or has no more) cached results

    StageState state;
    try {
        state = bestPlan.root->work(out);
    } catch (const ExceptionFor<ErrorCodes::QueryExceededMemoryLimitNoDiskUseAllowed>&) {
        // The winning plan ran out of memory. If we have a backup plan with no blocking states,
        // then switch to it.
        if (!hasBackupPlan()) {
            throw;
        }

        LOGV2_DEBUG(20588, 5, "Best plan errored, switching to backup plan");
        multiPlannerSwitchedToBackupPlan.increment();

        CollectionQueryInfo::get(collectionPtr())
            .getPlanCache()
            ->remove(plan_cache_key_factory::make<PlanCacheKey>(*_query, collection()));

        switchToBackupPlan();
        return _candidates[_bestPlanIdx].root->work(out);
    }

    if (hasBackupPlan() && PlanStage::ADVANCED == state) {
        LOGV2_DEBUG(20589, 5, "Best plan had a blocking stage, became unblocked");
        removeBackupPlan();
    }

    return state;
}

void MultiPlanStage::tryYield(PlanYieldPolicy* yieldPolicy) {
    // These are the conditions which can cause us to yield:
    //   1) The yield policy's timer elapsed, or
    //   2) some stage requested a yield, or
    //   3) we need to yield and retry due to a WriteConflictException.
    // In all cases, the actual yielding happens here.
    if (yieldPolicy->shouldYieldOrInterrupt(expCtx()->getOperationContext())) {
        uassertStatusOK(yieldPolicy->yieldOrInterrupt(
            expCtx()->getOperationContext(), nullptr, RestoreContext::RestoreType::kYield));
    }
}

MultiPlanTicket MultiPlanStage::rateLimit(PlanYieldPolicy* yieldPolicy,
                                          const size_t candidatesSize) {
    auto& rateLimiter = MultiPlanRateLimiter::get(opCtx()->getServiceContext());

    auto ticketManager =
        rateLimiter.getTicketManager(opCtx(), collection(), *_query, candidatesSize);
    // Attempt to acquire tickets immediately without waiting.
    auto ticket = ticketManager.tryAcquire();
    if (!ticket) {
        // Tickets were not immediately required. We will yield all resources/relinquish all locks
        // and then wait for tickets. When tickets are available, the locks will be reacquired
        // and then multiplanning will resume.
        auto whileYieldingFn = [&ticketManager, &ticket] {
            ticket = ticketManager.waitForTicket();
        };
        uassertStatusOK(yieldPolicy->yieldOrInterrupt(
            expCtx()->getOperationContext(), whileYieldingFn, RestoreContext::RestoreType::kYield));
    }
    tassert(10330201, "A multi-plan ticket must be obtained to proceed", ticket.has_value());
    return std::move(ticket.value());
}

size_t MultiPlanStage::numCandidatePlans() const {
    return _candidates.size();
}

Status MultiPlanStage::runTrials(PlanYieldPolicy* yieldPolicy) {
    return runTrials(yieldPolicy, getTrialPhaseConfig());
}

Status MultiPlanStage::runTrials(PlanYieldPolicy* yieldPolicy,
                                 trial_period::TrialPhaseConfig trialConfig) {
    if (_isStateSaved) {
        restoreState(&collectionPtr());
    }

    tassert(11521900,
            "Running trials for multi-plan stage when we already have a solution.",
            !bestPlanChosen());

    tassert(11482700,
            "Running trials for multi-plan stage when we have a winning candidate! We "
            "should be choosing the best plan instead.",
            !_specificStats.earlyExit);

    const size_t childrenSize = _children.size();

    const auto concurrentMultiPlanJobs =
        MultiPlanRateLimiter::concurrentMultiPlansCounter.addAndFetch(childrenSize);
    ON_BLOCK_EXIT([childrenSize]() {
        MultiPlanRateLimiter::concurrentMultiPlansCounter.subtractAndFetch(childrenSize);
    });

    boost::optional<MultiPlanTicket> multiPlanTicket{};
    if (expCtx()->getIfrContext()->getSavedFlagValue(feature_flags::gfeatureFlagMultiPlanLimiter) &&
        concurrentMultiPlanJobs > internalQueryConcurrentMultiPlanningThreshold.load() &&
        yieldPolicy->canAutoYield()) {
        multiPlanTicket = rateLimit(yieldPolicy, childrenSize);
        if (!expCtx()->wasRateLimited() && multiPlanTicket->isTicketHolderReleased()) {
            // A ticket holder is usually released when the corresponing plan cache entry has been
            // created.
            // If the query has already been rate-limited it means that the plan cache entry was
            // created and invalidated so we just continue with multi-planning.
            return Status(ErrorCodes::RetryMultiPlanning, "Retry planning");
        }
    }

    if (MONGO_unlikely(sleepWhileMultiplanning.shouldFail())) {
        sleepWhileMultiplanning.execute(
            [&](const BSONObj& data) { sleepmillis(data["ms"].numberInt()); });
    }
    // Adds the amount of time taken by pickBestPlan() to executionTime. There's lots of execution
    // work that happens here, so this is needed for the time accounting to make sense.
    auto optTimer = getOptTimer();

    auto tickSource = opCtx()->getServiceContext()->getTickSource();
    auto startTicks = tickSource->getTicks();

    // Record numPlans from the first trial only (not overwritten on subsequent calls).
    if (!_shouldNotCollectMetrics && _accumulatedNumPlans == 0) {
        _accumulatedNumPlans = childrenSize;
    }

    try {
        // Work the plans, stopping when a plan hits EOF, returns some fixed number of results, or
        // reaches the stash byte budget.
        size_t ix = 0;
        bool moreToDo = true;
        for (; ix < trialConfig.maxNumWorksPerPlan && moreToDo; ++ix) {
            moreToDo = workAllPlans(trialConfig, yieldPolicy);
        }
        auto totalWorks = ix * childrenSize;

        if (!_shouldNotCollectMetrics) {
            _accumulatedWorks += totalWorks;
        }

        if (moreToDo && !trialConfig.isCappedTrialPhase && !_shouldNotCollectMetrics) {
            multiPlannerHitWorksLimitTotal.incrementRelaxed();
        }

        // The condition for candidates that met no early-exit condition of their own. 'moreToDo'
        // distinguishes the two reasons the works loop above can end: still true means it ran to
        // the per-plan budget, false means some candidate exited early and stopped the trial for
        // everyone, leaving the rest with budget to spare. This is the same discriminator the
        // 'multiPlannerHitWorksLimitTotal' counter uses.
        const auto noEarlyExitCondition = moreToDo ? MultiPlannerStopCondition::kExhaustedBudget
                                                   : MultiPlannerStopCondition::kTrialEndedEarly;

        // Count the results this trial phase produced and set the stop condition of each
        // candidate that ran it. This loop and the capped-phase-stats loop below cover only
        // _candidates[0..childrenSize) - the non-rejected set workAllPlans() iterates; a candidate
        // rejected before this phase (e.g. abandoned when CBR chose the winner) keeps the stop
        // condition its own trial ended with.
        size_t numDocsFound = 0;
        for (size_t i = 0; i < childrenSize; ++i) {
            auto& candidate = _candidates[i];
            numDocsFound += candidate.results.size();
            // Every candidate of this phase now has a stop condition. A candidate that ended its
            // own trial - by reaching EOF, filling the batch, or reaching the stash byte budget -
            // keeps the reason workAllPlans() recorded. Other candidates that did not end their
            // trial early will get the "no early exit" reason. In the capped trial flow this may
            // set a no-early-exit condition for a candidate that a later trial phase resumes and
            // exits early - that phase overwrites it with the real reason. The capped phase's own
            // value is saved below ('estimatePhaseStopCondition'). A candidate that failed in a
            // recoverable fashion already recorded kFailed at the moment it failed - so the status
            // check preserves that reason rather than overwriting it.
            const bool endedItsOwnTrial =
                candidate.stopCondition == MultiPlannerStopCondition::kEof ||
                candidate.stopCondition == MultiPlannerStopCondition::kFullBatch ||
                candidate.stopCondition == MultiPlannerStopCondition::kStashSizeLimit;
            if (!endedItsOwnTrial && candidate.status.isOK()) {
                candidate.stopCondition = noEarlyExitCondition;
            }
        }

        // At the end of a capped trial phase, save a copy of each candidate's stats and stop
        // condition before a resumed phase keeps adding to the same counters. V3 explain reports
        // the capped phase's stats as the estimate phase and computes the finalize phase as the
        // cumulative counters minus the capped phase's.
        if (trialConfig.isCappedTrialPhase && _query->getExplain()) {
            for (size_t i = 0; i < childrenSize; ++i) {
                auto& candidate = _candidates[i];
                candidate.estimatePhaseStats = candidate.root->getStats();
                candidate.estimatePhaseStopCondition = candidate.stopCondition;
            }
        }

        _specificStats.totalWorks += totalWorks;
        _specificStats.numResultsFound = numDocsFound;
        _specificStats.numCandidatePlans = _candidates.size();
        _specificStats.earlyExit = !moreToDo;
    } catch (DBException& e) {
        return e.toStatus().withContext("error while multiplanner was selecting best plan");
    }

    if (!_shouldNotCollectMetrics) {
        auto durationMicros =
            tickSource->ticksTo<Microseconds>(tickSource->getTicks() - startTicks);
        _accumulatedMicros += durationMicros;
    }

    // Emit accumulated metrics once on the last runTrials() call. That is either:
    //  - sole trial in normal MP flow;
    //  - a non-capped finishing-up trial in automatic flow
    //  - a capped trial that exited early, so this is the only place to emit.
    // In all of these cases the winning plan ends up being chosen by the multiplanner, so the
    // accumulated works/time are attributed to it. (When CBR chooses the winner, the stats are
    // emitted by emitAccumulatedStatsForCBRChosenPlan() instead and _accumulatedWorks/
    // _accumulatedMicros hold only the capped trial's values.)
    if (!_shouldNotCollectMetrics &&
        (!trialConfig.isCappedTrialPhase || _specificStats.earlyExit)) {
        emitAccumulatedStats(/*cbrChoseWinner=*/false);
    }

    // Save state after running trials so that we are safe to yield or do other things
    // (like run CBR)
    saveState();

    return Status::OK();
}

void MultiPlanStage::emitAccumulatedStatsForCBRChosenPlan() {
    if (_shouldNotCollectMetrics) {
        return;
    }
    emitAccumulatedStats(/*cbrChoseWinner=*/true);
}

void MultiPlanStage::emitAccumulatedStats(bool cbrChoseWinner) {
    classicNumPlansHistogram.increment(_accumulatedNumPlans);
    classicNumPlansTotal.increment(_accumulatedNumPlans);
    classicCount.increment();
    if (cbrChoseWinner) {
        cbrChosenWorksHistogram.increment(_accumulatedWorks);
        cbrChosenWorksTotal.increment(_accumulatedWorks);
        cbrChosenMicrosHistogram.increment(durationCount<Microseconds>(_accumulatedMicros));
        cbrChosenMicrosTotal.increment(_accumulatedMicros);
    } else {
        classicWorksHistogram.increment(_accumulatedWorks);
        classicWorksTotal.increment(_accumulatedWorks);
        classicMicrosHistogram.increment(durationCount<Microseconds>(_accumulatedMicros));
        classicMicrosTotal.increment(_accumulatedMicros);
    }
}

void MultiPlanStage::markCBRChoseWinner() {
    emitAccumulatedStatsForCBRChosenPlan();
    _shouldNotCollectMetrics = true;
}

trial_period::TrialPhaseConfig MultiPlanStage::getTrialPhaseConfig() const {
    const double collFraction =
        trial_period::getCollFractionPerCandidatePlan(*_query, _candidates.size());
    const auto& queryKnobConfiguration = _query->getExpCtx()->getQueryKnobConfiguration();

    const size_t numWorks = trial_period::getTrialPeriodMaxWorks(
        opCtx(), collectionPtr(), queryKnobConfiguration.getPlanEvaluationWorks(), collFraction);

    size_t numResults = trial_period::getTrialPeriodNumToReturn(*_query);
    const size_t maxStashSizeBytes = trial_period::getEffectiveStashSizeLimitBytes(
        queryKnobConfiguration.getClassicPlanEvaluationMaxMemoryBytes());
    return {.maxNumWorksPerPlan = numWorks,
            .targetNumResults = numResults,
            .maxStashSizeBytes = maxStashSizeBytes};
}

Status MultiPlanStage::pickBestPlan() {
    if (_isStateSaved) {
        restoreState(&collectionPtr());
    }

    tassert(11484502, "Picking best plan without having run trials", _specificStats.totalWorks > 0);

    // Create a span on the candidate set to avoid considering any plans we have rejected so far.
    // (see _candidates)
    // After picking best plan, ranking will own plan stats from candidate solutions (winner and
    // losers).
    auto statusWithRanking = plan_ranker::pickBestPlan(
        std::span(_candidates.begin(), _candidates.begin() + _children.size()), *_query);
    if (!statusWithRanking.isOK()) {
        return statusWithRanking.getStatus();
    }

    auto ranking = std::move(statusWithRanking.getValue());
    // Since the status was ok there should be a ranking containing at least one successfully ranked
    // plan.
    tassert(11051637, "Expecting plan ranking decision to be made", ranking);
    _bestPlanIdx = ranking->candidateOrder[0];

    MONGO_verify(_bestPlanIdx >= 0 && _bestPlanIdx < static_cast<int>(_candidates.size()));

    auto& bestCandidate = _candidates[_bestPlanIdx];
    const auto& alreadyProduced = bestCandidate.results;
    const auto& bestSolution = bestCandidate.solution;

    LOGV2_DEBUG(20590,
                5,
                "Winning solution",
                "bestSolution"_attr = redact(bestSolution->toString()),
                "bestSolutionHash"_attr = bestSolution->hash());

    if (logv2::shouldLog(MONGO_LOGV2_DEFAULT_COMPONENT, logv2::LogSeverity::Debug(2))) {
        // We only want to create the explainer if we are actually going to log the plan summary.
        auto explainer =
            plan_explainer_factory::make(bestCandidate.root, bestSolution->_enumeratorExplainInfo);
        LOGV2_DEBUG(20591, 2, "Winning plan", "planSummary"_attr = explainer->getPlanSummary());
    }

    _backupPlanIdx = kNoSuchPlan;
    if (bestSolution->hasBlockingStage && (0 == alreadyProduced.size())) {
        LOGV2_DEBUG(20592, 5, "Winner has blocking stage, looking for backup plan...");
        for (auto&& ix : ranking->candidateOrder) {
            if (!_candidates[ix].solution->hasBlockingStage) {
                LOGV2_DEBUG(20593, 5, "Backup child", "ix"_attr = ix);
                _backupPlanIdx = ix;
                break;
            }
        }
    }

    // Invoke the callback provided on construction, passing 'ranking' and '_candidates' to describe
    // the results of plan selection.
    _onPickBestPlan(*_query, *this, std::move(ranking), _candidates);

    removeRejectedPlans();

    // Increment the server status metric when MP genuinely chose the winner. Skip for CBR-chosen
    // plans (where MP is only used for plan-cache hydration) and for branch planners.
    // Note: planSelectionStrategy is decided by the plan ranking strategy, not here.
    if (!_shouldNotCollectMetrics && !_isBranchPlanner) {
        multiPlannerChoseWinningPlan.increment();
    }

    return Status::OK();
}

bool MultiPlanStage::workAllPlans(const trial_period::TrialPhaseConfig& trialConfig,
                                  PlanYieldPolicy* yieldPolicy) {
    const size_t numResults = trialConfig.targetNumResults;
    const size_t maxStashSizeBytes = trialConfig.maxStashSizeBytes;

    bool doneWorking = false;

    // Avoid working plans we have rejected.
    for (size_t ix = 0; ix < _children.size(); ++ix) {
        auto& candidate = _candidates[ix];
        if (!candidate.status.isOK()) {
            continue;
        }

        // Might need to yield between calls to work due to the timer elapsing.
        tryYield(yieldPolicy);

        WorkingSetID id = WorkingSet::INVALID_ID;
        PlanStage::StageState state;
        try {
            state = candidate.root->work(&id);
        } catch (const ExceptionFor<ErrorCodes::QueryExceededMemoryLimitNoDiskUseAllowed>& ex) {
            // If a candidate fails due to exceeding allowed resource consumption, then mark the
            // candidate as failed but proceed with the multi-plan trial period. The MultiPlanStage
            // as a whole only fails if _all_ candidates hit their resource consumption limit, or if
            // a different, query-fatal error code is thrown.
            candidate.status = ex.toStatus();
            // The failure is what ended this candidate's trial. Recording it keeps every candidate
            // that ran a trial reporting a stop condition: a failed candidate is ranked out but
            // still displayed among the rejected plans, carrying the counters it accumulated
            // before failing.
            candidate.stopCondition = MultiPlannerStopCondition::kFailed;
            ++_failureCount;

            // If all children have failed, then rethrow. Otherwise, swallow the error and move onto
            // the next candidate plan.
            if (_failureCount == _candidates.size()) {
                if (!_shouldNotCollectMetrics) {
                    multiPlannerAllPlansHitMemoryLimitTotal.incrementRelaxed();
                }
                throw;
            }

            continue;
        }

        if (PlanStage::ADVANCED == state) {
            // Save result for later.
            WorkingSetMember* member = candidate.data->get(id);
            // Ensure that the BSONObj underlying the WorkingSetMember is owned in case we choose to
            // return the results from the 'candidate' plan.
            member->makeObjOwnedIfNeeded();
            candidate.results.push_back(id);

            candidate.stashSizeBytes += member->hasObj() ? member->doc.value().getApproximateSize()
                                                         : kNonObjMemberProxyBytes;

            // Once a plan returns enough results, stop working.
            const bool isEof = candidate.root->isEOF();
            if (candidate.results.size() >= numResults || isEof) {
                // Reaching EOF on the same work() call that produced a result is an EOF exit, even
                // when the result also completed the batch: the plan is out of results either way.
                candidate.stopCondition =
                    isEof ? MultiPlannerStopCondition::kEof : MultiPlannerStopCondition::kFullBatch;
                doneWorking = true;

                if (!_shouldNotCollectMetrics) {
                    multiPlannerHitResultsLimitTotal.incrementRelaxed();
                }
            } else if (candidate.stashSizeBytes >= maxStashSizeBytes) {
                // The result that crossed the budget is kept and the candidate is scored on its
                // partial stats. Reaching this branch means the results/EOF checks above did not
                // fire, so kEof > kFullBatch > kStashSizeLimit on a single work() call.
                candidate.stopCondition = MultiPlannerStopCondition::kStashSizeLimit;
                doneWorking = true;

                if (!_shouldNotCollectMetrics) {
                    multiPlannerHitStashSizeLimitTotal.incrementRelaxed();
                }
            }
        } else if (PlanStage::IS_EOF == state) {
            // First plan to hit EOF wins automatically.  Stop evaluating other plans.
            // Assumes that the ranking will pick this plan.
            doneWorking = true;
            candidate.stopCondition = MultiPlannerStopCondition::kEof;

            if (!_shouldNotCollectMetrics) {
                multiPlannerHitEofTotal.incrementRelaxed();
            }
        } else if (PlanStage::NEED_YIELD == state) {
            // Run-time plan selection occurs before a WriteUnitOfWork is opened and it's not
            // subject to TemporarilyUnavailableException's.
            invariant(!expCtx()->getTemporarilyUnavailableException());
            if (!yieldPolicy->canAutoYield()) {
                throwWriteConflictException(
                    "Write conflict during multi-planning selection period "
                    "and yielding is disabled.");
            }

            if (yieldPolicy->canAutoYield()) {
                yieldPolicy->forceYield();
            }

            tryYield(yieldPolicy);
        }
    }

    return !doneWorking;
}

void MultiPlanStage::removeRejectedPlans() {
    // Move the best plan and the backup plan to the front of 'children'.
    if (_bestPlanIdx != 0) {
        std::swap(_children[_bestPlanIdx], _children[0]);
        std::swap(_candidates[_bestPlanIdx], _candidates[0]);
        if (_backupPlanIdx == 0) {
            _backupPlanIdx = _bestPlanIdx;
        }
        _bestPlanIdx = 0;
    }
    size_t startIndex = 1;
    if (_backupPlanIdx != kNoSuchPlan) {
        if (_backupPlanIdx != 1) {
            std::swap(_children[_backupPlanIdx], _children[1]);
            std::swap(_candidates[_backupPlanIdx], _candidates[1]);
            _backupPlanIdx = 1;
        }
        startIndex = 2;
    }

    auto rejectedOld = std::move(_rejected);
    // _rejected might be non-empty at this point, eg. if abandonTrialsExceptHash
    // has been called. Make sure any new additions to _rejected preceed the existing
    // candidates to ensure the parallelism between _candidates and _rejected.
    _rejected.reserve(rejectedOld.size() + _children.size() - startIndex);
    for (size_t i = startIndex; i < _children.size(); ++i) {
        rejectPlan(i);
    }
    for (auto&& oldRejection : rejectedOld) {
        _rejected.push_back(std::move(oldRejection));
    }
    _children.resize(startIndex);
}

void MultiPlanStage::switchToBackupPlan() {
    std::swap(_children[_backupPlanIdx], _children[_bestPlanIdx]);
    std::swap(_candidates[_backupPlanIdx], _candidates[_bestPlanIdx]);
    removeBackupPlan();
}

void MultiPlanStage::rejectPlan(size_t planIdx) {
    // Release the buffered results, which can hold owned copies of documents.
    auto& candidate = _candidates[planIdx];
    for (auto id : candidate.results) {
        candidate.data->free(id);
    }
    candidate.results.clear();

    auto rejectedPlan = std::move(_children[planIdx]);
    if (opCtx() != nullptr) {
        rejectedPlan->saveState();
        rejectedPlan->detachFromOperationContext();
    }
    _rejected.emplace_back(std::move(rejectedPlan));
}

void MultiPlanStage::removeBackupPlan() {
    rejectPlan(_backupPlanIdx);
    _children.resize(1);
    _backupPlanIdx = kNoSuchPlan;
}

bool MultiPlanStage::hasBackupPlan() const {
    return kNoSuchPlan != _backupPlanIdx;
}

[[nodiscard]] PlanExplainerData MultiPlanStage::extractPlanExplainerData() {
    tassert(11540200,
            "expected some plans to have been rejected before extracting their explain data",
            _candidates.size() == 1 || _rejected.size() > 0 ||
                (hasBackupPlan() && _candidates.size() == 2));
    PlanExplainerData planExplainerData;
    planExplainerData.rejectedPlansWithStages.reserve(_rejected.size());

    if (bestPlanChosen()) {
        planExplainerData.multiPlannerWinningPlanTrialStats =
            _candidates[_bestPlanIdx].root->getStats();
        planExplainerData.multiPlannerWinningPlanScore = getCandidateScore(_bestPlanIdx);
        planExplainerData.multiPlannerWinningPlanStopCondition =
            _candidates[_bestPlanIdx].stopCondition;
        // The capped phase's stats are moved, not cloned: this extraction is their only consumer.
        planExplainerData.multiPlannerWinningPlanEstimateStats =
            std::move(_candidates[_bestPlanIdx].estimatePhaseStats);
        planExplainerData.multiPlannerWinningPlanEstimateStopCondition =
            _candidates[_bestPlanIdx].estimatePhaseStopCondition;
    }

    for (size_t i = 0; i < _rejected.size(); ++i) {
        // Rejected plans are reordered after the non-rejected plans in the _candidates vector.
        // See _candidates and _rejected. These stage trees ran a multi-planning trial, so
        // their counters are trial statistics ('ranTrial').
        auto& candidate = _candidates[i + _children.size()];
        planExplainerData.rejectedPlansWithStages.push_back(
            {std::move(candidate.solution),
             std::move(_rejected[i]),
             /*ranTrial*/ true,
             candidate.adjustedScore,
             candidate.stopCondition,
             std::move(candidate.estimatePhaseStats),
             candidate.estimatePhaseStopCondition});
    }
    _rejected.clear();
    return planExplainerData;
}

void MultiPlanStage::abandonTrialsExceptHashes(const boost::container::flat_set<size_t>& hashes) {
    if (_isStateSaved) {
        restoreState(&collectionPtr());
    }

    tassert(11542002, "cannot abandon trials after best plan has been chosen", !bestPlanChosen());
    size_t idx;
    size_t matchCount = 0;
    for (idx = 0; idx < _candidates.size(); idx++) {
        if (hashes.contains(_candidates[idx].solution->hash())) {
            // Move the selected plan to the beginning
            std::swap(_candidates[matchCount], _candidates[idx]);
            std::swap(_children[matchCount], _children[idx]);
            matchCount++;
            if (matchCount == hashes.size()) {
                break;
            }
        }
    }
    tassert(11763501, "An expected plan was not found.", matchCount == hashes.size());

    // Reject all the other plans
    for (size_t idx = matchCount; idx < _candidates.size(); idx++) {
        rejectPlan(idx);
    }

    _children.resize(matchCount);
}

bool MultiPlanStage::bestPlanChosen() const {
    return kNoSuchPlan != _bestPlanIdx;
}

boost::optional<size_t> MultiPlanStage::bestPlanIdx() const {
    return {bestPlanChosen(), static_cast<size_t>(_bestPlanIdx)};
}

const QuerySolution* MultiPlanStage::bestSolution() const {
    if (_bestPlanIdx == kNoSuchPlan)
        return nullptr;

    return _candidates[_bestPlanIdx].solution.get();
}

std::unique_ptr<QuerySolution> MultiPlanStage::extractBestSolution() {
    if (_bestPlanIdx == kNoSuchPlan)
        return nullptr;

    _bestPlanScore = _candidates[_bestPlanIdx].solution->score;
    return std::move(_candidates[_bestPlanIdx].solution);
}

void MultiPlanStage::restoreBestSolution(std::unique_ptr<QuerySolution> solution) {
    tassert(12181200,
            "Restored plan must be non-null, and best plan must be chosen already.",
            solution != nullptr && bestPlanChosen());
    _candidates[_bestPlanIdx].solution = std::move(solution);
}

bool MultiPlanStage::bestSolutionEof() const {
    tassert(8523500, "The best plan is not chosen by the multi-planner", bestPlanChosen());
    auto& bestPlan = _candidates[_bestPlanIdx];
    return bestPlan.root->isEOF();
}

StatusWith<MultiPlanStage::EstimationResult> MultiPlanStage::estimateAllPlans() const {
    EstimateMap ceMap;
    CostEstimator costEstimator(ceMap);
    CostEstimate totalCost = zeroCost;
    double bestProductivity = 0.0;
    size_t bestPlanNumResults = 0;
    size_t numWorksPerPlan = _specificStats.totalWorks / numCandidatePlans();

    for (size_t ix = 0; ix < _candidates.size(); ++ix) {
        auto& candidate = _candidates[ix];
        const QuerySolution* plan = candidate.solution.get();
        const PlanStage* execPlan = candidate.root;

        const auto res = ce::ExactCardinalityImpl::calculateExactCardinality(plan, execPlan, ceMap);
        if (!res.isOK()) {
            return res.getStatus();
        }

        const auto planCost = costEstimator.estimatePlan(*plan);
        totalCost += planCost;

        // Queries with SKIP usually will not produce any documents within the allocated budget
        // TODO SERVER-115645 use the child of LIMIT/SORT nodes to estimate plan productivity
        //  Compute planProductivity from the statistics of the child node, and then use that to
        //  estimate the number of additional works needed to fill the skip value.
        //  For example: child productivity=0.3, skip=42, extra works needed to skip = 42/0.3
        //  StageType nodeType = plan->root()->getType();
        //  if (nodeType == STAGE_SKIP) {
        //      const auto childNode = plan->root()->children[0].get();
        //      extract childNode stats;
        //  }

        const size_t numDocs = candidate.results.size();
        if (const double planProductivity = static_cast<double>(numDocs) / numWorksPerPlan;
            planProductivity >= bestProductivity) {
            bestPlanNumResults = numDocs;
            bestProductivity = planProductivity;
        }
    }
    tassert(11306809, "Total MP cost must be > 0", approxGt(totalCost, zeroCost));
    return StatusWith<EstimationResult>({totalCost, bestProductivity, bestPlanNumResults});
}

unique_ptr<PlanStageStats> MultiPlanStage::getStats() {
    _commonStats.isEOF = isEOF();
    unique_ptr<PlanStageStats> ret =
        std::make_unique<PlanStageStats>(_commonStats, STAGE_MULTI_PLAN);
    ret->specific = std::make_unique<MultiPlanStats>(_specificStats);
    // Children will have 2 plans if we have a backup plan, and 1 plan if we don't.
    // We will only have a backup plan if has not been executed, otherwise it'd have been
    // either removed or used as the best plan.
    for (auto&& child : _children) {
        ret->children.emplace_back(child->getStats());
    }
    for (auto&& child : _rejected) {
        ret->children.emplace_back(child->getStats());
    }
    return ret;
}

const SpecificStats* MultiPlanStage::getSpecificStats() const {
    return &_specificStats;
}

const plan_ranker::CandidatePlan& MultiPlanStage::getCandidate(size_t candidateIdx) const {
    tassert(8223800,
            str::stream() << "Invalid candidate plan index: " << candidateIdx
                          << ", size: " << _candidates.size(),
            candidateIdx < _candidates.size());
    return _candidates[candidateIdx];
}

boost::optional<double> MultiPlanStage::getCandidateScore(size_t candidateIdx) const {
    tassert(5408301,
            str::stream() << "Invalid candidate plan index: " << candidateIdx
                          << ", size: " << _candidates.size(),
            candidateIdx < _candidates.size());
    if (candidateIdx == static_cast<size_t>(_bestPlanIdx) && !_candidates[candidateIdx].solution) {
        return _bestPlanScore;
    }
    return _candidates[candidateIdx].solution->score;
}

}  // namespace mongo
