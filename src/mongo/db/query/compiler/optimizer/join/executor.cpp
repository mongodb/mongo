// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/optimizer/join/executor.h"

#include "mongo/base/status_with.h"
#include "mongo/db/exec/trial_run_tracker.h"
#include "mongo/db/index/wildcard_access_method.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/pipeline/document_source.h"
#include "mongo/db/pipeline/document_source_internal_join_hint.h"
#include "mongo/db/pipeline/document_source_lookup.h"
#include "mongo/db/pipeline/sbe_pushdown.h"
#include "mongo/db/query/canonical_query_encoder.h"
#include "mongo/db/query/compiler/optimizer/join/agg_join_model.h"
#include "mongo/db/query/compiler/optimizer/join/cardinality_estimator.h"
#include "mongo/db/query/compiler/optimizer/join/catalog_stats.h"
#include "mongo/db/query/compiler/optimizer/join/fallback_reason.h"
#include "mongo/db/query/compiler/optimizer/join/hint.h"
#include "mongo/db/query/compiler/optimizer/join/join_cost_estimator_impl.h"
#include "mongo/db/query/compiler/optimizer/join/join_plan_cache_util.h"
#include "mongo/db/query/compiler/optimizer/join/join_reordering_context.h"
#include "mongo/db/query/compiler/optimizer/join/reorder_joins.h"
#include "mongo/db/query/compiler/optimizer/join/server_status_metrics.h"
#include "mongo/db/query/compiler/optimizer/join/single_table_access.h"
#include "mongo/db/query/plan_cache/join_plan_cache.h"
#include "mongo/db/query/plan_cache/join_plan_cache_key.h"
#include "mongo/db/query/plan_executor_factory.h"
#include "mongo/db/query/plan_explainer_sbe.h"
#include "mongo/db/query/plan_ranking/plan_selection_strategy.h"
#include "mongo/db/query/query_execution_knobs_gen.h"
#include "mongo/db/query/query_integration_knobs_gen.h"
#include "mongo/db/query/query_join_optimization_knobs_gen.h"
#include "mongo/db/query/query_planner_params.h"
#include "mongo/db/query/stage_builder/sbe/builder.h"
#include "mongo/db/query/stage_builder/stage_builder_util.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_kv_engine.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_util.h"
#include "mongo/logv2/redaction.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/timer.h"

#include <algorithm>
#include <iterator>
#include <variant>
#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQueryJoin

