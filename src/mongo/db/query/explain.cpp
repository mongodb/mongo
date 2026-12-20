// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/explain.h"

#include "mongo/base/error_codes.h"
#include "mongo/db/basic_types_gen.h"
#include "mongo/db/curop.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/exec/sbe/util/debug_print.h"
#include "mongo/db/matcher/expression.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/pipeline/plan_executor_pipeline.h"
#include "mongo/db/query/canonical_query.h"
#include "mongo/db/query/collation/collator_interface.h"
#include "mongo/db/query/compiler/optimizer/join/fallback_reason.h"
#include "mongo/db/query/explain_common.h"
#include "mongo/db/query/explain_policy.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/db/query/plan_cache/plan_cache.h"
#include "mongo/db/query/plan_cache/plan_cache_debug_info.h"
#include "mongo/db/query/plan_cache/plan_cache_key_factory.h"
#include "mongo/db/query/plan_enumerator/plan_enumerator_explain_info.h"
#include "mongo/db/query/plan_executor.h"
#include "mongo/db/query/plan_explainer_impl.h"
#include "mongo/db/query/plan_explainer_sbe.h"
#include "mongo/db/query/plan_ranking/plan_ranker_reason.h"
#include "mongo/db/query/plan_ranking/plan_selection_strategy.h"
#include "mongo/db/query/plan_ranking_decision.h"
#include "mongo/db/query/plan_summary_stats.h"
#include "mongo/db/query/query_execution_knobs_gen.h"
#include "mongo/db/query/query_knobs/query_knob_configuration.h"
#include "mongo/db/query/query_optimization_knobs_gen.h"
#include "mongo/db/query/query_settings.h"
#include "mongo/db/query/query_settings_decoration.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/duration.h"
#include "mongo/util/hex.h"
#include "mongo/util/overloaded_visitor.h"  // IWYU pragma: keep

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/cstdint.hpp>
#include <boost/none.hpp>
#include <boost/optional/optional.hpp>
#include <fmt/format.h>