namespace mongo::join_ordering {

MONGO_FAIL_POINT_DEFINE(sleepWhileJoinOptimizing);
MONGO_FAIL_POINT_DEFINE(hangAfterJoinModelConstruction);

// These sleep for {ms: <millis>} inside the phase they name, so that tests can verify that
// 'sbeLoweringTimeMicros' and 'planEnumerationTimeMicros' measure those phases.
MONGO_FAIL_POINT_DEFINE(sleepWhileLoweringJoinPlanToSbe);
MONGO_FAIL_POINT_DEFINE(sleepWhileEnumeratingJoinPlans);

namespace {
PlanTreeShape getPlanTreeShape(JoinPlanTreeShapeEnum shape) {
    switch (shape) {
        case JoinPlanTreeShapeEnum::kLeftDeep:
            return PlanTreeShape::LEFT_DEEP;
        case JoinPlanTreeShapeEnum::kRightDeep:
            return PlanTreeShape::RIGHT_DEEP;
        case JoinPlanTreeShapeEnum::kZigZag:
            return PlanTreeShape::ZIG_ZAG;
        default:
            MONGO_UNREACHABLE_TASSERT(11336914);
    }
}

EnabledJoinMethods getEnabledJoinMethods(const QueryKnobConfiguration& qkc) {
    EnabledJoinMethods enabledJoinMethods;
    if (!qkc.getEnableHashJoin()) {
        enabledJoinMethods.unset(JoinMethod::HJ);
    }
    if (!qkc.getEnableNestedLoopJoin()) {
        enabledJoinMethods.unset(JoinMethod::NLJ);
    }
    if (!qkc.getEnableIndexedNestedLoopJoin()) {
        enabledJoinMethods.unset(JoinMethod::INLJ);
    }
    return enabledJoinMethods;
}

PerSubsetLevelEnumerationMode getMode(size_t minLevel,
                                      size_t maxLevel,
                                      boost::optional<JoinHint> hint = boost::none) {
    // Only try to update the enumeration mode to ALL if the query knobs are set to sane values.
    if (minLevel < maxLevel && minLevel < kHardMaxNodesInJoin) {
        if (minLevel == 0) {
            return {{{0, PlanEnumerationMode::ALL, hint},
                     {maxLevel, PlanEnumerationMode::CHEAPEST, hint}}};
        }
        return {{{0, PlanEnumerationMode::CHEAPEST, hint},
                 {minLevel, PlanEnumerationMode::ALL, hint},
                 {maxLevel, PlanEnumerationMode::CHEAPEST, hint}}};
    }

    return {{{0, PlanEnumerationMode::CHEAPEST, hint}}};
}

EnumerationStrategy getEnumerationStrategy(const QueryKnobConfiguration& qkc) {
    auto minLevel = qkc.getInternalMinAllPlansEnumerationSubsetLevel();
    auto maxLevel = qkc.getInternalMaxAllPlansEnumerationSubsetLevel();

    return EnumerationStrategy::make(getPlanTreeShape(qkc.getJoinPlanTreeShape()),
                                     getMode(minLevel, maxLevel),
                                     getEnabledJoinMethods(qkc),
                                     qkc.getEnableJoinEnumerationHJOrderPruning());
}

JoinExplainMode getExplainMode(const ExpressionContext& expCtx, const QueryKnobConfiguration& qkc) {
    if (!expCtx.getExplain()) {
        return JoinExplainMode::kNone;
    }
    return qkc.getEnableDetailedJoinExplain() ? JoinExplainMode::kDetailed
                                              : JoinExplainMode::kDefault;
}

/**
 * These return the reason the collection is ineligible for join optimization, or boost::none if it
 * is eligible.
 */
boost::optional<JoinFallbackReason> isCollPtrEligibleForJoinOpt(const CollectionPtr& coll) {
    if (coll->isCapped()) {
        return JoinFallbackReason::kCollectionCapped;
    }
    if (coll->isClustered()) {
        return JoinFallbackReason::kCollectionClustered;
    }
    if (!CollatorInterface::isSimpleCollator(coll->getDefaultCollator())) {
        return JoinFallbackReason::kCollectionCollation;
    }
    return boost::none;
}

boost::optional<JoinFallbackReason> isCollectionEligibleForJoinOpt(
    const CollectionAcquisition& coll) {
    if (!coll.exists()) {
        return JoinFallbackReason::kCollectionMissing;
    }
    if (coll.getShardingDescription().isSharded()) {
        return JoinFallbackReason::kCollectionSharded;
    }
    return isCollPtrEligibleForJoinOpt(coll.getCollectionPtr());
}

boost::optional<JoinFallbackReason> isCollectionOrViewEligibleForJoinOpt(
    const CollectionOrViewAcquisition& coll) {
    // TODO SERVER-112239: permit foreign collection views/ resolve them.
    // Note: timeseries views should automatically be excluded if they are resolved.
    if (!coll.isCollection()) {
        return JoinFallbackReason::kCollectionIsView;
    }
    return isCollectionEligibleForJoinOpt(coll.getCollection());
}

bool isJoinOrderingEnabled(const ExpressionContext& ctx) {
    // The join optimizer unconditionally uses CBR, if the feature flag is disabled
    // this also disables join ordering.
    // TODO: SERVER-129697 Remove this check when the feature flag is removed.
    if (!feature_flags::gFeatureFlagCostBasedRanker.checkEnabled()) {
        return false;
    }

    const auto& queryKnob = ctx.getQueryKnobConfiguration();
    if (!queryKnob.isJoinOrderingEnabled()) {
        return false;
    }
    if (queryKnob.isForceClassicEngineEnabled()) {
        return false;
    }
    return true;
}

bool isAggEligibleForJoinReordering(const MultipleCollectionAccessor& mca,
                                    const Pipeline& pipeline,
                                    const boost::optional<BSONObj>& queryHint) {
    if (!AggJoinModel::pipelineEligibleForJoinReordering(pipeline)) {
        // Return false- don't want to record any kind of metric for this.
        return false;
    }

    if (queryHint.has_value() && !queryHint->isEmpty()) {
        joinOptMetrics.fallbackReasons.increment(JoinFallbackReason::kUserHintPresent);
        return false;
    }

    if (!mca.hasMainCollection()) {
        // We can't determine if the base collection is sharded.
        joinOptMetrics.fallbackReasons.increment(JoinFallbackReason::kNoMainCollection);
        return false;
    }

    // Ensure that the base collection is eligible. If not, this aggregation can't participate in
    // join optimization.
    if (auto reason = isCollectionEligibleForJoinOpt(mca.getMainCollectionAcquisition())) {
        joinOptMetrics.fallbackReasons.increment(*reason);
        return false;
    }

    // Check that all foreign collections are eligible.
    // TODO SERVER-125401: instead of falling back, shorten the prefix.
    for (const auto& [_, collAcq] : mca.getSecondaryCollectionAcquisitions()) {
        if (auto reason = isCollectionOrViewEligibleForJoinOpt(collAcq)) {
            joinOptMetrics.fallbackReasons.increment(*reason);
            return false;
        }
    }

    // Fallback on cross-DB lookups.
    auto& mainDb = mca.getMainCollection()->ns().dbName();
    bool foundCrossDbLookup = false;
    mca.forEach([&mainDb, &foundCrossDbLookup](const CollectionPtr& collPtr) {
        if (collPtr->ns().dbName() != mainDb) {
            foundCrossDbLookup = true;
        }
    });
    if (foundCrossDbLookup) {
        joinOptMetrics.fallbackReasons.increment(JoinFallbackReason::kCrossDbLookup);
        return false;
    }

    // Yay! Eligible.
    return true;
}

bool indexIsValidForINLJ(const std::shared_ptr<const IndexCatalogEntry>& ice) {
    auto desc = ice->descriptor();
    return desc->getIndexType() == IndexType::INDEX_BTREE && !desc->hidden() &&
        !desc->isPartial() && !desc->behavesAsSparse() && desc->collation().isEmpty();
}

/**
 * Restricts 'idxs' to the indexes allowed by 'hintSpecs', the query settings' indexHints. A
 * collection that 'hintSpecs' does not mention is unconstrained and keeps all its indexes. A
 * constrained collection can end up with none, but stays in the result.
 */
AvailableIndexes filterIndexesByQuerySettings(const AvailableIndexes& idxs,
                                              const MultipleCollectionAccessor& mca,
                                              const query_settings::IndexHintSpecs& hintSpecs) {
    AvailableIndexes filtered;
    for (const auto& [ns, entries] : idxs) {
        const auto allowedIndexes = getAllowedIndexesForCollection(
            ns, hintSpecs, mca.lookupCollection(ns)->getTimeseriesOptions());

        if (!allowedIndexes) {
            // No hints restrict the collection's indexes.
            filtered.emplace(ns, entries);
            continue;
        }

        auto& kept = filtered[ns];
        for (const auto& ice : entries) {
            if (indexAllowedByQuerySettings(*allowedIndexes,
                                            ice->descriptor()->keyPattern(),
                                            ice->descriptor()->indexName())) {
                kept.push_back(ice);
            }
        }
    }
    return filtered;
}

/**
 * Returns the ready, non-hidden indexes of every collection referenced by 'graph'.
 */
AvailableIndexes extractCandidateIndexes(const JoinGraph& graph,
                                         const MultipleCollectionAccessor& mca) {
    AvailableIndexes perCollIdxs;
    for (size_t n = 0; n < graph.numNodes(); ++n) {
        const NamespaceString& ns = graph.getNode(n).collectionName;
        if (perCollIdxs.contains(ns)) {
            continue;
        }
        const auto& indexCatalog = *mca.lookupCollection(ns)->getIndexCatalog();
        std::vector<std::shared_ptr<const IndexCatalogEntry>> entries;
        for (auto&& ice : indexCatalog.getEntriesShared(IndexCatalog::InclusionPolicy::kReady)) {
            // Hidden indexes are invisible to the query planner.
            if (!ice->descriptor()->hidden()) {
                entries.emplace_back(std::move(ice));
            }
        }
        perCollIdxs.emplace(ns, std::move(entries));
    }
    return perCollIdxs;
}

/**
 * Returns the subset of 'candidateIdxs' that INLJ can probe.
 */
AvailableIndexes filterINLJEligibleIndexes(const AvailableIndexes& candidateIdxs) {
    AvailableIndexes perCollIdxs;
    for (const auto& [ns, indexes] : candidateIdxs) {
        std::vector<std::shared_ptr<const IndexCatalogEntry>> entries;
        std::ranges::copy_if(indexes, std::back_inserter(entries), indexIsValidForINLJ);
        perCollIdxs.emplace(ns, std::move(entries));
    }
    return perCollIdxs;
}

CatalogStats createCatalogStats(OperationContext* opCtx, const MultipleCollectionAccessor& mca) {
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx);
    stdx::unordered_map<NamespaceString, CollectionStats> collStats;
    mca.forEach([&collStats, &ru](const CollectionPtr& coll) {
        auto* recordStore = coll->getRecordStore();
        const boost::optional<double> approxNumLeafPages{recordStore->approxNumLeafPages(ru)};
        // TODO SERVER-117620: set .pageSizeBytes.
        collStats.emplace(coll->ns(),
                          CollectionStats{static_cast<double>(recordStore->approximateDataSize()),
                                          static_cast<double>(recordStore->storageSize(ru) -
                                                              recordStore->freeStorageSize(ru)),
                                          kDefaultPageSizeBytes,
                                          approxNumLeafPages});
    });
    auto engine = opCtx->getServiceContext()->getStorageEngine();
    double cacheSizeBytes = engine->getCacheSizeMB() * 1024 * 1024;
    return {
        .collStats = std::move(collStats),
        .bytesInStorageEngineCache = cacheSizeBytes,
    };
}

// Initialize unique field information for all namespaces in the join graph.
PerCollUniqueFieldInfo buildUniqueFieldInfo(const AvailableIndexes& perCollIdxs) {
    PerCollUniqueFieldInfo uniqueFieldInfoMap;
    for (const auto& nssAndIndexes : perCollIdxs) {
        const auto& nss = nssAndIndexes.first;

        // Build the per-collection unique field information iteratively, tracking the unique,
        // indexed fields seen so far ('ftb') and the field combinations known to be unique ('ufs').
        FieldToBit ftb;
        UniqueFieldSets ufs;
        for (const auto& index : nssAndIndexes.second) {
            if (!index->descriptor()->unique()) {
                continue;
            }

            if (auto indexFields =
                    buildUniqueFieldSetForIndex(index->descriptor()->keyPattern(), ftb)) {
                ufs.insert(*indexFields);
            }
        }
        uniqueFieldInfoMap.emplace(
            nss,
            UniqueFieldInformation{.fieldToBit = std::move(ftb), .uniqueFieldSet = std::move(ufs)});
    }
    return uniqueFieldInfoMap;
}

std::pair<std::pair<std::unique_ptr<sbe::PlanStage>, stage_builder::PlanStageData>,
          std::unique_ptr<PlanYieldPolicySBE>>
lowerToSbePlanStageTree(OperationContext* opCtx,
                        const JoinGraph& graph,
                        PlanYieldPolicy::YieldPolicy yieldPolicy,
                        const MultipleCollectionAccessor& mca,
                        NodeId baseNode,
                        const QuerySolution& soln,
                        const cost_based_ranker::EstimateMap* estimates,
                        bool prepare,
                        OpDebug::JoinOptimizationMetrics& metrics) {
    Timer sbeLoweringTimer;
    ON_BLOCK_EXIT([&]() { metrics.sbeLoweringTimeMicros = sbeLoweringTimer.micros(); });
    sleepWhileLoweringJoinPlanToSbe.execute(
        [](const BSONObj& data) { sleepmillis(data["ms"].numberInt()); });

    auto& baseCQ = *graph.accessPathAt(baseNode);
    auto baseNss = baseCQ.nss();
    auto sbeYieldPolicy = PlanYieldPolicySBE::make(opCtx, yieldPolicy, mca, baseNss);
    auto planStagesAndData = stage_builder::buildSlotBasedExecutableTree(
        opCtx, mca, baseCQ, soln, sbeYieldPolicy.get(), estimates);
    // Skipped for explain's rejected plans and for plans that runJoinTrial() prepares instead.
    if (prepare) {
        stage_builder::prepareSlotBasedExecutableTree(opCtx,
                                                      planStagesAndData.first.get(),
                                                      &planStagesAndData.second,
                                                      baseCQ,
                                                      mca,
                                                      sbeYieldPolicy.get(),
                                                      /*preparingFromSbeCache=*/false,
                                                      /*remoteCursors=*/nullptr);
    }
    return std::make_pair(std::move(planStagesAndData), std::move(sbeYieldPolicy));
}

/**
 * Records how much of the non-join-reorderable pipeline suffix was lowered into SBE versus how much
 * remains to be executed as DocumentSources.
 */
void recordSuffixLoweringMetrics(const Pipeline* suffix,
                                 size_t numPushedToSbe,
                                 OpDebug::JoinOptimizationMetrics& metrics) {
    metrics.numSuffixSourcesPushedToSbe = numPushedToSbe;
    metrics.numResidualClassicSources = suffix ? suffix->getSources().size() : 0;
}

/**
 * Identifies the portion of the pipeline not pushed down into the join optimizer, but eligible to
 * pushdown into SBE, and pushes that portion into SBE. Returns the number of stages pushed.
 *
 * The pushed stages stay in the suffix until finalizeSuffixPushdown() removes them. A cache hit
 * whose trial breaches its budget abandons 'soln' and replans from the full suffix, so its
 * undoSuffixPushdown() only has to clear the base node's 'cqPipeline'.
 *
 * Shared by the join plan cache hit path and the full optimization path so that recovering a plan
 * from the cache produces the same executor as the query that populated the cache.
 */
size_t attachSbeEligibleSuffix(OperationContext* opCtx,
                               const MultipleCollectionAccessor& mca,
                               const AggJoinModel& model,
                               NodeId baseNode,
                               std::unique_ptr<QuerySolution>& soln) {
    auto* suffix = model.getSuffix();
    if (!suffix || !suffix->peekFront()) {
        return 0;
    }
    auto& prefix = *model.getGraph().getNode(baseNode).accessPath;
    // This helper identifies the stages in the 'suffix' pipeline that are eligible for running
    // in SBE and prepend them to prefix.cqPipeline.

    // When we call extendWithAggPipeline() below, it will mutate the existing join reordered
    // query solution such that the stages in prefix.cqPipeline are placed above the join
    // optimized stages. Any stages not eligible for join reordering or SBE pushdown remain
    // in the `suffix` pipeline.
    attachPipelineStages(
        mca,
        suffix,
        /*needsMerge=*/false,
        &prefix,
        std::make_unique<QueryPlannerParams>(QueryPlannerParams::ArgsForPushDownStagesDecision{
            .opCtx = opCtx,
            .canonicalQuery = prefix,
            .collections = mca,
            .plannerOptions = QueryPlannerParams::DEFAULT,
        }));

    // 'attachPipelineStages()' prepends the SBE-eligible suffix stages onto
    // 'prefix.cqPipeline()', so its size is exactly the number of stages we lowered.
    const size_t numPushedToSbe = prefix.cqPipeline().size();

    if (!prefix.cqPipeline().empty()) {
        QueryPlannerParams plannerParams(QueryPlannerParams::ArgsForSingleCollectionQuery{
            .opCtx = opCtx,
            .canonicalQuery = prefix,
            .collections = mca,
            .plannerOptions = QueryPlannerParams::DEFAULT,
        });

        plannerParams.fillOutSecondaryCollectionsPlannerParams(opCtx, prefix, mca);
        plannerParams.setTargetSbeStageBuilder(prefix, mca);
        // Create the query solution
        soln = QueryPlanner::extendWithAggPipeline(prefix,
                                                   std::move(soln),
                                                   plannerParams.secondaryCollectionsInfo,
                                                   /*skipProjectGroupOptimization=*/false);
    }
    return numPushedToSbe;
}

/** Removes the stages attachSbeEligibleSuffix() pushed from the suffix, and records metrics. */
void finalizeSuffixPushdown(const AggJoinModel& model,
                            NodeId baseNode,
                            size_t numPushedToSbe,
                            OpDebug::JoinOptimizationMetrics& metrics) {
    // Remove any of the stages pushed down via attachPipelineStages, from the pipeline 'suffix'
    // so they are not executed twice (once in SBE and again in classic). Only the remaining
    // stages in suffix will be executed in classic.
    auto* suffix = model.getSuffix();
    finalizePipelineStages(suffix, model.getGraph().getNode(baseNode).accessPath.get());
    recordSuffixLoweringMetrics(suffix, numPushedToSbe, metrics);
}

/** Undoes attachSbeEligibleSuffix() so that the query can be replanned from the full suffix. */
void undoSuffixPushdown(const AggJoinModel& model, NodeId baseNode) {
    auto& prefix = *model.getGraph().getNode(baseNode).accessPath;
    const auto* suffix = model.getSuffix();
    const size_t numPushedToSbe = prefix.cqPipeline().size();
    // attachPipelineStages() copies the pushed stages, so the suffix must still hold all of them.
    tassert(13673801,
            "Join plan cache replanning requires the suffix to still hold its pushed-down stages",
            numPushedToSbe == 0 ||
                (suffix && suffix->getSources().size() >= numPushedToSbe &&
                 std::all_of(suffix->getSources().begin(),
                             std::next(suffix->getSources().begin(),
                                       static_cast<std::ptrdiff_t>(numPushedToSbe)),
                             [](const auto& stage) { return stage != nullptr; })));
    prefix.clearCqPipeline();
}

/**
 * Builds an accessor with only the collections the join graph references. The full 'mca' also
 * carries suffix $lookup namespaces, which are not in the join graph; excluding them keeps an
 * entry's collection tags aligned with its join tree.
 */
MultipleCollectionAccessor makeGraphOnlyCollectionAccessor(const MultipleCollectionAccessor& mca,
                                                           const JoinGraph& graph) {
    auto mainAcq =
        CollectionOrViewAcquisition(CollectionAcquisition(mca.getMainCollectionAcquisition()));
    CollectionOrViewAcquisitionMap secondaries;
    for (size_t i = 0; i < graph.numNodes(); ++i) {
        const auto nss = graph.getNode(static_cast<NodeId>(i)).collectionName;
        if (nss == mca.getMainCollection()->ns()) {
            continue;
        }
        if (auto it = mca.getSecondaryCollectionAcquisitions().find(nss);
            it != mca.getSecondaryCollectionAcquisitions().end()) {
            secondaries.emplace(nss, it->second);
        }
    }
    return MultipleCollectionAccessor(std::move(mainAcq), std::move(secondaries), false);
}

/**
 * If there is a pipeline suffix, then that suffix will execute inside a PlanExecutorPipeline,
 * which expects to received owned BSON objects from the inner PlanExecutor.
 */
size_t plannerOptionsForSuffix(const AggJoinModel& model) {
    size_t plannerOptions = QueryPlannerParams::DEFAULT;
    if (model.getSuffix() && model.getSuffix()->peekFront()) {
        plannerOptions |= QueryPlannerParams::RETURN_OWNED_DATA;
    }
    return plannerOptions;
}

/**
 * Lowers a winning join plan rooted at 'baseNode' to SBE, shared by the cache hit and miss paths.
 */
std::pair<std::pair<std::unique_ptr<sbe::PlanStage>, stage_builder::PlanStageData>,
          std::unique_ptr<PlanYieldPolicySBE>>
lowerWinningJoinPlan(OperationContext* opCtx,
                     const AggJoinModel& model,
                     const MultipleCollectionAccessor& mca,
                     PlanYieldPolicy::YieldPolicy yieldPolicy,
                     NodeId baseNode,
                     const QuerySolution& soln,
                     const cost_based_ranker::EstimateMap* estimates,
                     bool prepare,
                     OpDebug::JoinOptimizationMetrics& metrics) {
    // Merge join-field non-array path learnings into the chosen base node's expCtx so the
    // PathArraynessChecker monitors them during execution yields.
    auto* baseExpCtx = model.getGraph().accessPathAt(baseNode)->getExpCtx().get();
    baseExpCtx->mergeNonArrayPathsForNss(model.getJoinExpCtx()->getNonArrayPathsForNss());
    baseExpCtx->mergeSchemaTypeInfoUsageFrom(*model.getJoinExpCtx());

    return lowerToSbePlanStageTree(
        opCtx, model.getGraph(), yieldPolicy, mca, baseNode, soln, estimates, prepare, metrics);
}

/**
 * Builds an executor for a validated cache hit after its trial. Returns nullptr if the trial
 * breached its budget, in which case the entry has been evicted and the query must be replanned.
 */
std::unique_ptr<PlanExecutor, PlanExecutor::Deleter> buildExecutorFromCachedPlan(
    OperationContext* opCtx,
    const JoinPlanCacheHit& hit,
    const MultipleCollectionAccessor& mca,
    const MultipleCollectionAccessor& graphOnlyMca,
    const AggJoinModel& model,
    const AvailableIndexes& perCollIdxs,
    PlanYieldPolicy::YieldPolicy yieldPolicy,
    OpDebug::JoinOptimizationMetrics& metrics) {
    const auto& entry = *hit.entry;
    LOGV2_DEBUG(11083906, 5, "Join plan cache hit, skipping join optimization");
    auto qsn =
        fromCachedJoinPlan(opCtx, model.getGraph(), graphOnlyMca, perCollIdxs, *entry.joinTree);
    auto winnerSoln = std::make_unique<QuerySolution>();
    winnerSoln->setRoot(std::move(qsn));

    // Use 'mca' instead of 'graphOnlyMca' for SBE lowering because non-join eligible stages may
    // reference other collections. The suffix keeps the pushed stages until the trial passes.
    const size_t numPushedToSbe =
        attachSbeEligibleSuffix(opCtx, mca, model, entry.baseNode, winnerSoln);

    // A cache hit always runs a trial, which prepares the plan.
    auto [planStagesAndData, sbeYieldPolicy] = lowerWinningJoinPlan(opCtx,
                                                                    model,
                                                                    mca,
                                                                    yieldPolicy,
                                                                    entry.baseNode,
                                                                    *winnerSoln,
                                                                    /*estimates=*/nullptr,
                                                                    /*prepare=*/false,
                                                                    metrics);

    // Unlike after finalizing, the suffix here still holds the pushed stages, so look past them.
    const auto* suffix = model.getSuffix();
    const bool hasDocumentSourceSuffix = suffix && suffix->getSources().size() > numPushedToSbe;

    // Replan if the cached plan does substantially more work than it did when it was cached.
    auto trial = runReplanningTrial(opCtx,
                                    mca,
                                    *model.getGraph().accessPathAt(entry.baseNode),
                                    sbeYieldPolicy.get(),
                                    std::move(winnerSoln),
                                    std::move(planStagesAndData),
                                    entry,
                                    model.getJoinExpCtx()->getQueryKnobConfiguration(),
                                    hasDocumentSourceSuffix);
    auto& candidate = trial.candidate;
    if (trial.breachedBudget) {
        undoSuffixPushdown(model, entry.baseNode);
        evictForReplanning(opCtx, hit, *candidate.data.tracker);
        return nullptr;
    }
    finalizeSuffixPushdown(model, entry.baseNode, numPushedToSbe, metrics);

    // The executor serves the results buffered during the trial before pulling more from the plan.
    candidate.fromPlanCache = true;
    return plan_executor_factory::make(opCtx,
                                       /*cq=*/nullptr,
                                       std::move(candidate),
                                       mca,
                                       plannerOptionsForSuffix(model),
                                       mca.getMainCollection()->ns(),
                                       std::move(sbeYieldPolicy),
                                       /*remoteCursors=*/nullptr,
                                       /*remoteExplains=*/nullptr,
                                       /*cachedPlanHash=*/boost::none,
                                       PlanSelectionStrategy::kJoinCachedPlan);
}

/**
 * One planning attempt: single-table access planning and join enumeration. 'ctx' is reused between
 * retries, and each attempt overwrites 'ctx.singleTableAccess' and 'ctx.perCollIdxs' (via
 * 'enumerationIdxs'). If 'ignoreQuerySettings' is set, the attempt ignores index hints, the join
 * hint, and the join method knobs, and enumerates with the default strategy.
 * 'numCollectionsWithoutPageCount' is recorded as a metric once single-table access succeeds. On
 * failure, records a fallback reason and returns the error status.
 */
StatusWith<ReorderedJoinSolution> planJoin(
    OperationContext* opCtx,
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    const MultipleCollectionAccessor& graphOnlyMca,
    JoinReorderingContext& ctx,
    AvailableIndexes& enumerationIdxs,
    const AvailableIndexes& eligibleIdxs,
    const boost::optional<EnumerationStrategy>& originalHintedStrat,
    const boost::optional<JoinPlanCacheMiss>& cacheMiss,
    OpDebug::JoinOptimizationMetrics& metrics,
    size_t numCollectionsWithoutPageCount,
    bool ignoreQuerySettings) {
    const auto& qkc = expCtx->getQueryKnobConfiguration();
    auto& peMetrics = *metrics.planEnumerationMetrics;

    const size_t baseOptions = ignoreQuerySettings ? QueryPlannerParams::IGNORE_QUERY_SETTINGS
                                                   : QueryPlannerParams::DEFAULT;

    auto swAccessPlans = singleTableAccessPlans(
        opCtx, graphOnlyMca, ctx.joinGraph, *ctx.samplingEstimators, peMetrics, baseOptions);

    if (!swAccessPlans.isOK()) {
        metrics.fallbackReason = JoinFallbackReason::kFailedToGetSingleTableAccessViaCBR;
        return swAccessPlans.getStatus();
    }

    ctx.singleTableAccess = std::move(swAccessPlans.getValue());

    peMetrics.numApproxLeafPagesUnavailable = static_cast<int>(numCollectionsWithoutPageCount);

    const bool cacheWinningPlan = cacheMiss && canCacheAccessPlans(ctx.singleTableAccess);

    const auto indexHints =
        ignoreQuerySettings ? boost::none : expCtx->getQuerySettings().getIndexHints();
    const auto hintedStrat = ignoreQuerySettings ? boost::none : originalHintedStrat;
    const auto strat = ignoreQuerySettings ? EnumerationStrategy{} : getEnumerationStrategy(qkc);

    // Restrict enumeration to the hinted indexes, if any. This updates 'ctx.perCollIdxs'.
    enumerationIdxs = indexHints
        ? filterIndexesByQuerySettings(eligibleIdxs, graphOnlyMca, *indexHints)
        : eligibleIdxs;

    JoinCardinalityEstimator cardEstimator(
        JoinCardinalityEstimator::make(ctx, *ctx.samplingEstimators, peMetrics));
    JoinCostEstimatorImpl costEstimator(ctx, cardEstimator);

    StatusWith<ReorderedJoinSolution> swReordered = [&]() {
        // Time required to generate a QSN by any method, even if we fail to generate a QSN.
        Timer planEnumerationTimer;
        ON_BLOCK_EXIT([&] {
            peMetrics.planEnumerationTimeMicros += planEnumerationTimer.micros();
            peMetrics.ceTimeMicros += cardEstimator.getEstimationTimeMicros();
        });
        sleepWhileEnumeratingJoinPlans.execute(
            [](const BSONObj& data) { sleepmillis(data["ms"].numberInt()); });

        if (hintedStrat || qkc.getJoinReorderMode() == JoinReorderModeEnum::kBottomUp) {
            uassert(12016318,
                    "Cannot have hinted & random mode",
                    !hintedStrat || qkc.getJoinReorderMode() != JoinReorderModeEnum::kRandom);
            // Optimize join order using bottom-up Sellinger-style algorithm.
            // Note: a hint will avoid invoking random reordering.
            return constructSolutionBottomUp(ctx,
                                             cardEstimator,
                                             costEstimator,
                                             hintedStrat ? *hintedStrat : strat,
                                             /*populateCachedPlan=*/cacheWinningPlan,
                                             peMetrics);
        }

        tassert(12016315,
                "Expected random mode",
                qkc.getJoinReorderMode() == JoinReorderModeEnum::kRandom);
        // Randomly reorder joins (while still passing through bottom-up enumerator).
        return constructSolutionWithRandomOrder(
            ctx,
            &cardEstimator,
            &costEstimator,
            EnumerationStrategy::make(strat.planShape,
                                      strat.mode,
                                      strat.joinMethods,
                                      /*enableHJOrderPruning=*/false),
            qkc.getRandomJoinOrderSeed(),
            /*maxRandomHintRetries=*/3,
            peMetrics);
    }();

    if (!swReordered.isOK()) {
        metrics.fallbackReason = JoinFallbackReason::kFailedToEnumerateJoinPlans;
        return swReordered.getStatus();
    }

    return swReordered;
}

/**
 * Returns true if the error 'code' from a planning attempt that honored query settings could have
 * been caused by them. A failed single-table plan needs index hints to be a candidate for a retry.
 * A failed enumeration needs index hints, a join hint, or a restriction on the join methods, set
 * globally or in the query settings.
 */
bool shouldRetryWithoutSettings(const ErrorCodes::Error code,
                                const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                const boost::optional<EnumerationStrategy>& hintedStrat) {
    if (code != ErrorCodes::NoQueryExecutionPlans && code != ErrorCodes::QueryRejectedBySettings) {
        return false;
    }

    const bool hasIndexHints = expCtx->getQuerySettings().getIndexHints().has_value();
    if (code == ErrorCodes::NoQueryExecutionPlans) {
        return hasIndexHints;
    }

    const bool hasJoinMethodRestrictions = hintedStrat.has_value() ||
        !getEnabledJoinMethods(expCtx->getQueryKnobConfiguration()).all();
    return hasIndexHints || hasJoinMethodRestrictions;
}

/**
 * Plans the join. If the failure could have been caused by the query settings, retries once with
 * the settings ignored.
 */
StatusWith<ReorderedJoinSolution> planJoinWithRetry(
    OperationContext* opCtx,
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    const MultipleCollectionAccessor& graphOnlyMca,
    JoinReorderingContext& ctx,
    AvailableIndexes& enumerationIdxs,
    const AvailableIndexes& eligibleIdxs,
    const boost::optional<EnumerationStrategy>& hintedStrat,
    const boost::optional<JoinPlanCacheMiss>& cacheMiss,
    OpDebug::JoinOptimizationMetrics& metrics,
    size_t numCollectionsWithoutPageCount) {
    // Save so a successful retry doesn't store a stale fallback from before the retry; see below.
    const auto priorFallbackReason = metrics.fallbackReason;

    auto swReordered = planJoin(opCtx,
                                expCtx,
                                graphOnlyMca,
                                ctx,
                                enumerationIdxs,
                                eligibleIdxs,
                                hintedStrat,
                                cacheMiss,
                                metrics,
                                numCollectionsWithoutPageCount,
                                /*ignoreQuerySettings=*/false);

    if (shouldRetryWithoutSettings(swReordered.getStatus().code(), expCtx, hintedStrat)) {
        LOGV2_DEBUG(13967800,
                    2,
                    "Encountered planning error while running join optimization with query "
                    "settings. Retrying without query settings.",
                    "querySettings"_attr = expCtx->getQuerySettings(),
                    "error"_attr = swReordered.getStatus());
        CurOp::get(opCtx)->debug().failedPlanningWithQuerySettings = true;
        metrics.joinOptRetried = true;

        // The failed first attempt records a fallback reason, but if the retry succeeds, that
        // reason would be stale. Restore the value from before the first attempt, which may be a
        // reason the model builder recorded (e.g. 'kUnsupportedStage'), instead of clearing it.
        metrics.fallbackReason = priorFallbackReason;

        swReordered = planJoin(opCtx,
                               expCtx,
                               graphOnlyMca,
                               ctx,
                               enumerationIdxs,
                               eligibleIdxs,
                               hintedStrat,
                               cacheMiss,
                               metrics,
                               numCollectionsWithoutPageCount,
                               /*ignoreQuerySettings=*/true);
    }

    return swReordered;
}

}  // namespace