namespace mongo {
namespace {
using namespace std::literals::string_view_literals;

/**
 * Appends the version-independent "general" queryPlanner information: namespace, parsed query,
 * collation, query settings, plan-cache hashes, optimization time, CE sampling metadata, and the
 * plan-enumerator limits. This block is identical across explain versions.
 */
void appendQueryPlannerCommonInfo(PlanExecutor* exec,
                                  const Explain::PlannerContext& plannerContext,
                                  const BSONObj& extraInfo,
                                  const SerializationContext& serializationContext,
                                  BSONObjBuilder& plannerBob) {
    plannerBob.append("namespace",
                      NamespaceStringUtil::serialize(exec->nss(), serializationContext));

    // In general we should have a canonical query, but sometimes we may avoid creating a canonical
    // query as an optimization (specifically, the update system does not canonicalize for idhack
    // updates). In these cases, 'query' is NULL.
    auto query = exec->getCanonicalQuery();

    if (query) {
        BSONObjBuilder parsedQueryBob(plannerBob.subobjStart("parsedQuery"));
        query->getPrimaryMatchExpression()->serialize(&parsedQueryBob, {});
        parsedQueryBob.doneFast();

        if (query->getCollator()) {
            plannerBob.append("collation", query->getCollator()->getSpec().toBSON());
        }

        // If there exists a matching index filter, set 'indexFilterSet' to false if query settings
        // set, as they have higher priority.
        auto& querySettings = query->getExpCtx()->getQuerySettings();
        if (auto querySettingsBSON = querySettings.toBSON(); !querySettingsBSON.isEmpty()) {
            plannerBob.append("querySettings", querySettingsBSON);
            plannerBob.append("indexFilterSet", false);
        } else {
            plannerBob.append("indexFilterSet", plannerContext.indexFilterSet);
        }
    }

    if (plannerContext.planCacheShapeHash) {
        // TODO SERVER-93305: Remove deprecated 'queryHash' usages.
        std::string planCacheShapeHashStr = zeroPaddedHex(*plannerContext.planCacheShapeHash);
        plannerBob.append("queryHash", planCacheShapeHashStr);
        plannerBob.append("planCacheShapeHash", planCacheShapeHashStr);
    }

    if (plannerContext.planCacheKeyHash) {
        plannerBob.append("planCacheKey", zeroPaddedHex(*plannerContext.planCacheKeyHash));
    }

    // TODO SERVER-132079: source the planning time from the executor's own explain data instead
    // of the per-operation diagnostics state.
    if (exec->getOpCtx() != nullptr) {
        const auto planningTimeOpt =
            CurOp::get(exec->getOpCtx())->debug().getAdditiveMetrics().planningTime;

        const Microseconds planningTime =
            planningTimeOpt ? planningTimeOpt.value() : Microseconds{0};

        plannerBob.appendNumber("optimizationTimeMillis",
                                durationCount<Milliseconds>(planningTime));
        plannerBob.appendNumber("optimizationTimeMicros",
                                durationCount<Microseconds>(planningTime));
    }

    if (!extraInfo.isEmpty()) {
        plannerBob.appendElements(extraInfo);
    }

    auto&& explainer = exec->getPlanExplainer();

    BSONObjBuilder joinOptimizerBob;
    if (const auto joinPlanCacheKeyHash = explainer.getJoinPlanCacheKeyHash();
        joinPlanCacheKeyHash.has_value()) {
        joinOptimizerBob.append("planCacheKey", zeroPaddedHex(*joinPlanCacheKeyHash));
    }

    if (const auto& joinMetrics = CurOp::get(exec->getOpCtx())->debug().joinOptimizationMetrics) {
        if (joinMetrics->fallbackReason) {
            joinOptimizerBob.append("fallbackReason",
                                    join_ordering::toReasonName(*joinMetrics->fallbackReason));
        }

        if (QueryKnobConfiguration::get(exec->getOpCtx()).getEnableDetailedJoinExplain()) {
            if (const auto& pe = joinMetrics->planEnumerationMetrics;
                pe && pe->numPlansEnumerated > 0) {
                joinOptimizerBob.appendNumber("numRejectedPlans", pe->numPlansEnumerated - 1);
            }

            BSONObjBuilder metricsBob(joinOptimizerBob.subobjStart("metrics"));
            metricsBob.appendNumber("joinModelingTimeMicros",
                                    static_cast<long long>(joinMetrics->joinModelingTimeMicros));
            metricsBob.appendNumber("typeInferenceTimeMicros",
                                    static_cast<long long>(joinMetrics->typeInferenceTimeMicros));
            const long long numTypeInferenceRequests = joinMetrics->numTypeInferenceRequests;
            const long long numNonArrayTypeInferenceRequests =
                joinMetrics->numNonArrayTypeInferenceRequests;
            metricsBob.appendNumber("numTypeInferenceRequests", numTypeInferenceRequests);
            metricsBob.appendNumber("numNonArrayTypeInferenceRequests",
                                    numNonArrayTypeInferenceRequests);
            metricsBob.appendNumber("sbeLoweringTimeMicros",
                                    static_cast<long long>(joinMetrics->sbeLoweringTimeMicros));
            if (const auto& pe = joinMetrics->planEnumerationMetrics) {
                metricsBob.appendNumber("samplingTimeMicros",
                                        static_cast<long long>(pe->samplingTimeMicros));
                metricsBob.appendNumber("cbrPlanningTimeMicros",
                                        static_cast<long long>(pe->cbrPlanningTimeMicros));
                metricsBob.appendNumber("planEnumerationTimeMicros",
                                        static_cast<long long>(pe->planEnumerationTimeMicros));
                metricsBob.appendNumber("ceTimeMicros", static_cast<long long>(pe->ceTimeMicros));
            }
            metricsBob.doneFast();

            if (const auto collections = explainer.getJoinCollectionsWithoutPageCount()) {
                BSONArrayBuilder collectionsBab(
                    joinOptimizerBob.subarrayStart("collectionsWithoutPageCount"));
                for (const auto& nss : *collections) {
                    collectionsBab.append(
                        NamespaceStringUtil::serialize(nss, serializationContext));
                }
            }
        }
    }

    if (const auto joinOptimizer = joinOptimizerBob.obj(); !joinOptimizer.isEmpty()) {
        plannerBob.append("joinOptimizer", joinOptimizer);
    }

    if (const auto ceSamplingMeta = explainer.getCeSamplingMetadata(); ceSamplingMeta.has_value()) {
        BSONObjBuilder ceSamplingMetaBob(plannerBob.subobjStart("ceSamplingMetadata"));
        for (const auto& [ns, meta] : ceSamplingMeta.value()) {
            BSONObjBuilder nsMetaBob(ceSamplingMetaBob.subobjStart(ns));
            nsMetaBob.append("sampleSource", meta.isPersisted ? "persisted" : "onTheFly");
            nsMetaBob.append("sampleTechnique", idlSerialize(meta.technique));
            if (meta.technique == ce::SamplingTechniqueEnum::kChunk) {
                tassert(12871302,
                        "numChunks must have a value when technique is chunk",
                        meta.numChunks);
                nsMetaBob.appendNumber("sampleNumChunks", *meta.numChunks);
            }
            nsMetaBob.appendNumber("sampleRequestedDocCount",
                                   static_cast<long long>(meta.requestedDocCount));
            nsMetaBob.appendNumber("sampleDocCount", static_cast<long long>(meta.docCount));
            nsMetaBob.appendNumber("sampleMemorySizeBytes",
                                   static_cast<long long>(meta.memorySizeBytes));
            tassert(13096900,
                    "sampleNumPages must only be set when the sample was persisted",
                    !meta.numPages || meta.isPersisted);
            if (meta.numPages) {
                nsMetaBob.appendNumber("sampleNumPages",
                                       static_cast<long long>(meta.numPages.value()));
            }
            tassert(12433203,
                    "SamplingMetadata::createdAt must be set before explain is generated",
                    meta.createdAt.has_value());
            nsMetaBob.appendDate("sampleCreatedAt", meta.createdAt.value());
        }
    }

    // Field statistics (analyze statType "fieldStats") that served estimates during planning.
    if (const auto fieldStatsMeta = explainer.getFieldStatsMetadata(); fieldStatsMeta.has_value()) {
        BSONObjBuilder fieldStatsBob(plannerBob.subobjStart("fieldStatsMetadata"));
        for (const auto& [ns, entries] : fieldStatsMeta.value()) {
            BSONObjBuilder nsBob(fieldStatsBob.subobjStart(ns));
            BSONArrayBuilder ndvArr(nsBob.subarrayStart("ndv"));
            for (const auto& entry : entries) {
                BSONObjBuilder entryBob(ndvArr.subobjStart());
                entryBob.append("fieldPaths", entry.sortedFieldPaths);
                entryBob.appendDate("collectedAt", entry.collectedAt);
            }
        }
    }
    auto&& enumeratorInfo = explainer.getEnumeratorInfo();
    plannerBob.append("maxIndexedOrSolutionsReached", enumeratorInfo.hitIndexedOrLimit);
    plannerBob.append("maxIndexedAndSolutionsReached", enumeratorInfo.hitIndexedAndLimit);
    plannerBob.append("maxScansToExplodeReached", enumeratorInfo.hitScanLimit);
    plannerBob.append("prunedSimilarIndexes", enumeratorInfo.prunedAnyIndexes);
}

/**
 * Appends 'parallelPlanner' to the queryPlanner section containing information about the planner's
 * decision and the parallel plan, if one was built.
 *
 * The section is only reported while parallel query is enabled, so that explain output is
 * unchanged for everyone else.
 * TODO SERVER-139183 Include 'parallelPlanner' unconditionally.
 */
void appendParallelPlanner(PlanExecutor* exec, BSONObjBuilder& plannerBob) {
    const auto* cq = exec->getCanonicalQuery();
    if (!cq || !cq->getExpCtx()->getQueryKnobConfiguration().isParallelQueryEnabled()) {
        return;
    }
    const auto& explainer = exec->getPlanExplainer();
    const auto info = explainer.getParallelPlanExplain();
    if (!info) {
        return;
    }
    BSONObjBuilder bob(plannerBob.subobjStart("parallelPlanner"));
    bob.append("decision", toStringData(info->decision));
    bob.append("reason", toStringData(info->reason));

    // TODO SERVER-137042 The parallel plan is serialized in the legacy node shape, even when the
    // surrounding explain is V3.
    if (const auto* parallelRoot = explainer.getParallelPlanRoot()) {
        BSONObjBuilder parallelBob(bob.subobjStart("parallelPlan"));
        statsToBSON(parallelRoot, &parallelBob, &plannerBob);
    }
}

/**
 * Appends 'planSummary' followed by the fields of 'planStats' to 'out'. The summary shares the
 * explain size threshold with the plan tree it summarizes.
 */
void appendPlanWithSummary(const std::vector<std::string>& planSummary,
                           const BSONObj& planStats,
                           BSONObjBuilder& out) {
    auto summary = BSON("planSummary" << planSummary);
    if (summary.objsize() + planStats.objsize() > internalQueryExplainSizeThresholdBytes.load()) {
        summary = BSON("planSummary" << BSON_ARRAY("..."));
    }
    out.appendElements(summary);
    out.appendElements(planStats);
}

/**
 * Adds the 'queryPlanner' explain section to the BSON object being built by 'out'.
 *
 * This is a helper for generating explain BSON. It is used by explainStages(...).
 *
 * - 'exec' is a PlanExecutor which executes the plan for the operation being explained.
 * - 'collection' is the collection used in the operation. The caller should hold an IS lock on the
 *    collection which the query is for, even if 'collection' is nullptr.
 * - 'extraInfo' specifies additional information to include into the output.
 * - 'out' is a builder for the explain output.
 */
void generatePlannerInfo(PlanExecutor* exec,
                         ExplainOptions::Verbosity verbosity,
                         const BSONObj& cmd,
                         const Explain::PlannerContext& plannerContext,
                         BSONObj extraInfo,
                         const SerializationContext& serializationContext,
                         BSONObjBuilder* out) {
    // generatePlannerInfo() renders the legacy queryPlanner output and must only be called with a
    // legacy verbosity; the V3 hooks translate V3 verbosities to legacy before delegating here.
    tassert(13076112,
            "generatePlannerInfo() must be called with a legacy (non-V3) verbosity",
            !ExplainOptions::isV3Verbosity(verbosity));
    BSONObjBuilder plannerBob(out->subobjStart("queryPlanner"));

    appendQueryPlannerCommonInfo(exec, plannerContext, extraInfo, serializationContext, plannerBob);

    auto&& explainer = exec->getPlanExplainer();
    auto plannerPolicy = explainPolicyFor(ExplainOptions::Verbosity::kQueryPlanner);
    if (explainPolicyFor(verbosity).hasByteCode()) {
        plannerPolicy = plannerPolicy.with(ExplainSettings::kBytecode);
    }
    auto&& [winningStats, _] = explainer.getWinningPlanStats(plannerPolicy);
    {
        BSONObjBuilder winningBob(plannerBob.subobjStart("winningPlan"));
        appendPlanWithSummary(explainer.getExplainPlanSummary(), winningStats, winningBob);
    }
    appendParallelPlanner(exec, plannerBob);

    BSONArrayBuilder bab{plannerBob.subarrayStart("rejectedPlans")};
    for (auto&& rejected : explainer.getRejectedPlans(ExplainOptions::Verbosity::kQueryPlanner)) {
        BSONObjBuilder rejectedBob(bab.subobjStart());
        appendPlanWithSummary(rejected.planSummary, rejected.planStatsTree, rejectedBob);
    }
    bab.doneFast();
    plannerBob.doneFast();
}

/**
 * Generates the execution stats section from the given 'PlanStatsDetails', adding the resulting
 * BSON document and specific execution metrics to 'out'.
 *
 * The 'totalTimeMillis' value passed here will be added to the top level of the execution stats
 * section, but will not affect the reporting of timing for individual stages. If 'totalTimeMillis'
 * is not set, we use the approximate timing information collected by the stages.
 *
 * The 'isTrialPeriodInfo' value indicates whether the function was called to generate the
 * stats collected during the trial period of the plan selection phase, i.e is this section being
 * generated for the 'allPlansExecution' field.
 *
 * Stats are generated at the verbosity specified by 'verbosity'.
 */
void generateSinglePlanExecutionInfo(const PlanExplainer::PlanStatsDetails& details,
                                     boost::optional<long long> totalTimeMicros,
                                     BSONObjBuilder* out,
                                     bool isTrialPeriodInfo,
                                     bool includeSpillingTotals = false) {
    auto&& [stats, summary] = details;
    tassert(11320910, "summary must not be null", summary);

    out->appendNumber("nReturned", static_cast<long long>(summary->nReturned));

    // Time elapsed could might be either precise or approximate.
    if (totalTimeMicros) {
        out->appendNumber("executionTimeMillis", *totalTimeMicros / 1000);
        out->appendNumber("executionTimeMicros", *totalTimeMicros);
    } else {
        appendExecutionTimeFields(*out, summary->executionTime);
    }

    out->appendNumber("totalKeysExamined", static_cast<long long>(summary->totalKeysExamined));
    out->appendNumber("totalDocsExamined", static_cast<long long>(summary->totalDocsExamined));

    if (includeSpillingTotals) {
        explain_common::appendTotalSpillingStats(summary->getTotalSpillingStats(), out);
    }

    if (summary->planFailed) {
        out->appendBool("failed", true);
    }

    // Only the scores calculated from the trial period should be outputted alongside each plan
    // in 'allPlansExecution' and not alongside the winning plan stats in 'executionStats'.
    if (isTrialPeriodInfo && summary->score) {
        out->appendNumber("score", *summary->score);
    }

    // Add the tree of stages, with individual execution stats for each stage.
    out->append("executionStages", stats);
}

/**
 * Adds the "executionStats" field to out. Assumes that the PlanExecutor has already been executed
 * to the point of reaching EOF. Also assumes the verbosity's policy has exec stats
 * (ExplainPolicy::hasExecStats()).
 *
 * If the policy also has all-plans stats (ExplainPolicy::hasAllPlansStats()), it will include the
 * "allPlansExecution" array.
 *
 * - 'execPlanStatus' is OK if the query was exected successfully, or a non-OK status if there
 *   was a runtime error.
 */
void generateExecutionInfo(PlanExecutor* exec,
                           ExplainOptions::Verbosity verbosity,
                           Status executePlanStatus,
                           boost::optional<PlanExplainer::PlanStatsDetails> winningPlanTrialStats,
                           BSONObjBuilder* out) {
    // Like generatePlannerInfo(), this renders legacy output and must only receive a legacy
    // verbosity; the V3 hooks translate V3 verbosities to legacy before delegating here.
    tassert(13076113,
            "generateExecutionInfo() must be called with a legacy (non-V3) verbosity",
            !ExplainOptions::isV3Verbosity(verbosity));
    const ExplainPolicy explainPolicy = explainPolicyFor(verbosity);
    tassert(11320911,
            fmt::format("The explain verbosity's policy must be 'executionStats' when generating "
                        "execution info, but found verbosity {}",
                        idl::serialize(verbosity)),
            explainPolicy.hasExecStats());

    auto&& explainer = exec->getPlanExplainer();

    if (explainPolicy.hasAllPlansStats() && explainer.areThereRejectedPlansToExplain()) {
        tassert(11320912,
                "winningPlanTrialStats must be present when requesting all execution stats",
                winningPlanTrialStats);
    }
    BSONObjBuilder execBob(out->subobjStart("executionStats"));

    // If there is an execution error while running the query, the error is reported under the
    // "executionStats" section and the explain as a whole succeeds.
    execBob.append("executionSuccess", executePlanStatus.isOK());
    if (!executePlanStatus.isOK()) {
        execBob.append("errorMessage", executePlanStatus.reason());
        execBob.append("errorCode", executePlanStatus.code());
    }

    // Generate exec stats BSON for the winning plan.
    auto opCtx = exec->getOpCtx();
    auto elapsed = CurOp::get(opCtx)->elapsedTimeTotal();
    auto totalTimeMicros = durationCount<Microseconds>(elapsed);
    generateSinglePlanExecutionInfo(explainer.getWinningPlanStats(verbosity),
                                    totalTimeMicros,
                                    &execBob,
                                    /*isTrialPeriodInfo=*/false,
                                    /*includeSpillingTotals=*/true);

    // Also generate exec stats for all plans, if the verbosity level is high enough. These stats
    // reflect what happened during the trial period that ranked the plans.
    if (explainPolicy.hasAllPlansStats()) {
        // If we ranked multiple plans against each other, then add stats collected from the trial
        // period of the winning plan. The "allPlansExecution" section will contain an
        // apples-to-apples comparison of the winning plan's stats against all rejected plans' stats
        // collected during the trial period.
        BSONArrayBuilder allPlansBob(execBob.subarrayStart("allPlansExecution"));

        // If the winning plan was uncontested, leave the `allPlansExecution` array empty.
        if (explainer.areThereRejectedPlansToExplain()) {
            BSONObjBuilder planBob(allPlansBob.subobjStart());
            generateSinglePlanExecutionInfo(
                *winningPlanTrialStats, boost::none, &planBob, /*isTrialPeriodInfo=*/true);
            planBob.doneFast();

            for (auto&& rejected : explainer.getRejectedPlans(verbosity)) {
                BSONObjBuilder planBob(allPlansBob.subobjStart());
                generateSinglePlanExecutionInfo({rejected.planStatsTree, rejected.summary},
                                                boost::none,
                                                &planBob,
                                                /*isTrialPeriodInfo=*/true);
                planBob.doneFast();
            }
        }
        allPlansBob.doneFast();
    }
    execBob.doneFast();
}

/**
 * Executes the given plan executor, discarding the resulting documents, until it reaches EOF. If a
 * runtime error occur or execution is killed, throws a DBException.
 *
 * If 'exec' is configured for yielding, then a call to this helper could result in a yield.
 */
void executePlan(PlanExecutor* exec) {
    // Using 'getNextBatch()' rather than 'getNext()' means we iterate the PlanExecutor in a tighter
    // loop. We are passing a null callback function because explain wishes to simply discard the
    // query result set.
    (void)exec->getNextBatch(std::numeric_limits<int64_t>::max(), nullptr);
}

/**
 * Returns a BSON document in the form of {explainVersion: <version>} with the 'version' parameter
 * serialized into the <version> element.
 */
BSONObj explainVersionToBson(const PlanExplainer::ExplainVersion& version) {
    return BSON("explainVersion" << version);
}

/**
 * Appends the 'rankerChoice' object to 'out', which contains details the ranker that decided the
 * winning plan and the reason for this choice.
 */
void appendPlanRankerChoice(const PlanSelectionStrategy decidingPlanRanker,
                            const boost::optional<PlanRankerReason> reason,
                            const bool isSbeExplainer,
                            BSONObjBuilder& out) {
    BSONObjBuilder planRankerBob(out.subobjStart("rankerChoice"));

    planRankerBob.append("chosenRanker", getPlanSelectionStrategyName(decidingPlanRanker));
    if (decidingPlanRanker == PlanSelectionStrategy::kSinglePlan ||
        decidingPlanRanker == PlanSelectionStrategy::kCachedPlan ||
        decidingPlanRanker == PlanSelectionStrategy::kExpress) {
        // No ranking took place (single candidate solution, count scan, cached plan, express
        // execution). singlePlan is the only valid reason for those strategies, so it is derived
        // here as a constant function of the recorded strategy - collapsing the plumbing for the
        // several no-ranking paths to zero - rather than reconstructed from which statistics
        // happen to be present. The exception is a plan that runs alone because the cost-based
        // ranker could not estimate it while its CBR-only competitors were rejected: the recorded
        // cbrInestimableNode says why there was no ranking decision.
        // TODO SERVER-132012 SERVER-132079: make the caller pass kSinglePlan at the point of
        // decision.
        const auto reported = reason == PlanRankerReason::kCBRInestimableNode
            ? PlanRankerReason::kCBRInestimableNode
            : PlanRankerReason::kSinglePlan;
        planRankerBob.append("reason", getPlanRankerReasonName(reported));
    } else {
        // A strategy decided, so it must have recorded why (it populated the same explain data
        // this value comes from).
        // TODO SERVER-136210 Remove the condition on SBE explainer and the extra bool parameter.
        tassert(13237700,
                "a ranking strategy decided the winning plan but recorded no reason",
                reason.has_value() || isSbeExplainer);
        if (reason.has_value()) {
            planRankerBob.append("reason", getPlanRankerReasonName(reason.value()));
        }
    }

    planRankerBob.doneFast();
}

/**
 * Appends to 'planBob' the plan-level trial subobject 'name' ("multiPlanEstimateStats" or
 * "multiPlanFinalizeStats"): the optional 'score' and 'stopCondition', then the totals of that
 * trial phase. The plan's nReturned and execution time are not emitted here: they equal the
 * candidate root node's values, already shown in that node's "statistics" subobject.
 */
void appendPlanPhaseStats(BSONObjBuilder& planBob,
                          std::string_view name,
                          boost::optional<double> score,
                          boost::optional<MultiPlannerStopCondition> stopCondition,
                          const PlanSummaryStats& totals) {
    BSONObjBuilder bob(planBob.subobjStart(name));
    if (score) {
        bob.appendNumber("score", *score);
    }
    if (stopCondition) {
        bob.append("stopCondition", toStringView(*stopCondition));
    }
    bob.appendNumber("totalKeysExamined", static_cast<long long>(totals.totalKeysExamined));
    bob.appendNumber("totalDocsExamined", static_cast<long long>(totals.totalDocsExamined));
}

/**
 * The V3 analogue of generatePlannerInfo(): produces the version 3 "queryPlanner" section for
 * plannerChoice and the stats-rich V3 verbosities (plannerStats, execStats) - the
 * version-independent general block followed by one uniform "plans" array of per-plan objects
 * (winner first, then the remaining candidates ordered by the deciding ranker's metric), replacing
 * the legacy winningPlan / rejectedPlans split.
 *
 * The shape is uniform across those modes; what varies is which statistics each plan carries, and
 * that is decided by the ExplainPolicy alone. At plannerChoice both ranking-statistics families are
 * off, so plans[] holds structure only: no per-node "statistics" subobject and no plan-level
 * multi-planner group ("multiPlanEstimateStats"/"multiPlanFinalizeStats"). The plans are still
 * *ordered* by the deciding ranker's metric - ordering reads the metric without displaying it, so
 * the ranking that happened stays visible in the sequence.
 *
 * planSummary mode still renders legacy-shaped output under explainVersion "3".
 *   TODO SERVER-133235 (the remaining reduction) closes that window.
 *
 * Both delegations must map the verbosity to legacy first: the legacy generators tassert on a V3
 * verbosity.
 */
void generatePlannerInfoV3(PlanExecutor* exec,
                           ExplainOptions::Verbosity v3Verbosity,
                           const BSONObj& cmd,
                           const Explain::PlannerContext& plannerContext,
                           BSONObj extraInfo,
                           const SerializationContext& serializationContext,
                           BSONObjBuilder* out) {
    if (v3Verbosity == ExplainOptions::Verbosity::kPlanSummary) {
        generatePlannerInfo(exec,
                            mapV3ToLegacyVerbosity(v3Verbosity),
                            cmd,
                            plannerContext,
                            extraInfo,
                            serializationContext,
                            out);
        return;
    }

    const ExplainPolicy policy = explainPolicyFor(v3Verbosity);
    auto&& explainer = exec->getPlanExplainer();
    // The ranker that decided the winning plan; it determines the ordering of plans[] after the
    // winner. Explainers that never ranked a plan report none, which orders as a single plan.
    const PlanSelectionStrategy decidingPlanRanker =
        explainer.getPlanSelectionStrategy().value_or(PlanSelectionStrategy::kSinglePlan);
    auto entries = explainer.getPlanEntries(policy, PlanStatsFormat::kV3, decidingPlanRanker);
    // Zero entries means the explainer does not implement the per-plan enumerator and inherited
    // the default-empty getPlanEntries().
    if (entries.empty()) {
        generatePlannerInfo(exec,
                            mapV3ToLegacyVerbosity(v3Verbosity),
                            cmd,
                            plannerContext,
                            extraInfo,
                            serializationContext,
                            out);
        return;
    }

    BSONObjBuilder plannerBob(out->subobjStart("queryPlanner"));
    appendQueryPlannerCommonInfo(exec, plannerContext, extraInfo, serializationContext, plannerBob);

    // Append the rankerChoice sub-object including details around the chosen ranker and reasoning.
    appendPlanRankerChoice(decidingPlanRanker,
                           explainer.getPlanRankerReason(),
                           explainer.isSbeExplainer(),
                           plannerBob);

    appendParallelPlanner(exec, plannerBob);

    BSONArrayBuilder plansBob(plannerBob.subarrayStart("plans"));
    for (auto&& entry : entries) {
        BSONObjBuilder planBob(plansBob.subobjStart());
        planBob.append("isCached", entry.isCached);
        // TODO SERVER-134561: emit "usedJoinOptimization", which legacy reports whenever the join
        // optimization knob is on.
        if (internalQueryAllowForcedPlanByHash.load() && entry.solutionHash) {
            planBob.append("solutionHashUnstable", static_cast<long long>(*entry.solutionHash));
        }
        if (entry.hasTrialStats && entry.summary) {
            // Plan-level trial totals, one subobject per trial phase the plan did work in,
            // regardless of which ranker decided. 'score' and the plan's final 'stopCondition'
            // are emitted inside the last subobject present.
            const bool finalizeIsLast = entry.finalizeSummary.has_value();
            if (entry.estimateSummary) {
                appendPlanPhaseStats(planBob,
                                     "multiPlanEstimateStats",
                                     finalizeIsLast ? boost::none : entry.summary->score,
                                     entry.estimateStopCondition,
                                     *entry.estimateSummary);
            }
            if (entry.finalizeSummary) {
                appendPlanPhaseStats(planBob,
                                     "multiPlanFinalizeStats",
                                     entry.summary->score,
                                     entry.stopCondition,
                                     *entry.finalizeSummary);
            }
        }
        planBob.append("planStages", entry.planStatsTree);
        // SBE-only, winner-only content: the compiled SBE tree behind this plan, or the warning
        // that it did not fit in what the explain size threshold left for it.
        if (entry.slotBasedPlan) {
            planBob.append("slotBasedPlan", *entry.slotBasedPlan);
        }
        // The tree that ran, present only when it differs from the ranked tree above.
        if (entry.executedPlanStages) {
            planBob.append("executedPlanStages", *entry.executedPlanStages);
        }
        if (entry.warning) {
            planBob.append("warning", *entry.warning);
        }
    }
    plansBob.doneFast();
    plannerBob.doneFast();
}

/**
 * The V3 analogue of generateExecutionInfo(): emits the retained "executionStats" section for the
 * V3 execStats verbosity. By design the section is the legacy kExecStats section unchanged -
 * legacy node shape (fused counters, no per-node statistics grouping) and never an
 * allPlansExecution array (that content lives in queryPlanner.plans[]) - which is why this
 * delegates to the legacy generator at the kExecStats verbosity. Do not fork the section's
 * generation path: V3 execStats' executionStats must stay information-identical to the legacy
 * executionStats verbosity's section.
 */
void generateExecutionInfoV3(PlanExecutor* exec,
                             ExplainOptions::Verbosity v3Verbosity,
                             Status executePlanStatus,
                             boost::optional<PlanExplainer::PlanStatsDetails> winningPlanTrialStats,
                             BSONObjBuilder* out) {
    generateExecutionInfo(
        exec, ExplainOptions::Verbosity::kExecStats, executePlanStatus, winningPlanTrialStats, out);
}

template <typename EntryType>
void appendBasicPlanCacheEntryInfoToBSON(const EntryType& entry, BSONObjBuilder* out) {
    // TODO SERVER-93305: Remove deprecated 'queryHash' usages.
    std::string planCacheShapeHashStr = zeroPaddedHex(entry.planCacheShapeHash);
    out->append("queryHash", planCacheShapeHashStr);
    out->append("planCacheShapeHash", planCacheShapeHashStr);
    out->append("planCacheKey", zeroPaddedHex(entry.planCacheKey));
    out->append("isActive", entry.isActive);
    out->append("works",
                static_cast<long long>(entry.planCacheDecisionMetrics
                                           ? entry.planCacheDecisionMetrics->works.value
                                           : 0));
    out->append("reads",
                static_cast<long long>(entry.planCacheDecisionMetrics
                                           ? entry.planCacheDecisionMetrics->reads.value
                                           : 0));
    out->append("timeOfCreation", entry.timeOfCreation);

    if (entry.securityLevel == PlanSecurityLevel::kSensitive) {
        out->append("securityLevel", entry.securityLevel);
    }
}
}  // namespace

void Explain::explainStages(PlanExecutor* exec,
                            const MultipleCollectionAccessor& collections,
                            ExplainOptions::Verbosity verbosity,
                            Status executePlanStatus,
                            boost::optional<PlanExplainer::PlanStatsDetails> winningPlanTrialStats,
                            BSONObj extraInfo,
                            const SerializationContext& serializationContext,
                            const BSONObj& command,
                            BSONObjBuilder* out) {
    auto collInfo = Explain::makePlannerContext(*exec, collections);
    Explain::explainStages(exec,
                           collInfo,
                           verbosity,
                           executePlanStatus,
                           winningPlanTrialStats,
                           extraInfo,
                           serializationContext,
                           command,
                           out);
}

void Explain::explainStages(PlanExecutor* exec,
                            const Explain::PlannerContext& plannerContext,
                            ExplainOptions::Verbosity verbosity,
                            Status executePlanStatus,
                            boost::optional<PlanExplainer::PlanStatsDetails> winningPlanTrialStats,
                            BSONObj extraInfo,
                            const SerializationContext& serializationContext,
                            const BSONObj& command,
                            BSONObjBuilder* out) {
    //
    // Use the stats trees to produce explain BSON.
    //

    auto&& explainer = exec->getPlanExplainer();
    out->appendElements(explainVersionToBson(explainer.getVersion(verbosity)));

    // Policy-driven dispatch: the V3 verbosities are routed to the V3 section generators, the
    // legacy verbosities to the legacy ones; within each family the policy decides which sections
    // are present. In particular, the V3 planner-side modes (planSummary, plannerChoice,
    // plannerStats) have no execution statistics, so only execStats emits the retained
    // executionStats section.
    const ExplainPolicy explainPolicy = explainPolicyFor(verbosity);
    if (ExplainOptions::isV3Verbosity(verbosity)) {
        generatePlannerInfoV3(
            exec, verbosity, command, plannerContext, extraInfo, serializationContext, out);
        if (explainPolicy.hasExecStats()) {
            generateExecutionInfoV3(exec, verbosity, executePlanStatus, winningPlanTrialStats, out);
        }
    } else {
        if (explainPolicy.hasPlannerInfo()) {
            generatePlannerInfo(
                exec, verbosity, command, plannerContext, extraInfo, serializationContext, out);
        }
        if (explainPolicy.hasExecStats()) {
            generateExecutionInfo(exec, verbosity, executePlanStatus, winningPlanTrialStats, out);
        }
    }

    explain_common::generateQueryShapeHash(exec->getOpCtx(), out);
    // Report peak tracked memory only at executionStats verbosity or higher, matching how execution
    // stats are reported. Memory consumed during planning/optimization is still counted in the
    // operation-wide total, but must not surface in a queryPlanner-verbosity explain (which does no
    // execution).
    if (explainPolicyFor(verbosity).hasExecStats()) {
        explain_common::generatePeakTrackedMemBytes(exec->getOpCtx(), out);
    }
    explain_common::appendIfRoom(command, "command", out);
}

void Explain::explainPipeline(PlanExecutor* exec,
                              bool executePipeline,
                              ExplainOptions::Verbosity verbosity,
                              const BSONObj& command,
                              BSONObjBuilder* out) {
    tassert(11320913, "exec must not be null", exec);
    tassert(11320914, "out must not be null", out);

    auto pipelineExec = dynamic_cast<PlanExecutorPipeline*>(exec);
    tassert(11320915, "expected 'exec' to be a PlanExecutorPipeline", pipelineExec);

    auto&& explainer = pipelineExec->getPlanExplainer();
    out->appendElements(explainVersionToBson(explainer.getVersion(verbosity)));

    // Only execute the pipeline if the verbosity policy requires execution statistics.
    if (explainPolicyFor(verbosity).hasExecStats() && executePipeline) {
        // (TODO SERVER-32732: an execution error should be reported in explain rather than failing
        // the explain itself.)
        executePlan(pipelineExec);
    }
    *out << "stages" << Value(pipelineExec->writeExplainOps(verbosity));

    explain_common::generateQueryShapeHash(exec->getOpCtx(), out);
    // Report peak tracked memory only at executionStats verbosity or higher, matching how execution
    // stats are reported. Memory consumed during planning/optimization is still counted in the
    // operation-wide total, but must not surface in a queryPlanner-verbosity explain (which does no
    // execution).
    if (explainPolicyFor(verbosity).hasExecStats()) {
        explain_common::generatePeakTrackedMemBytes(exec->getOpCtx(), out);

        // The summary stats already include the '$cursor' stage, so don't add its totals again.
        PlanSummaryStats summaryStats;
        explainer.getSummaryStats(&summaryStats);
        explain_common::appendTotalSpillingStats(summaryStats.getTotalSpillingStats(), out);
    }
    explain_common::generateServerInfo(out);

    const auto& expCtx = pipelineExec->getPipeline()->getContext();
    explain_common::generateServerParameters(expCtx, out);
    explain_common::generateQueryKnobs(expCtx, out);
    explain_common::appendIfRoom(command, "command", out);
}

void Explain::explainStages(PlanExecutor* exec,
                            const MultipleCollectionAccessor& collections,
                            ExplainOptions::Verbosity verbosity,
                            BSONObj extraInfo,
                            const SerializationContext& serializationContext,
                            const BSONObj& command,
                            BSONObjBuilder* out) {
    auto&& explainer = exec->getPlanExplainer();
    auto winningPlanTrialStats = explainer.getWinningPlanTrialStats();
    Status executePlanStatus = Status::OK();
    const MultipleCollectionAccessor* collectionsPtr = &collections;

    // Whether the plan must be executed to gather execution statistics: exactly when the
    // verbosity's policy has winner-execution statistics. The planner-side modes - legacy
    // queryPlanner and the V3 planSummary/plannerChoice/plannerStats - do not execute the query;
    // in particular plannerStats reports the multi-planning trial statistics without executing.
    const bool requiresExecution = explainPolicyFor(verbosity).hasExecStats();

    // If we need execution stats, then run the plan in order to gather the stats.
    const MultipleCollectionAccessor emptyCollections;
    if (requiresExecution) {
        try {
            executePlan(exec);
        } catch (const DBException&) {
            executePlanStatus = exceptionToStatus();
        }

        // If executing the query failed, for any number of reasons other than a planning failure,
        // then the collection may no longer be valid. We conservatively set our collection pointer
        // to null in case it is invalid.
        if (!executePlanStatus.isOK() && executePlanStatus != ErrorCodes::NoQueryExecutionPlans) {
            collectionsPtr = &emptyCollections;
        }
    }

    explainStages(exec,
                  *collectionsPtr,
                  verbosity,
                  executePlanStatus,
                  winningPlanTrialStats,
                  extraInfo,
                  serializationContext,
                  command,
                  out);

    explain_common::generateServerInfo(out);
    auto* cq = exec->getCanonicalQuery();
    const auto& expCtx =
        cq ? cq->getExpCtx() : makeBlankExpressionContext(exec->getOpCtx(), exec->nss());
    explain_common::generateServerParameters(expCtx, out);
    explain_common::generateQueryKnobs(expCtx, out);
}

void Explain::explainStages(PlanExecutor* exec,
                            const CollectionAcquisition& collection,
                            ExplainOptions::Verbosity verbosity,
                            BSONObj extraInfo,
                            const SerializationContext& serializationContext,
                            const BSONObj& command,
                            BSONObjBuilder* out) {
    explainStages(exec,
                  MultipleCollectionAccessor(collection),
                  verbosity,
                  extraInfo,
                  serializationContext,
                  command,
                  out);
}

void Explain::planCacheEntryToBSON(const PlanCacheEntry& entry, BSONObjBuilder* out) {
    out->append("version", "1");

    appendBasicPlanCacheEntryInfoToBSON(entry, out);

    if (entry.debugInfo) {
        const auto& debugInfo = *entry.debugInfo;
        tassert(11320916, "decision must not be null", debugInfo.decision);

        // Add the 'createdFromQuery' object.
        {
            const auto& createdFromQuery = entry.debugInfo->createdFromQuery;
            BSONObjBuilder shapeBuilder{};
            shapeBuilder.append("query", createdFromQuery.filter);
            shapeBuilder.append("sort", createdFromQuery.sort);
            shapeBuilder.append("projection", createdFromQuery.projection);
            if (!createdFromQuery.collation.isEmpty()) {
                shapeBuilder.append("collation", createdFromQuery.collation);
            }
            if (!createdFromQuery.distinct.isEmpty()) {
                shapeBuilder.append("distinct", createdFromQuery.distinct);
            }
            explain_common::appendIfRoom(shapeBuilder.obj(), "createdFromQuery", out);
        }

        auto plannerStats = getCachedPlanStats(debugInfo, ExplainOptions::Verbosity::kQueryPlanner);
        auto execStats = getCachedPlanStats(debugInfo, ExplainOptions::Verbosity::kExecStats);

        tassert(11320917, "plannerStats must not be empty", plannerStats.size() > 0);
        explain_common::appendIfRoom(plannerStats[0].first, "cachedPlan", out);

        BSONArrayBuilder creationBuilder{};
        for (auto&& stats : execStats) {
            BSONObjBuilder planBob(creationBuilder.subobjStart());
            generateSinglePlanExecutionInfo(
                stats, boost::none, &planBob, /*isTrialPeriodInfo=*/false);
            planBob.doneFast();
        }
        explain_common::appendIfRoom(creationBuilder.arr(), "creationExecStats", out);

        BSONArrayBuilder scoresBuilder(out->subarrayStart("candidatePlanScores"));
        for (double score : debugInfo.decision->scores) {
            scoresBuilder.append(score);
        }

        std::for_each(debugInfo.decision->failedCandidates.begin(),
                      debugInfo.decision->failedCandidates.end(),
                      [&scoresBuilder](const auto&) { scoresBuilder.append(0.0); });
        scoresBuilder.doneFast();
    }

    out->append("indexFilterSet", entry.cachedPlan->indexFilterApplied);

    out->append("estimatedSizeBytes", static_cast<long long>(entry.estimatedEntrySizeBytes));
    out->append("solutionHash", static_cast<long long>(entry.cachedPlan->solutionHash));
}

void Explain::planCacheEntryToBSON(const sbe::PlanCacheEntry& entry, BSONObjBuilder* out) {
    out->append("version", "2");

    appendBasicPlanCacheEntryInfoToBSON(entry, out);

    sbe::DebugPrintInfo debugPrintInfo{};
    explain_common::appendIfRoom(
        BSON("slots" << entry.cachedPlan->planStageData.debugString() << "stages"
                     << sbe::DebugPrinter().print(*entry.cachedPlan->root, debugPrintInfo)),
        "cachedPlan",
        out);

    out->append("indexFilterSet", entry.cachedPlan->indexFilterApplied);
    out->append("isPinned", entry.isPinned());
    out->append("estimatedSizeBytes", static_cast<long long>(entry.estimatedEntrySizeBytes));
    out->append("solutionHash", static_cast<long long>(entry.cachedPlan->solutionHash));
}

Explain::PlannerContext Explain::makePlannerContext(const PlanExecutor& exec,
                                                    const MultipleCollectionAccessor& collections) {
    const bool mainCollExists = collections.hasMainCollection();

    boost::optional<uint32_t> planCacheKeyHash;
    boost::optional<uint32_t> planCacheShapeHash;

    if (auto* cq = exec.getCanonicalQuery(); mainCollExists && cq) {
        const auto planCacheKeyInfo = plan_cache_key_factory::make<PlanCacheKey>(
            *exec.getCanonicalQuery(), collections.getMainCollectionAcquisition());
        planCacheKeyHash = planCacheKeyInfo.planCacheKeyHash();
        planCacheShapeHash = planCacheKeyInfo.planCacheShapeHash();
    }

    // If there exists a matching index filter, set 'indexFilterSet' to false if query settings
    // set, as they have higher priority.
    bool indexFilterSet = false;
    if (auto query = exec.getCanonicalQuery()) {
        auto& querySettings = query->getExpCtx()->getQuerySettings();
        if (auto querySettingsBSON = querySettings.toBSON(); !querySettingsBSON.isEmpty()) {
            indexFilterSet = false;
        } else {
            indexFilterSet = [&]() {
                if (!mainCollExists) {
                    return false;
                }
                const auto* indexFilters = QuerySettingsDecoration::get(
                    collections.getMainCollection()->getSharedDecorations());
                return indexFilters->getAllowedIndicesFilter(*query).has_value();
            }();
        }
    }
    return {mainCollExists, planCacheShapeHash, planCacheKeyHash, indexFilterSet};
}

}  // namespace mongo