/**
 * Attempts to apply join optimization to the given aggregation, but if it fails to extract a join
 * model, falls back to preparing executors for the pipeline in the normal way.
 */
StatusWith<JoinReorderedExecutorResult> getJoinReorderedExecutor(
    const MultipleCollectionAccessor& mca,
    const Pipeline& pipeline,
    const boost::optional<BSONObj>& queryHint,
    OperationContext* opCtx,
    const boost::intrusive_ptr<ExpressionContext> expCtx) {
    // Don't proceed if join optimization is not enabled.
    if (!isJoinOrderingEnabled(*expCtx)) {
        return Status(ErrorCodes::QueryFeatureNotAllowed,
                      "Pipeline or collection ineligible for join-reordering");
    }

    // Quick eligibility check.
    if (!isAggEligibleForJoinReordering(mca, pipeline, queryHint)) {
        return Status(ErrorCodes::QueryFeatureNotAllowed,
                      "Pipeline or collection ineligible for join-reordering");
    }

    // Initialize metrics after we determine that the query shape vaguely looks join-optimizable, as
    // otherwise we would have these metrics for every aggregation. Note that on retry, these
    // metrics will be (intentionally!) reset.
    auto& od = CurOp::get(opCtx)->debug();
    od.joinOptimizationMetrics.emplace();
    auto& metrics = *od.joinOptimizationMetrics;

    // The sampling estimators are created only after a join plan cache miss further down; the
    // recording guard needs them in scope to tally the persisted NDV statistics they served.
    SamplingEstimatorMap samplingEstimators;

    ON_BLOCK_EXIT([&] {
        // Record serverStatus metrics on every exit path, including the ones that throw.
        if (auto& pe = metrics.planEnumerationMetrics) {
            for (const auto& [nss, samplingEstimator] : samplingEstimators) {
                pe->numPersistentNDVStatsUsed +=
                    static_cast<int>(samplingEstimator->getNumPersistedNDVStatsUsed());
            }
        }
        recordJoinOptimizationMetrics(metrics);
    });

    // Try to build JoinGraph.
    const auto& config = pipeline.getContext()->getQueryKnobConfiguration();
    AggModelBuildParams buildParams{
        .joinGraphBuildParams =
            JoinGraphBuildParams(config.getMaxNodesInJoinGraph(), config.getMaxEdgesInJoinGraph()),
        .maxNumberNodesConsideredForImplicitEdges =
            static_cast<size_t>(config.getMaxNumberNodesConsideredForImplicitEdges())};
    auto swModel = AggJoinModel::constructJoinModel(pipeline, buildParams, metrics);
    if (!swModel.isOK()) {
        // We failed to apply join-reordering, so we take the regular path.
        const auto status = swModel.getStatus();
        LOGV2_DEBUG(11083903, 5, "Unable to construct join model", "status"_attr = status);
        return status;
    }

    // Validate we have all the collection acquisitions we need here.
    bool missingAcquisitions = std::any_of(swModel.getValue().getPrefix()->getSources().begin(),
                                           swModel.getValue().getPrefix()->getSources().end(),
                                           [&](const auto& stage) {
                                               auto* lookup =
                                                   dynamic_cast<DocumentSourceLookUp*>(stage.get());
                                               if (!lookup) {
                                                   return false;
                                               }
                                               return !mca.knowsNamespace(lookup->getFromNs());
                                           });
    if (missingAcquisitions) {
        metrics.fallbackReason = JoinFallbackReason::kMissingForeignAcquisition;
        return Status(
            ErrorCodes::QueryFeatureNotAllowed,
            "Pipeline ineligible for join-reordering due to missing foreign namespace acquisition");
    }

    LOGV2_DEBUG(11083902,
                5,
                "Join model was successfully constructed, reordering joins",
                "graph"_attr = swModel.getValue().toBSON());
    auto model = std::move(swModel.getValue());

    // Snapshot only the join-graph collections so the entry's tags match its join tree, and the
    // cache invalidates only on DDL affecting the join graph.
    const auto graphOnlyMca = makeGraphOnlyCollectionAccessor(mca, model.getGraph());

    auto yieldPolicy = PlanYieldPolicy::YieldPolicy::YIELD_AUTO;

    // Retrieve a copy of the hint if present. Note: this overrides anything specified in
    // querySettings.
    boost::optional<EnumerationStrategy> hintedStrat;
    if (auto hintStage =
            dynamic_cast<DocumentSourceInternalJoinHint*>(model.getPrefix()->peekFront());
        hintStage) {
        hintedStrat.emplace(hintStage->getStrategy());
    }

    const auto qkc = expCtx->getQueryKnobConfiguration();
    const auto& querySettings = expCtx->getQuerySettings();

    // The plan cache sees every candidate index; INLJ enumeration only the INLJ-eligible subset.
    const auto candidateIdxs = extractCandidateIndexes(model.getGraph(), graphOnlyMca);

    // Consult the join plan cache before running single-table access planning. Set iff the cache
    // is in use and the lookup missed.
    boost::optional<JoinPlanCacheMiss> cacheMiss;
    // Set iff explain finds an entry that the same query would use when run without explain.
    boost::optional<size_t> cachedPlanHash;
    if (canUseJoinPlanCache(qkc, hintedStrat.has_value())) {
        if (expCtx->getExplain()) {
            // Explain bypasses the cache and only peeks at it.
            cachedPlanHash = peekJoinPlanCacheSolutionHash(
                opCtx, graphOnlyMca, model, candidateIdxs, querySettings);
        } else {
            auto lookup =
                lookupInJoinPlanCache(opCtx, graphOnlyMca, model, candidateIdxs, querySettings);
            if (auto* hit = std::get_if<JoinPlanCacheHit>(&lookup)) {
                if (auto exec = buildExecutorFromCachedPlan(opCtx,
                                                            *hit,
                                                            mca,
                                                            graphOnlyMca,
                                                            model,
                                                            candidateIdxs,
                                                            yieldPolicy,
                                                            metrics)) {
                    recordJoinPlanCacheHit();
                    return JoinReorderedExecutorResult{.executor = std::move(exec),
                                                       .model = std::move(model)};
                }
                // Replan from the hit's pre-trial tags: the trial may have yielded past index DDL.
                cacheMiss = JoinPlanCacheMiss{.key = std::move(hit->key),
                                              .collectionTags = std::move(hit->collectionTags)};
            } else {
                cacheMiss = std::get<JoinPlanCacheMiss>(std::move(lookup));
            }
            recordJoinPlanCacheMiss();
        }
    }

    const auto inljEligibleIdxs = filterINLJEligibleIndexes(candidateIdxs);

    // Initialize enumeration metrics if we're here- we don't want to do this on cache hits/
    // whenever we don't plan.
    metrics.planEnumerationMetrics.emplace();
    auto& peMetrics = *metrics.planEnumerationMetrics;

    // Acquire the samples that CE (both here and in CBR below) will consult.
    samplingEstimators = makeSamplingEstimators(
        graphOnlyMca, model.getGraph(), yieldPolicy, model.getJoinExpCtx(), peMetrics);

    PerCollUniqueFieldInfo uniqueFieldInfo;
    if (qkc.getEnableJoinOptimizationUseIndexUniqueness()) {
        uniqueFieldInfo = buildUniqueFieldInfo(inljEligibleIdxs);
    }

    // The indexes 'ctx.perCollIdxs' refers to, set during each planning attempt.
    AvailableIndexes enumerationIdxs;

    // Planning inputs reused by a retry. 'singleTableAccess' and 'perCollIdxs' (via
    // 'enumerationIdxs') are overwritten during each planning attempt.
    JoinReorderingContext ctx{.joinGraph = model.getGraph(),
                              .resolvedPaths = model.getResolvedPaths(),
                              .singleTableAccess = {},
                              .perCollIdxs = enumerationIdxs,
                              .catStats = createCatalogStats(opCtx, graphOnlyMca),
                              .uniqueFieldInfo = std::move(uniqueFieldInfo),
                              .samplingEstimators = &samplingEstimators,
                              .explainMode = getExplainMode(*expCtx, qkc)};

    // Collect the distinct join-graph namespaces whose storage-engine approximate leaf page count
    // is unavailable, forcing cost estimation onto the size-based fallback. 'collStats' covers
    // every collection in 'mca', a superset of the join-graph namespaces; collections referenced
    // only by the unoptimized suffix are never costed, so they are not counted.
    std::vector<NamespaceString> collectionsWithoutPageCount;
    for (const auto& nss : model.getDistinctNamespaces()) {
        if (!ctx.catStats.collStats.at(nss).hasApproxNumLeafPages()) {
            collectionsWithoutPageCount.push_back(nss);
        }
    }

    // Inject delay for testing purposes (allows tests to verify optimizationTimeMillis is
    // measured).
    if (MONGO_unlikely(sleepWhileJoinOptimizing.shouldFail())) {
        sleepWhileJoinOptimizing.execute(
            [](const BSONObj& data) { sleepmillis(data["ms"].numberInt()); });
    }

    auto swReordered = planJoinWithRetry(opCtx,
                                         expCtx,
                                         graphOnlyMca,
                                         ctx,
                                         enumerationIdxs,
                                         inljEligibleIdxs,
                                         hintedStrat,
                                         cacheMiss,
                                         metrics,
                                         collectionsWithoutPageCount.size());

    if (!swReordered.isOK()) {
        // Bail out of join optimization if the retry fails.
        return swReordered.getStatus();
    }
    auto reordered = std::move(swReordered.getValue());

    // Hash the join plan before the suffix pushdown below extends it, as the rejected plans carry
    // no suffix. Explain and the join plan cache entry both identify the plan by this hash.
    const size_t joinPlanHash = reordered.soln->hash();

    // Identify suffix stages that are eligible for SBE pushdown & consequently lower them to the
    // SBE executor with the join-reordered prefix.
    // Note: this uses the original MCA with all collections, not just the join-graph collections in
    // 'graphOnlyMca' because the SBE executor needs access to all collections pushed down to SBE.
    const size_t numPushedToSbe =
        attachSbeEligibleSuffix(opCtx, mca, model, reordered.baseNode, reordered.soln);
    finalizeSuffixPushdown(model, reordered.baseNode, numPushedToSbe, metrics);

    // Test hook: all sampling and join reordering is complete at this point.
    hangAfterJoinModelConstruction.pauseWhileSet(opCtx);

    // A cacheable plan runs a trial to establish its baseline before the executor is built.
    const bool runBaselineTrial = reordered.cachedJoinPlan != nullptr;

    // Lower to SBE. A plan that will run a trial is prepared by the trial instead.
    auto [planStagesAndData, sbeYieldPolicy] = lowerWinningJoinPlan(opCtx,
                                                                    model,
                                                                    mca,
                                                                    yieldPolicy,
                                                                    reordered.baseNode,
                                                                    *reordered.soln,
                                                                    &reordered.estimates,
                                                                    /*prepare=*/!runBaselineTrial,
                                                                    metrics);
    const size_t plannerOptions = plannerOptionsForSuffix(model);
    auto& baseNodeCQ = *model.getGraph().accessPathAt(reordered.baseNode);

    sbe::DebugPrintInfo debugPrintInfo{};
    LOGV2_DEBUG(11083905,
                5,
                "SBE plan for join-reordered query",
                "sbePlan"_attr =
                    sbe::DebugPrinter{}.print(planStagesAndData.first->debugPrint(debugPrintInfo)),
                "sbePlanStageData"_attr = planStagesAndData.second.debugString());

    // Prepare rejected plans if any.
    std::vector<JoinOptPlan> rejectedPlans;
    if (ctx.isExplain()) {
        rejectedPlans.reserve(reordered.rejectedSolns.size());
        for (auto&& rs : reordered.rejectedSolns) {
            auto soln = std::move(rs.first);
            auto baseNode = rs.second;
            // We don't count time spent on rejected plan lowering for explain.
            OpDebug::JoinOptimizationMetrics rejectedMetrics;
            auto [stagesAndData, _] = lowerToSbePlanStageTree(opCtx,
                                                              model.getGraph(),
                                                              yieldPolicy,
                                                              mca,
                                                              baseNode,
                                                              *soln,
                                                              &reordered.estimates,
                                                              /*prepare=*/false,
                                                              rejectedMetrics);
            rejectedPlans.push_back(JoinOptPlan{.soln = std::move(soln),
                                                .stage = std::move(stagesAndData.first),
                                                .data = std::move(stagesAndData.second)});
        }
    }

    // Collect per-namespace sampling metadata for explain output.
    boost::optional<PlanExplainerData> maybeExplainData;
    if (ctx.isExplain()) {
        PlanExplainerData explainData;
        for (const auto& [nss, estimator] : samplingEstimators) {
            const std::string serializedNss =
                NamespaceStringUtil::serialize(nss, expCtx->getSerializationContext());
            explainData.ceSamplingMetadata.emplace(serializedNss, estimator->getSamplingMetadata());
            if (auto ndvMetadata = estimator->getPersistedNDVMetadata(); !ndvMetadata.empty()) {
                explainData.fieldStatsMetadata.emplace(serializedNss, std::move(ndvMetadata));
            }
        }
        // Compute the join plan cache key hash for explain regardless of whether the join plan
        // cache is enabled.
        const JoinPlanCacheKey joinPlanCacheKey = cacheMiss
            ? cacheMiss->key
            : makeJoinPlanCacheKey(
                  opCtx, model.getGraph(), model.getResolvedPaths(), graphOnlyMca, querySettings);
        explainData.joinPlanCacheKeyHash = joinPlanCacheKey.hash();
        explainData.preExtensionWinningPlanHash = joinPlanHash;
        // Sort for a deterministic explain output.
        std::ranges::sort(collectionsWithoutPageCount);
        explainData.joinCollectionsWithoutPageCount = std::move(collectionsWithoutPageCount);
        // The join-reordering estimates cover the winning and the rejected plans, and are only
        // serialized by explain. The rejected plans were lowered above, so the map can be moved.
        explainData.estimates = std::move(reordered.estimates);
        maybeExplainData = std::move(explainData);
    }

    if (!runBaselineTrial) {
        // TODO SERVER-111913: Once we are no-longer cloning QSN for single-table plans, the
        // estimate map from CBR 'ctx.singleTableAccess.estimate' can be combined into the explain
        // data's estimates alongside the join-reordering estimates. We actually have several
        // canonical queries, so we don't try to pass one in.
        auto exec = plan_executor_factory::make(opCtx,
                                                /*cq=*/nullptr,
                                                std::move(reordered.soln),
                                                std::move(planStagesAndData),
                                                mca,
                                                plannerOptions,
                                                mca.getMainCollection()->ns(),
                                                std::move(sbeYieldPolicy),
                                                /*isFromPlanCache=*/false,
                                                cachedPlanHash,
                                                /*usedJoinOpt=*/true,
                                                std::move(rejectedPlans),
                                                /*remoteCursors=*/nullptr,
                                                /*remoteExplains=*/nullptr,
                                                /*classicRuntimePlannerStage=*/nullptr,
                                                std::move(maybeExplainData),
                                                PlanSelectionStrategy::kJoinOptimization);
        return JoinReorderedExecutorResult{.executor = std::move(exec), .model = std::move(model)};
    }

    tassert(13036804,
            "Join plan cache key and collection tags must be set when the join plan cache is "
            "in use",
            cacheMiss.has_value());
    // Explain only peeks at the join plan cache and never populates it, so a trialed plan never
    // carries explain-only data.
    tassert(13673702,
            "A join plan that runs a baseline trial must not carry explain data",
            rejectedPlans.empty() && !maybeExplainData);

    // Establish the winning plan's execution-statistics baseline by running it up to the trial
    // window with an uncapped tracker attached. Cache insertion is deferred until baseline metrics
    // are established at the end of the trial period.
    // TODO(SERVER-136925): consider taking min(limit, joinPlanCacheTrialWindow), as the classic
    // multi-planner does.
    const size_t maxTrialResults = static_cast<size_t>(qkc.getJoinPlanCacheTrialWindow());
    // The suffix stages that were not pushed down to SBE read the plan's results as Documents.
    const bool hasDocumentSourceSuffix = model.getSuffix() && model.getSuffix()->peekFront();
    auto [candidate, baseline] = runJoinTrial(opCtx,
                                              mca,
                                              baseNodeCQ,
                                              sbeYieldPolicy.get(),
                                              std::move(reordered.soln),
                                              std::move(planStagesAndData),
                                              makeBaselineTracker(),
                                              maxTrialResults,
                                              hasDocumentSourceSuffix);

    tryInsertIntoJoinPlanCache(
        opCtx,
        std::move(*cacheMiss),
        graphOnlyMca,
        model,
        candidateIdxs,
        pipeline,
        std::move(reordered.cachedJoinPlan),
        reordered.baseNode,
        joinPlanHash,
        baseline,
        candidate.stopCondition == MultiPlannerStopCondition::kStashSizeLimit,
        static_cast<size_t>(qkc.getJoinPlanCacheMaxReadsAndIntermediateRows()));

    // The executor serves the results buffered during the trial before pulling more from the plan.
    auto exec = plan_executor_factory::make(opCtx,
                                            /*cq=*/nullptr,
                                            std::move(candidate),
                                            mca,
                                            plannerOptions,
                                            mca.getMainCollection()->ns(),
                                            std::move(sbeYieldPolicy),
                                            /*remoteCursors=*/nullptr,
                                            /*remoteExplains=*/nullptr,
                                            /*cachedPlanHash=*/boost::none,
                                            PlanSelectionStrategy::kJoinOptimization);
    return JoinReorderedExecutorResult{.executor = std::move(exec), .model = std::move(model)};
}
}  // namespace mongo::join_ordering
