// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


// IWYU pragma: no_include "ext/alloc_traits.h"
#include "mongo/db/query/plan_explainer_impl.h"

#include "mongo/bson/bsonelement.h"
#include "mongo/bson/util/builder_fwd.h"
#include "mongo/db/exec/classic/cached_plan.h"
#include "mongo/db/exec/classic/collection_scan.h"
#include "mongo/db/exec/classic/count_scan.h"
#include "mongo/db/exec/classic/distinct_scan.h"
#include "mongo/db/exec/classic/idhack.h"
#include "mongo/db/exec/classic/index_scan.h"
#include "mongo/db/exec/classic/multi_plan.h"
#include "mongo/db/exec/classic/near.h"
#include "mongo/db/exec/classic/plan_stage.h"
#include "mongo/db/exec/classic/text_match.h"
#include "mongo/db/exec/plan_stats.h"
#include "mongo/db/field_ref.h"
#include "mongo/db/keypattern.h"
#include "mongo/db/query/compiler/optimizer/cost_based_ranker/estimates_storage.h"
#include "mongo/db/query/explain_policy.h"
#include "mongo/db/query/plan_ranking/plan_selection_strategy.h"
#include "mongo/db/query/plan_ranking_decision.h"
#include "mongo/db/query/plan_summary_stats_visitor.h"
#include "mongo/db/query/query_execution_knobs_gen.h"
#include "mongo/db/query/query_integration_knobs_gen.h"
#include "mongo/db/query/query_join_optimization_knobs_gen.h"
#include "mongo/db/query/record_id_bound.h"
#include "mongo/db/query/stage_builder/classic_stage_builder.h"
#include "mongo/platform/atomic.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/duration.h"
#include "mongo/util/str.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <set>
#include <utility>

#include <boost/container/flat_set.hpp>
#include <boost/container/vector.hpp>
#include <boost/none.hpp>
#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery


namespace mongo {
namespace {
/**
 * Adds to the plan summary string being built by 'sb' for the execution stage 'stage'.
 */
void addStageSummaryStr(const PlanStage* stage, StringBuilder& sb) {
    // First add the stage type string.
    const CommonStats* common = stage->getCommonStats();
    sb << common->stageTypeStr;

    // Some leaf nodes also provide info about the index they used.
    const SpecificStats* specific = stage->getSpecificStats();
    if (STAGE_COUNT_SCAN == stage->stageType()) {
        const CountScanStats* spec = static_cast<const CountScanStats*>(specific);
        const KeyPattern keyPattern{spec->keyPattern};
        sb << " " << keyPattern;
    } else if (STAGE_DISTINCT_SCAN == stage->stageType()) {
        const DistinctScanStats* spec = static_cast<const DistinctScanStats*>(specific);
        const KeyPattern keyPattern{spec->keyPattern};
        sb << " " << keyPattern;
    } else if (STAGE_GEO_NEAR_2D == stage->stageType()) {
        const NearStats* spec = static_cast<const NearStats*>(specific);
        const KeyPattern keyPattern{spec->keyPattern};
        sb << " " << keyPattern;
    } else if (STAGE_GEO_NEAR_2DSPHERE == stage->stageType()) {
        const NearStats* spec = static_cast<const NearStats*>(specific);
        const KeyPattern keyPattern{spec->keyPattern};
        sb << " " << keyPattern;
    } else if (STAGE_IXSCAN == stage->stageType()) {
        const IndexScanStats* spec = static_cast<const IndexScanStats*>(specific);
        const KeyPattern keyPattern{spec->keyPattern};
        sb << " " << keyPattern;
    } else if (STAGE_TEXT_MATCH == stage->stageType()) {
        const TextMatchStats* spec = static_cast<const TextMatchStats*>(specific);
        const KeyPattern keyPattern{spec->indexPrefix};
        sb << " " << keyPattern;
    }
}

/**
 * Traverses the tree rooted at 'root', and adds all nodes into the list 'flattened'. If a
 * MultiPlanStage is encountered, only adds the best plan and its children to 'flattened'.
 */
void flattenExecTree(const PlanStage* root, std::vector<const PlanStage*>* flattened) {
    flattened->push_back(root);

    if (root->stageType() == STAGE_MULTI_PLAN) {
        // Only add the winning plan from a MultiPlanStage.
        auto mps = static_cast<const MultiPlanStage*>(root);
        auto bestPlanIdx = mps->bestPlanIdx();
        tassert(3420001, "Trying to explain MultiPlanStage without best plan", bestPlanIdx);
        const auto winningStage = mps->getChildren()[*bestPlanIdx].get();
        flattenExecTree(winningStage, flattened);
        return;
    }

    for (const auto& child : root->getChildren()) {
        flattenExecTree(child.get(), flattened);
    }
}

/**
 * Adds a summary of the leaves of the winning plan under 'stage' to 'sb', e.g.
 * "IXSCAN { a: 1 }, IXSCAN { b: 1 }". If 'wrapInputs' is set, unions and intersections wrap their
 * inputs, e.g. "OR(IXSCAN { a: 1 }, IXSCAN { b: 1 })".
 */
void addPlanSummaryStr(const PlanStage* stage, StringBuilder& sb, bool wrapInputs) {
    if (stage->stageType() == STAGE_MULTI_PLAN) {
        auto mps = static_cast<const MultiPlanStage*>(stage);
        auto bestPlanIdx = mps->bestPlanIdx();
        tassert(13870600, "Trying to summarize MultiPlanStage without best plan", bestPlanIdx);
        addPlanSummaryStr(mps->getChildren()[*bestPlanIdx].get(), sb, wrapInputs);
        return;
    }

    const auto& children = stage->getChildren();
    if (children.empty()) {
        addStageSummaryStr(stage, sb);
        return;
    }
    const bool wrap = wrapInputs && isUnionOrIntersectionStageType(stage->stageType());
    if (wrap) {
        sb << stage->getCommonStats()->stageTypeStr << "(";
    }
    for (size_t i = 0; i < children.size(); ++i) {
        sb << (i ? ", " : "");
        addPlanSummaryStr(children[i].get(), sb, wrapInputs);
    }
    if (wrap) {
        sb << ")";
    }
}

std::vector<std::string> explainPlanSummary(const PlanStage* root) {
    StringBuilder sb;
    addPlanSummaryStr(root, sb, /*wrapInputs=*/true);
    return {sb.str()};
}

/**
 * Traverses the tree rooted at 'root', and call the callback for each node.
 * If there is a MultiPlanStage node, follows the subplan at 'planIdx'.
 */
template <typename Callback>
void traverseStatsTree(const PlanStageStats* root,
                       const boost::optional<size_t> planIdx,
                       const Callback& callback) {
    if (STAGE_MULTI_PLAN == root->stageType) {
        // Skip the MultiPlanStage, and continue with its planIdx child
        tassert(3420002, "Invalid child plan index", planIdx && planIdx < root->children.size());
        root = root->children[*planIdx].get();
    }
    callback(root);
    for (auto&& child : root->children) {
        traverseStatsTree(child.get(), planIdx, callback);
    }
}

/**
 * Given the SpecificStats object for a stage and the type of the stage, returns the number of index
 * keys examined by the stage.
 */
size_t getKeysExamined(StageType type, const SpecificStats* specific) {
    if (STAGE_IXSCAN == type) {
        const IndexScanStats* spec = static_cast<const IndexScanStats*>(specific);
        return spec->keysExamined;
    } else if (STAGE_IDHACK == type) {
        const IDHackStats* spec = static_cast<const IDHackStats*>(specific);
        return spec->keysExamined;
    } else if (STAGE_COUNT_SCAN == type) {
        const CountScanStats* spec = static_cast<const CountScanStats*>(specific);
        return spec->keysExamined;
    } else if (STAGE_DISTINCT_SCAN == type) {
        const DistinctScanStats* spec = static_cast<const DistinctScanStats*>(specific);
        return spec->keysExamined;
    }

    return 0;
}

/**
 * Given the SpecificStats object for a stage and the type of the stage, returns the number of
 * documents examined by the stage.
 */
size_t getDocsExamined(StageType type, const SpecificStats* specific) {
    if (STAGE_COLLSCAN == type || STAGE_COLLSCAN_MULTI_RANGE == type) {
        const CollectionScanStats* spec = static_cast<const CollectionScanStats*>(specific);
        return spec->docsTested;
    } else if (STAGE_FETCH == type) {
        const FetchStats* spec = static_cast<const FetchStats*>(specific);
        return spec->docsExamined;
    } else if (STAGE_IDHACK == type) {
        const IDHackStats* spec = static_cast<const IDHackStats*>(specific);
        return spec->docsExamined;
    } else if (STAGE_TEXT_OR == type) {
        const TextOrStats* spec = static_cast<const TextOrStats*>(specific);
        return spec->fetches;
    } else if (STAGE_DISTINCT_SCAN == type) {
        // If a FETCH stage is embedded within a covered DISTINCT_SCAN, the DISTINCT_SCAN will hold
        // the 'docsExamined' value.
        const DistinctScanStats* spec = static_cast<const DistinctScanStats*>(specific);
        return spec->docsExamined;
    } else if (STAGE_DELETE == type || STAGE_BATCHED_DELETE == type) {
        const DeleteStats* spec = static_cast<const DeleteStats*>(specific);
        return spec->docsFetched;
    } else if (STAGE_UPDATE == type) {
        const UpdateStats* spec = static_cast<const UpdateStats*>(specific);
        return spec->docsFetched;
    } else if (STAGE_TIMESERIES_MODIFY == type) {
        const TimeseriesModifyStats* spec = static_cast<const TimeseriesModifyStats*>(specific);
        return spec->docsFetched;
    }

    return 0;
}

/**
 * Appends the execution counters common to every stage (nReturned, works, needTime, ...). Called
 * by the legacy serializer when the policy requests execution stats, and by the V3 serializer
 * inside the per-node "statistics.multiPlanEstimate"/"multiPlanFinalize" subobjects. The
 * per-stage-specific counters are handled separately by appendStageCounters() below.
 */
void appendCommonExecStats(const PlanStageStats& stats, BSONObjBuilder* bob) {
    bob->appendNumber("nReturned", static_cast<long long>(stats.common.advanced));
    // Include the execution time if it was recorded.
    appendExecutionTimeFields(*bob, stats.common.executionTime);

    bob->appendNumber("works", static_cast<long long>(stats.common.works));
    bob->appendNumber("advanced", static_cast<long long>(stats.common.advanced));
    bob->appendNumber("needTime", static_cast<long long>(stats.common.needTime));
    bob->appendNumber("needYield", static_cast<long long>(stats.common.needYield));
    bob->appendNumber("saveState", static_cast<long long>(stats.common.yields));
    bob->appendNumber("restoreState", static_cast<long long>(stats.common.unyields));
    if (stats.common.failed)
        bob->appendBool("failed", stats.common.failed);
    bob->appendNumber("isEOF", stats.common.isEOF);
}

/**
 * Appends the stage-specific structural fields of 'stats' to 'bob' (keyPattern, indexBounds, nss,
 * sortPattern, direction, ...). 'querySolutionNode' is the QSN mapped to the stage, when known
 * (used for the per-stage namespace fields). 'topLevelBob' tracks the size of the overall explain
 * object for the index-bounds size guard.
 *
 * The legacy explain node shape interleaves the structural fields with the execution counters in
 * stage-dependent order, while the V3 node shape keeps the structure flat on the node and regroups
 * the counters under the per-node "statistics" subobject. The per-stage statements are therefore
 * split between this function and appendStageCounters() below, which share the same per-stage-type
 * dispatch; appendStageSpecificInfoLegacy() composes the two in the fused legacy order.
 */
void appendStageStructure(const QuerySolutionNode* querySolutionNode,
                          const PlanStageStats& stats,
                          BSONObjBuilder* bob,
                          const BSONObjBuilder* topLevelBob) {
    if (STAGE_COLLSCAN == stats.stageType) {
        CollectionScanStats* spec = static_cast<CollectionScanStats*>(stats.specific.get());
        if (auto qsnNode = dynamic_cast<const CollectionScanNode*>(querySolutionNode); qsnNode) {
            bob->append(
                "nss",
                NamespaceStringUtil::serialize(qsnNode->nss, SerializationContext::stateDefault()));
        }
        bob->append("direction", spec->direction > 0 ? "forward" : "backward");
        // For backwards compatibility, keep minRecord/maxRecord as the outer bounds.
        {
            const auto outerBounds = spec->rangeList.outerBounds();
            if (outerBounds.getMin()) {
                outerBounds.getMin()->appendToBSONAs(bob, "minRecord");
            }
            if (outerBounds.getMax()) {
                outerBounds.getMax()->appendToBSONAs(bob, "maxRecord");
            }
        }
        if (spec->rangeList.getRanges().size() != 1) {
            bob->appendArray("recordIdRanges", spec->rangeList.toBSONArray());
        }
    } else if (STAGE_COUNT_SCAN == stats.stageType) {
        CountScanStats* spec = static_cast<CountScanStats*>(stats.specific.get());
        if (auto qsnNode = dynamic_cast<const CountScanNode*>(querySolutionNode); qsnNode) {
            bob->append(
                "nss",
                NamespaceStringUtil::serialize(qsnNode->nss, SerializationContext::stateDefault()));
        }
        bob->append("keyPattern", spec->keyPattern);
        bob->append("indexName", spec->indexName);
        if (!spec->collation.isEmpty()) {
            bob->append("collation", spec->collation);
        }
        bob->appendBool("isMultiKey", spec->isMultiKey);
        if (!spec->multiKeyPaths.empty()) {
            appendMultikeyPaths(spec->keyPattern, spec->multiKeyPaths, bob);
        }
        bob->appendBool("isUnique", spec->isUnique);
        bob->appendBool("isSparse", spec->isSetSparseByUser);
        bob->appendBool("isPartial", spec->isPartial);
        bob->append("indexVersion", spec->indexVersion);

        BSONObjBuilder indexBoundsBob(bob->subobjStart("indexBounds"));
        indexBoundsBob.append("startKey", spec->startKey);
        indexBoundsBob.append("startKeyInclusive", spec->startKeyInclusive);
        indexBoundsBob.append("endKey", spec->endKey);
        indexBoundsBob.append("endKeyInclusive", spec->endKeyInclusive);
    } else if (STAGE_DISTINCT_SCAN == stats.stageType) {
        DistinctScanStats* spec = static_cast<DistinctScanStats*>(stats.specific.get());
        bob->append("keyPattern", spec->keyPattern);
        bob->append("indexName", spec->indexName);
        if (!spec->collation.isEmpty()) {
            bob->append("collation", spec->collation);
        }
        bob->appendBool("isMultiKey", spec->isMultiKey);
        if (!spec->multiKeyPaths.empty()) {
            appendMultikeyPaths(spec->keyPattern, spec->multiKeyPaths, bob);
        }
        bob->appendBool("isUnique", spec->isUnique);
        bob->appendBool("isSparse", spec->isSetSparseByUser);
        bob->appendBool("isPartial", spec->isPartial);
        if (spec->isShardFilteringDistinctScanEnabled) {
            bob->appendBool("isShardFiltering", spec->isShardFiltering);
            bob->appendBool("isFetching", spec->isFetching);
        }
        if (spec->unwindsArrays) {
            bob->appendBool("unwindsArrays", true);
        }
        bob->append("indexVersion", spec->indexVersion);
        bob->append("direction", spec->direction > 0 ? "forward" : "backward");

        if ((topLevelBob->len() + spec->indexBounds.objsize()) >
            internalQueryExplainSizeThresholdBytes.load()) {
            bob->append("warning", "index bounds omitted due to BSON size limit for explain");
        } else {
            bob->append("indexBounds", spec->indexBounds);
        }
    } else if (STAGE_FETCH == stats.stageType) {
        if (auto qsnNode = dynamic_cast<const FetchNode*>(querySolutionNode); qsnNode) {
            bob->append(
                "nss",
                NamespaceStringUtil::serialize(qsnNode->nss, SerializationContext::stateDefault()));
        }
    } else if (STAGE_GEO_NEAR_2D == stats.stageType || STAGE_GEO_NEAR_2DSPHERE == stats.stageType) {
        NearStats* spec = static_cast<NearStats*>(stats.specific.get());
        if (auto qsnNode = dynamic_cast<const GeoNear2DNode*>(querySolutionNode); qsnNode) {
            bob->append(
                "nss",
                NamespaceStringUtil::serialize(qsnNode->nss, SerializationContext::stateDefault()));
        } else if (auto qsnNode = dynamic_cast<const GeoNear2DSphereNode*>(querySolutionNode);
                   qsnNode) {
            bob->append(
                "nss",
                NamespaceStringUtil::serialize(qsnNode->nss, SerializationContext::stateDefault()));
        }
        bob->append("keyPattern", spec->keyPattern);
        bob->append("indexName", spec->indexName);
        bob->append("indexVersion", spec->indexVersion);
    } else if (STAGE_IXSCAN == stats.stageType) {
        IndexScanStats* spec = static_cast<IndexScanStats*>(stats.specific.get());
        if (auto qsnNode = dynamic_cast<const IndexScanNode*>(querySolutionNode); qsnNode) {
            bob->append(
                "nss",
                NamespaceStringUtil::serialize(qsnNode->nss, SerializationContext::stateDefault()));
        }
        bob->append("keyPattern", spec->keyPattern);
        bob->append("indexName", spec->indexName);
        if (!spec->collation.isEmpty()) {
            bob->append("collation", spec->collation);
        }
        bob->appendBool("isMultiKey", spec->isMultiKey);
        if (!spec->multiKeyPaths.empty()) {
            appendMultikeyPaths(spec->keyPattern, spec->multiKeyPaths, bob);
        }
        bob->appendBool("isUnique", spec->isUnique);
        bob->appendBool("isSparse", spec->isSetSparseByUser);
        bob->appendBool("isPartial", spec->isPartial);
        bob->append("indexVersion", spec->indexVersion);
        bob->append("direction", spec->direction > 0 ? "forward" : "backward");

        if ((topLevelBob->len() + spec->indexBounds.objsize()) >
            internalQueryExplainSizeThresholdBytes.load()) {
            bob->append("warning", "index bounds omitted due to BSON size limit for explain");
        } else {
            bob->append("indexBounds", spec->indexBounds);
        }
    } else if (STAGE_LIMIT == stats.stageType) {
        LimitStats* spec = static_cast<LimitStats*>(stats.specific.get());
        bob->appendNumber("limitAmount", static_cast<long long>(spec->limit));
    } else if (isProjectionStageType(stats.stageType)) {
        ProjectionStats* spec = static_cast<ProjectionStats*>(stats.specific.get());
        bob->append("transformBy", spec->projObj);
    } else if (STAGE_SKIP == stats.stageType) {
        SkipStats* spec = static_cast<SkipStats*>(stats.specific.get());
        bob->appendNumber("skipAmount", static_cast<long long>(spec->skip));
    } else if (isSortStageType(stats.stageType)) {
        SortStats* spec = static_cast<SortStats*>(stats.specific.get());
        bob->append("sortPattern", spec->sortPattern);
        bob->appendNumber("memLimit", static_cast<long long>(spec->maxMemoryUsageBytes));

        if (spec->limit > 0) {
            bob->appendNumber("limitAmount", static_cast<long long>(spec->limit));
        }

        bob->append("type", stats.stageType == STAGE_SORT_SIMPLE ? "simple" : "default");
    } else if (STAGE_SORT_MERGE == stats.stageType) {
        MergeSortStats* spec = static_cast<MergeSortStats*>(stats.specific.get());
        bob->append("sortPattern", spec->sortPattern);
    } else if (STAGE_TEXT_MATCH == stats.stageType) {
        TextMatchStats* spec = static_cast<TextMatchStats*>(stats.specific.get());
        if (auto qsnNode = dynamic_cast<const TextMatchNode*>(querySolutionNode); qsnNode) {
            bob->append(
                "nss",
                NamespaceStringUtil::serialize(qsnNode->nss, SerializationContext::stateDefault()));
        }
        bob->append("indexPrefix", spec->indexPrefix);
        bob->append("indexName", spec->indexName);
        bob->append("parsedTextQuery", spec->parsedTextQuery);
        bob->append("textIndexVersion", spec->textIndexVersion);
    } else if (STAGE_TIMESERIES_MODIFY == stats.stageType) {
        TimeseriesModifyStats* spec = static_cast<TimeseriesModifyStats*>(stats.specific.get());
        bob->append("opType", spec->opType);
        bob->append("bucketFilter", spec->bucketFilter);
        bob->append("residualFilter", spec->residualFilter);
    } else if (STAGE_SPOOL == stats.stageType) {
        SpoolStats* spec = static_cast<SpoolStats*>(stats.specific.get());
        bob->appendNumber("memLimit", static_cast<long long>(spec->maxMemoryUsageBytes));
        bob->appendNumber("diskLimit", static_cast<long long>(spec->maxDiskUsageBytes));
    } else if (STAGE_EOF == stats.stageType) {
        EofStats* spec = static_cast<EofStats*>(stats.specific.get());
        bob->append("type", eof_node::typeStr(spec->type));
    }
}

/**
 * Appends the stage-specific execution counters of 'stats' to 'bob' (keysExamined, docsExamined,
 * seeks, memUsage, spills, ...), unconditionally: the caller decides whether (and where) they are
 * emitted. The structural counterpart is appendStageStructure() above.
 */
void appendStageCounters(const PlanStageStats& stats, BSONObjBuilder* bob) {
    if (STAGE_AND_HASH == stats.stageType) {
        AndHashStats* spec = static_cast<AndHashStats*>(stats.specific.get());
        bob->appendNumber("memUsage", static_cast<long long>(spec->memUsage));
        bob->appendNumber("memLimit", static_cast<long long>(spec->memLimit));

        for (size_t i = 0; i < spec->mapAfterChild.size(); ++i) {
            bob->appendNumber(std::string(str::stream() << "mapAfterChild_" << i),
                              static_cast<long long>(spec->mapAfterChild[i]));
        }
    } else if (STAGE_AND_SORTED == stats.stageType) {
        AndSortedStats* spec = static_cast<AndSortedStats*>(stats.specific.get());
        for (size_t i = 0; i < spec->failedAnd.size(); ++i) {
            bob->appendNumber(std::string(str::stream() << "failedAnd_" << i),
                              static_cast<long long>(spec->failedAnd[i]));
        }
    } else if (STAGE_COLLSCAN == stats.stageType) {
        CollectionScanStats* spec = static_cast<CollectionScanStats*>(stats.specific.get());
        bob->appendNumber("docsExamined", static_cast<long long>(spec->docsTested));
        bob->appendNumber("seeks", static_cast<long long>(spec->seeks));
    } else if (STAGE_COUNT == stats.stageType) {
        CountStats* spec = static_cast<CountStats*>(stats.specific.get());
        bob->appendNumber("nCounted", spec->nCounted);
        bob->appendNumber("nSkipped", spec->nSkipped);
    } else if (STAGE_COUNT_SCAN == stats.stageType) {
        CountScanStats* spec = static_cast<CountScanStats*>(stats.specific.get());
        bob->appendNumber("keysExamined", static_cast<long long>(spec->keysExamined));
        if (feature_flags::gFeatureFlagQueryMemoryTracking.isEnabled()) {
            bob->appendNumber("peakTrackedMemBytes",
                              static_cast<long long>(spec->peakTrackedMemBytes));
        }
    } else if (STAGE_DELETE == stats.stageType || STAGE_BATCHED_DELETE == stats.stageType) {
        DeleteStats* spec = static_cast<DeleteStats*>(stats.specific.get());
        bob->appendNumber("nWouldDelete", static_cast<long long>(spec->docsDeleted));
    } else if (STAGE_DISTINCT_SCAN == stats.stageType) {
        DistinctScanStats* spec = static_cast<DistinctScanStats*>(stats.specific.get());
        bob->appendNumber("keysExamined", static_cast<long long>(spec->keysExamined));
        if (spec->isShardFilteringDistinctScanEnabled) {
            // Because we push FETCH and SHARD_FILTERING stages into the DISTINCT_SCAN stage
            // when applicable, we don't see FETCH's 'docsExamined' or SHARD_FILTERING's
            // 'chunkSkips' in the explain output. We also don't see if we were able to skip any
            // contiguous sequences of orphans ('orphanChunkSkips'). We add them to
            // DISTINCT_SCAN's explain here.
            bob->appendNumber("docsExamined", static_cast<long long>(spec->docsExamined));
            bob->appendNumber("chunkSkips", static_cast<long long>(spec->chunkSkips));
            bob->appendNumber("orphanChunkSkips", static_cast<long long>(spec->orphanChunkSkips));
        }
    } else if (STAGE_FETCH == stats.stageType) {
        FetchStats* spec = static_cast<FetchStats*>(stats.specific.get());
        bob->appendNumber("docsExamined", static_cast<long long>(spec->docsExamined));
        bob->appendNumber("alreadyHasObj", static_cast<long long>(spec->alreadyHasObj));
    } else if (STAGE_GEO_NEAR_2D == stats.stageType || STAGE_GEO_NEAR_2DSPHERE == stats.stageType) {
        NearStats* spec = static_cast<NearStats*>(stats.specific.get());
        BSONArrayBuilder intervalsBob(bob->subarrayStart("searchIntervals"));
        for (std::vector<IntervalStats>::const_iterator it = spec->intervalStats.begin();
             it != spec->intervalStats.end();
             ++it) {
            BSONObjBuilder intervalBob(intervalsBob.subobjStart());
            intervalBob.append("minDistance", it->minDistanceAllowed);
            intervalBob.append("maxDistance", it->maxDistanceAllowed);
            intervalBob.append("maxInclusive", it->inclusiveMaxDistanceAllowed);
            intervalBob.appendNumber("nBuffered", it->numResultsBuffered);
            intervalBob.appendNumber("nReturned", it->numResultsReturned);
        }
        intervalsBob.doneFast();
        bob->appendBool("usedDisk", (spec->spillingStats.getSpills() > 0));
        bob->appendNumber("spills", static_cast<long long>(spec->spillingStats.getSpills()));
        bob->appendNumber("spilledRecords",
                          static_cast<long long>(spec->spillingStats.getSpilledRecords()));
        bob->appendNumber("spilledBytes",
                          static_cast<long long>(spec->spillingStats.getSpilledBytes()));
        bob->appendNumber("spilledDataStorageSize",
                          static_cast<long long>(spec->spillingStats.getSpilledDataStorageSize()));
        if (feature_flags::gFeatureFlagQueryMemoryTracking.isEnabled()) {
            bob->appendNumber("peakTrackedMemBytes",
                              static_cast<long long>(spec->peakTrackedMemBytes));
        }
    } else if (STAGE_IDHACK == stats.stageType) {
        IDHackStats* spec = static_cast<IDHackStats*>(stats.specific.get());
        bob->appendNumber("keysExamined", static_cast<long long>(spec->keysExamined));
        bob->appendNumber("docsExamined", static_cast<long long>(spec->docsExamined));
    } else if (STAGE_IXSCAN == stats.stageType) {
        IndexScanStats* spec = static_cast<IndexScanStats*>(stats.specific.get());
        bob->appendNumber("keysExamined", static_cast<long long>(spec->keysExamined));
        bob->appendNumber("seeks", static_cast<long long>(spec->seeks));
        bob->appendNumber("dupsTested", static_cast<long long>(spec->dupsTested));
        bob->appendNumber("dupsDropped", static_cast<long long>(spec->dupsDropped));
        if (feature_flags::gFeatureFlagQueryMemoryTracking.isEnabled()) {
            bob->appendNumber("peakTrackedMemBytes",
                              static_cast<long long>(spec->peakTrackedMemBytes));
        }
    } else if (STAGE_OR == stats.stageType) {
        OrStats* spec = static_cast<OrStats*>(stats.specific.get());
        bob->appendNumber("dupsTested", static_cast<long long>(spec->dupsTested));
        bob->appendNumber("dupsDropped", static_cast<long long>(spec->dupsDropped));
        if (feature_flags::gFeatureFlagQueryMemoryTracking.isEnabled()) {
            bob->appendNumber("peakTrackedMemBytes",
                              static_cast<long long>(spec->peakTrackedMemBytes));
        }
    } else if (STAGE_PROJECTION_DEFAULT == stats.stageType) {
        ProjectionStats* spec = static_cast<ProjectionStats*>(stats.specific.get());
        // Only the default projection implementation evaluates expressions and tracks their memory.
        // Reporting also requires both the query and expression memory tracking feature flags, so
        // the peak isn't emitted as a misleading zero when tracking is off.
        if (feature_flags::gFeatureFlagQueryMemoryTracking.isEnabled() &&
            feature_flags::gFeatureFlagExpressionMemoryTracking.isEnabled()) {
            bob->appendNumber("peakTrackedMemBytes",
                              static_cast<long long>(spec->peakTrackedMemBytes));
        }
    } else if (STAGE_RECORD_STORE_FAST_COUNT == stats.stageType) {
        CountStats* spec = static_cast<CountStats*>(stats.specific.get());
        bob->appendNumber("nCounted", spec->nCounted);
        bob->appendNumber("nSkipped", spec->nSkipped);
    } else if (STAGE_SAMPLE_FROM_TIMESERIES_BUCKET == stats.stageType) {
        SampleFromTimeseriesBucketStats* spec =
            static_cast<SampleFromTimeseriesBucketStats*>(stats.specific.get());
        bob->appendNumber("nBucketsDiscarded", static_cast<long long>(spec->nBucketsDiscarded));
        bob->appendNumber("dupsTested", static_cast<long long>(spec->dupsTested));
        bob->appendNumber("dupsDropped", static_cast<long long>(spec->dupsDropped));
    } else if (STAGE_SHARDING_FILTER == stats.stageType) {
        ShardingFilterStats* spec = static_cast<ShardingFilterStats*>(stats.specific.get());
        bob->appendNumber("chunkSkips", static_cast<long long>(spec->chunkSkips));
    } else if (isSortStageType(stats.stageType)) {
        SortStats* spec = static_cast<SortStats*>(stats.specific.get());
        bob->appendNumber("totalDataSizeSorted", static_cast<long long>(spec->totalDataSizeBytes));
        bob->appendBool("usedDisk", (spec->spillingStats.getSpills() > 0));
        bob->appendNumber("spills", static_cast<long long>(spec->spillingStats.getSpills()));
        bob->appendNumber("spilledRecords",
                          static_cast<long long>(spec->spillingStats.getSpilledRecords()));
        bob->appendNumber("spilledBytes",
                          static_cast<long long>(spec->spillingStats.getSpilledBytes()));
        bob->appendNumber("spilledDataStorageSize",
                          static_cast<long long>(spec->spillingStats.getSpilledDataStorageSize()));
        if (feature_flags::gFeatureFlagQueryMemoryTracking.isEnabled()) {
            bob->appendNumber("peakTrackedMemBytes",
                              static_cast<long long>(spec->peakTrackedMemBytes));
        }
    } else if (STAGE_SORT_MERGE == stats.stageType) {
        MergeSortStats* spec = static_cast<MergeSortStats*>(stats.specific.get());
        bob->appendNumber("dupsTested", static_cast<long long>(spec->dupsTested));
        bob->appendNumber("dupsDropped", static_cast<long long>(spec->dupsDropped));
        if (feature_flags::gFeatureFlagQueryMemoryTracking.isEnabled()) {
            bob->appendNumber("peakTrackedMemBytes",
                              static_cast<long long>(spec->peakTrackedMemBytes));
        }
    } else if (STAGE_TEXT_MATCH == stats.stageType) {
        TextMatchStats* spec = static_cast<TextMatchStats*>(stats.specific.get());
        bob->appendNumber("docsRejected", static_cast<long long>(spec->docsRejected));
    } else if (STAGE_TEXT_OR == stats.stageType) {
        TextOrStats* spec = static_cast<TextOrStats*>(stats.specific.get());
        bob->appendNumber("docsExamined", static_cast<long long>(spec->fetches));
        bob->appendBool("usedDisk", (spec->spillingStats.getSpills() > 0));
        bob->appendNumber("spills", static_cast<long long>(spec->spillingStats.getSpills()));
        bob->appendNumber("spilledRecords",
                          static_cast<long long>(spec->spillingStats.getSpilledRecords()));
        bob->appendNumber("spilledBytes",
                          static_cast<long long>(spec->spillingStats.getSpilledBytes()));
        bob->appendNumber("spilledDataStorageSize",
                          static_cast<long long>(spec->spillingStats.getSpilledDataStorageSize()));
        if (feature_flags::gFeatureFlagQueryMemoryTracking.isEnabled()) {
            bob->appendNumber("peakTrackedMemBytes",
                              static_cast<long long>(spec->peakTrackedMemBytes));
        }
    } else if (STAGE_TIMESERIES_MODIFY == stats.stageType) {
        TimeseriesModifyStats* spec = static_cast<TimeseriesModifyStats*>(stats.specific.get());
        bob->appendNumber("nBucketsUnpacked", static_cast<long long>(spec->nBucketsUnpacked));

        bool isUpdate = spec->opType.starts_with("update");
        if (isUpdate) {
            bob->appendNumber("nMeasurementsMatched",
                              static_cast<long long>(spec->nMeasurementsMatched));
            bob->appendNumber("nMeasurementsUpdated",
                              static_cast<long long>(spec->nMeasurementsModified));
            bob->appendNumber("nMeasurementsUpserted",
                              static_cast<long long>(spec->nMeasurementsUpserted));
        } else {
            bob->appendNumber("nMeasurementsDeleted",
                              static_cast<long long>(spec->nMeasurementsModified));
        }
    } else if (STAGE_UNPACK_SAMPLED_TS_BUCKET == stats.stageType) {
        UnpackTimeseriesBucketStats* spec =
            static_cast<UnpackTimeseriesBucketStats*>(stats.specific.get());
        bob->appendNumber("nBucketsUnpacked", static_cast<long long>(spec->nBucketsUnpacked));
    } else if (STAGE_UPDATE == stats.stageType) {
        UpdateStats* spec = static_cast<UpdateStats*>(stats.specific.get());
        bob->appendNumber("nMatched", static_cast<long long>(spec->nMatched));
        bob->appendNumber("nWouldModify", static_cast<long long>(spec->nModified));
        bob->appendNumber("nWouldUpsert", static_cast<long long>(spec->nUpserted));
        // peakTrackedMemBytes tracks memory used by the record ID deduplicator. It is
        // populated for multi-updates that affect indexed values, and in explain mode it
        // reflects the records that would have been updated. It is omitted when 0 (for
        // example, single updates or updates that do not affect any index).
        if (feature_flags::gFeatureFlagQueryMemoryTracking.isEnabled() &&
            spec->peakTrackedMemBytes > 0) {
            bob->appendNumber("peakTrackedMemBytes",
                              static_cast<long long>(spec->peakTrackedMemBytes));
        }
    } else if (STAGE_SPOOL == stats.stageType) {
        SpoolStats* spec = static_cast<SpoolStats*>(stats.specific.get());
        bob->appendNumber("totalDataSizeSpooled", static_cast<long long>(spec->totalDataSizeBytes));
        bob->appendBool("usedDisk", (spec->spillingStats.getSpills() > 0));
        bob->appendNumber("spills", static_cast<long long>(spec->spillingStats.getSpills()));
        bob->appendNumber("spilledRecords",
                          static_cast<long long>(spec->spillingStats.getSpilledRecords()));
        bob->appendNumber("spilledDataStorageSize",
                          static_cast<long long>(spec->spillingStats.getSpilledDataStorageSize()));
        bob->appendNumber("spilledUncompressedDataSize",
                          static_cast<long long>(spec->spillingStats.getSpilledBytes()));
        if (feature_flags::gFeatureFlagQueryMemoryTracking.isEnabled()) {
            bob->appendNumber("peakTrackedMemBytes",
                              static_cast<long long>(spec->peakTrackedMemBytes));
        }
    }
}

/**
 * Appends the stage-specific explain info of 'stats' to 'bob' in the legacy node shape: the
 * structural fields, interleaved with the execution counters when 'explainPolicy' requests
 * execution stats, in the stage's legacy field order.
 */
void appendStageSpecificInfoLegacy(const QuerySolutionNode* querySolutionNode,
                                   const PlanStageStats& stats,
                                   const ExplainPolicy& explainPolicy,
                                   BSONObjBuilder* bob,
                                   const BSONObjBuilder* topLevelBob) {
    // TODO SERVER-131572: COUNT_SCAN is the only stage whose legacy explain output orders the
    // execution counters before the structural fields; every other stage emits structure first.
    // Normalizing that legacy field order removes this special case.
    if (STAGE_COUNT_SCAN == stats.stageType) {
        if (explainPolicy.hasExecStats()) {
            appendStageCounters(stats, bob);
        }
        appendStageStructure(querySolutionNode, stats, bob, topLevelBob);
        return;
    }

    appendStageStructure(querySolutionNode, stats, bob, topLevelBob);
    if (explainPolicy.hasExecStats()) {
        appendStageCounters(stats, bob);
    }
}

/**
 * Converts the stats tree 'stats' into a corresponding BSON object containing explain information.
 * If there is a MultiPlanStage node, skip that node, and follow the subplan at 'planIdx'.
 *
 * The content depends on 'explainPolicy'. Shared helpers take an ExplainPolicy rather than a raw
 * verbosity, so a caller can construct the policy once and pass it down (and so a future
 * settings-delta is taken into account without re-deriving from a verbosity).
 */
void statsToBSON(const stage_builder::PlanStageToQsnMap& planStageQsnMap,
                 const cost_based_ranker::EstimateMap& estimates,
                 const PlanStageStats& stats,
                 const ExplainPolicy& explainPolicy,
                 const boost::optional<size_t> planIdx,
                 BSONObjBuilder* bob,
                 BSONObjBuilder* topLevelBob,
                 boost::optional<bool> isCached = boost::none) {
    tassert(9378601, "encountered unexpected nullptr for BSONObjBuilder", bob);
    tassert(9378602, "encountered unexpected nullptr for BSONObjBuilder", topLevelBob);
    tassert(9258801, "encountered unexpected nullptr for planStage", stats.common.planStage);

    // Stop as soon as the BSON object we're building exceeds the limit.
    if (topLevelBob->len() > internalQueryExplainSizeThresholdBytes.load()) {
        bob->append("warning", "stats tree exceeded BSON size limit for explain");
        return;
    }

    if (STAGE_MULTI_PLAN == stats.stageType) {
        tassert(3420003, "Invalid child plan index", planIdx && planIdx < stats.children.size());
        const PlanStageStats* childStage = stats.children[*planIdx].get();
        statsToBSON(planStageQsnMap,
                    estimates,
                    *childStage,
                    explainPolicy,
                    planIdx,
                    bob,
                    topLevelBob,
                    isCached);
        return;
    }

    if (isCached) {
        bob->append("isCached", *isCached);
    }
    // The join optimization feature is incompatible with the classic engine. If the knob is
    // enabled, note that the join optimization was not used to make debugging easier.
    if (internalEnableJoinOptimization.load()) {
        bob->append("usedJoinOptimization", false);
    }

    // Stage name.
    bob->append("stage", stats.common.stageTypeStr);

    const QuerySolutionNode* querySolutionNode = nullptr;

    // The subplanner currently does not populate plan stages, so entries maybe missing.
    if (auto it = planStageQsnMap.find(stats.common.planStage); it != planStageQsnMap.end()) {
        querySolutionNode = it->second.qsn;
    }

    // Cost and cardinality of the stage.
    if (querySolutionNode && estimates.contains(querySolutionNode)) {
        const auto& est = *estimates.at(querySolutionNode);
        est.serialize(*bob);
        // Display 'inCE' as 'numKeys' for index scan and 'numDocs' for collection scan.
        if (est.inCE.has_value()) {
            double ce = est.inCE->toDouble();
            if (querySolutionNode->getType() == STAGE_IXSCAN) {
                bob->append("numKeysEstimate", ce);
            } else {
                bob->append("numDocsEstimate", ce);
            }
        }
        if (est.indexSeekCE.has_value()) {
            bob->append("indexSeekEstimate", est.indexSeekCE->toDouble());
        }
    }

    // Display the BSON representation of the filter, if there is one.
    if (!stats.common.filter.isEmpty()) {
        bob->append("filter", stats.common.filter);
    }

    // Some top-level exec stats get pulled out of the root stage.
    if (explainPolicy.hasExecStats()) {
        appendCommonExecStats(stats, bob);
    }

    // Stage-specific stats: the fused legacy emission (structure and counters interleaved in
    // stage-dependent order; the counters are present only when the policy requests execution
    // statistics).
    appendStageSpecificInfoLegacy(querySolutionNode, stats, explainPolicy, bob, topLevelBob);

    // We're done if there are no children.
    if (stats.children.empty()) {
        return;
    }

    // If there's just one child (a common scenario), avoid making an array. This makes
    // the output more readable by saving a level of nesting. Name the field 'inputStage'
    // rather than 'inputStages'.
    if (1 == stats.children.size()) {
        BSONObjBuilder childBob(bob->subobjStart("inputStage"));
        statsToBSON(planStageQsnMap,
                    estimates,
                    *stats.children[0],
                    explainPolicy,
                    planIdx,
                    &childBob,
                    topLevelBob);
        return;
    }

    // There is more than one child. Recursively call statsToBSON(...) on each
    // of them and add them to the 'inputStages' array.

    BSONArrayBuilder childrenBob(bob->subarrayStart("inputStages"));
    for (auto& child : stats.children) {
        BSONObjBuilder childBob(childrenBob.subobjStart());
        statsToBSON(
            planStageQsnMap, estimates, *child, explainPolicy, planIdx, &childBob, topLevelBob);
    }
    childrenBob.doneFast();
}
}  // namespace

void appendCostBasedStatsV3(StageType nodeType,
                            const cost_based_ranker::QSNEstimate& est,
                            BSONObjBuilder& statisticsBob) {
    BSONObjBuilder costBasedBob(statisticsBob.subobjStart("costBased"));
    est.serialize(costBasedBob);
    // Display 'inCE' as 'numKeys' for index scan and 'numDocs' for collection scan.
    if (est.inCE.has_value()) {
        double ce = est.inCE->toDouble();
        if (nodeType == STAGE_IXSCAN) {
            costBasedBob.append("numKeysEstimate", ce);
        } else {
            costBasedBob.append("numDocsEstimate", ce);
        }
    }
    if (est.indexSeekCE.has_value()) {
        costBasedBob.append("indexSeekEstimate", est.indexSeekCE->toDouble());
    }
}

boost::optional<double> rootCostOf(const cost_based_ranker::EstimateMap& estimates,
                                   const QuerySolutionNode* rootQsn) {
    if (rootQsn) {
        if (auto it = estimates.find(rootQsn); it != estimates.end()) {
            return it->second->cost.toDouble();
        }
    }
    return boost::none;
}

namespace {
/**
 * Returns the node of 'stats' that describes the same PlanStage the capped-phase stats
 * 'estimateRoot' were cloned from, or nullptr if there is none. Descends through a MultiPlanStage
 * node (into its 'planIdx' child) and through non-matching single-child wrapper stages. The match
 * may have more children than 'estimateRoot': a stage can add children after the capped phase
 * (e.g. a NearStage appends one child per search interval it opens), so the clone's children are
 * an index-aligned prefix of the final ones.
 */
const PlanStageStats* findMatchingEstimateNode(const PlanStageStats* stats,
                                               boost::optional<size_t> planIdx,
                                               const PlanStageStats& estimateRoot) {
    for (const auto* node = stats; node;
         node = node->children.size() == 1 ? node->children[0].get() : nullptr) {
        if (STAGE_MULTI_PLAN == node->stageType) {
            tassert(
                13312300, "Invalid child plan index", planIdx && *planIdx < node->children.size());
            node = node->children[*planIdx].get();
        }
        // The snapshot's node, found: same stage type, and at least as many children - the stage
        // may have added children after the snapshot was taken (see above), never removed any.
        if (node->stageType == estimateRoot.stageType &&
            node->children.size() >= estimateRoot.children.size()) {
            return node;
        }
    }
    return nullptr;
}

/**
 * Returns whether 'name' is a cumulative counter that can be subtracted to obtain per-phase
 * values, as opposed to point-in-time state.
 */
bool isCounterField(std::string_view name) {
    return name != "isEOF" && name != "failed" && name != "usedDisk" && name != "memLimit" &&
        name != "memUsage" && name != "peakTrackedMemBytes";
}

/**
 * Serializes the execution counters of one stats node - the common counters plus the
 * stage-specific ones - exactly the content of a node's multi-planner statistics subobject.
 */
BSONObj serializeNodeCounters(const PlanStageStats& stats) {
    BSONObjBuilder bob;
    appendCommonExecStats(stats, &bob);
    appendStageCounters(stats, &bob);
    return bob.obj();
}

/**
 * Appends to 'bob' the finalize-phase view of a node's counters: for every field of the
 * cumulative 'finalObj', its increment over the capped-phase 'estimateObj' (a field missing
 * from the snapshot counts from zero). Fields that are not numbers (e.g. GEO_NEAR's
 * searchIntervals) and fields that are not counters (see isCounterField()) take their final value
 * as-is.
 */
void appendNodeCounterDiff(const BSONObj& finalObj,
                           const BSONObj& estimateObj,
                           BSONObjBuilder* bob) {
    for (auto&& el : finalObj) {
        const std::string_view name = el.fieldNameStringData();
        if (!el.isNumber() || !isCounterField(name)) {
            bob->append(el);
            continue;
        }
        const BSONElement estimateEl = estimateObj[name];
        // A counter missing from the snapshot is EOO, which fails isNumber(): its capped-phase
        // value is taken as 0, so the whole final value is attributed to the finalize phase.
        const long long estimateValue = estimateEl.isNumber() ? estimateEl.safeNumberLong() : 0;
        const long long increment = el.safeNumberLong() - estimateValue;
        tassert(13312305,
                str::stream() << "negative finalize-phase increment for counter '" << name << "'",
                increment >= 0);
        bob->appendNumber(name, increment);
    }
}

/**
 * The recursive core of statsToBsonV3(). 'topLevelBob' is const: it is only read - to track the
 * size of the overall explain object for the size guard. Nodes cannot accidentally be appended to
 * it instead of 'bob'.
 *
 * The estimate-tree parameters implement the trial phase split of the multi-planner statistics:
 * 'estimateRoot' is the plan's candidate-rooted capped-phase stats (nullptr when the trial
 * had no capped phase), 'estimateAlignTarget' the node of the displayed tree it pairs with (see
 * findMatchingEstimateNode()), and 'estimateNode' the snapshot node paired with 'stats' - non-null
 * exactly on the aligned subtree, where the walk descends both trees in lockstep (they are clones
 * of the same PlanStage tree, so the snapshot's children are an index-aligned prefix of the final
 * ones; children the stage added after the capped phase have no capped-phase node and serialize as
 * finalize-only).
 */
void statsToBsonV3Impl(const stage_builder::PlanStageToQsnMap& planStageQsnMap,
                       const cost_based_ranker::EstimateMap& estimates,
                       const PlanStageStats& stats,
                       const PlanStageStats* estimateRoot,
                       const PlanStageStats* estimateAlignTarget,
                       const PlanStageStats* estimateNode,
                       const ExplainPolicy& explainPolicy,
                       bool isTrialTree,
                       boost::optional<size_t> planIdx,
                       BSONObjBuilder& bob,
                       const BSONObjBuilder& topLevelBob) {
    tassert(13052902, "encountered unexpected nullptr for planStage", stats.common.planStage);

    // Stop as soon as the BSON object we're building exceeds the limit.
    if (topLevelBob.len() > internalQueryExplainSizeThresholdBytes.load()) {
        bob.append("warning", "stats tree exceeded BSON size limit for explain");
        return;
    }

    if (STAGE_MULTI_PLAN == stats.stageType) {
        tassert(13052903, "Invalid child plan index", planIdx && planIdx < stats.children.size());
        const PlanStageStats* childStage = stats.children[*planIdx].get();
        statsToBsonV3Impl(planStageQsnMap,
                          estimates,
                          *childStage,
                          estimateRoot,
                          estimateAlignTarget,
                          childStage == estimateAlignTarget ? estimateRoot : estimateNode,
                          explainPolicy,
                          isTrialTree,
                          planIdx,
                          bob,
                          topLevelBob);
        return;
    }

    // Stage name.
    bob.append("stage", stats.common.stageTypeStr);

    const QuerySolutionNode* querySolutionNode = nullptr;

    // The subplanner currently does not populate plan stages, so entries maybe missing.
    if (auto it = planStageQsnMap.find(stats.common.planStage); it != planStageQsnMap.end()) {
        querySolutionNode = it->second.qsn;
        boost::optional<PlanNodeId> planNodeId = it->second.nodeId;
        // Read the id out of the mapping rather than through 'qsn': SBE lowering can free the node
        // this entry points at (see QsnMapping), and this is the one place that would otherwise
        // dereference it for every mapped stage regardless of type.
        if (planNodeId.has_value()) {
            bob.appendNumber("planNodeId", static_cast<long long>(planNodeId.value()));
        }
    }

    // Structural fields stay flat on the node.
    appendStageStructure(querySolutionNode, stats, &bob, &topLevelBob);

    // Display the BSON representation of the filter, if there is one.
    if (!stats.common.filter.isEmpty()) {
        bob.append("filter", stats.common.filter);
    }

    // The per-node "statistics" subobject holds two kinds of statistics: the cost-based ranker's
    // estimates ("costBased") and the multi-planner's trial counters ("multiPlanEstimate",
    // "multiPlanFinalize"). Each is present iff the policy requests that kind and it was computed
    // for this node. plannerChoice requests neither kind.
    const bool hasCostBased = explainPolicy.hasCostBasedStats() && querySolutionNode &&
        estimates.contains(querySolutionNode);
    const bool hasMultiPlan = explainPolicy.hasAllPlansStats() && isTrialTree;
    if (hasCostBased || hasMultiPlan) {
        BSONObjBuilder statisticsBob(bob.subobjStart("statistics"));
        if (hasCostBased) {
            appendCostBasedStatsV3(
                stats.stageType, *estimates.at(querySolutionNode), statisticsBob);
        }
        if (hasMultiPlan) {
            if (!estimateNode) {
                // One-phase node: the trial had no capped phase, this is a wrapper stage above
                // the candidate's own tree (an in-tree MultiPlanStage's parents, or the CountStage
                // explain stacks onto stored rejected count plans), or a child its parent stage
                // added after the capped phase - its counters accumulated entirely in the
                // finalize phase. The single subobject carries the cumulative counters, exactly
                // the content of the pre-split "statistics.multiPlan".
                BSONObjBuilder multiPlanFinalizeBob(statisticsBob.subobjStart("multiPlanFinalize"));
                appendCommonExecStats(stats, &multiPlanFinalizeBob);
                appendStageCounters(stats, &multiPlanFinalizeBob);
            } else {
                tassert(13312306,
                        "capped-phase stats node does not match the displayed stats tree",
                        estimateNode->stageType == stats.stageType &&
                            estimateNode->children.size() <= stats.children.size());
                tassert(13312307,
                        "estimate-phase works exceed the node's cumulative works",
                        stats.common.works >= estimateNode->common.works);
                const BSONObj estimateObj = serializeNodeCounters(*estimateNode);
                {
                    BSONObjBuilder multiPlanEstimateBob(
                        statisticsBob.subobjStart("multiPlanEstimate"));
                    multiPlanEstimateBob.appendElements(estimateObj);
                }
                // A phase's subobject exists only when the node did work in that phase:
                // "multiPlanFinalize" is suppressed when the node was not worked after the capped
                // phase.
                if (stats.common.works > estimateNode->common.works) {
                    BSONObjBuilder multiPlanFinalizeBob(
                        statisticsBob.subobjStart("multiPlanFinalize"));
                    appendNodeCounterDiff(
                        serializeNodeCounters(stats), estimateObj, &multiPlanFinalizeBob);
                }
            }
        }
    }

    // We're done if there are no children.
    if (stats.children.empty()) {
        return;
    }

    // Serialize the children into the 'inputStages' array. Unlike the legacy shape (which nests
    // a single child as the 'inputStage' object and only multiple children as the array), the V3
    // node shape always uses the array: one uniform traversal rule for consumers, even for the
    // common single-child chain.
    BSONArrayBuilder childrenBob(bob.subarrayStart("inputStages"));
    for (size_t i = 0; i < stats.children.size(); ++i) {
        const PlanStageStats* child = stats.children[i].get();
        // Below the aligned subtree the two trees descend in lockstep; above it, the pairing
        // starts exactly at the alignment target. A child beyond the snapshot's (prefix-aligned)
        // children was added after the capped phase and has no capped-phase node.
        const PlanStageStats* childEstimate = estimateNode
            ? (i < estimateNode->children.size() ? estimateNode->children[i].get() : nullptr)
            : (child == estimateAlignTarget ? estimateRoot : nullptr);
        BSONObjBuilder childBob(childrenBob.subobjStart());
        statsToBsonV3Impl(planStageQsnMap,
                          estimates,
                          *child,
                          estimateRoot,
                          estimateAlignTarget,
                          childEstimate,
                          explainPolicy,
                          isTrialTree,
                          planIdx,
                          childBob,
                          topLevelBob);
    }
    childrenBob.doneFast();
}
}  // namespace

void statsToBsonV3(const stage_builder::PlanStageToQsnMap& planStageQsnMap,
                   const cost_based_ranker::EstimateMap& estimates,
                   const PlanStageStats& stats,
                   const PlanStageStats* estimateStats,
                   const ExplainPolicy& explainPolicy,
                   bool isTrialTree,
                   boost::optional<size_t> planIdx,
                   BSONObjBuilder* bob,
                   const BSONObjBuilder* topLevelBob) {
    tassert(13052900, "encountered unexpected nullptr for BSONObjBuilder", bob);
    tassert(13052901, "encountered unexpected nullptr for BSONObjBuilder", topLevelBob);
    const PlanStageStats* estimateAlignTarget = nullptr;
    if (estimateStats) {
        estimateAlignTarget = findMatchingEstimateNode(&stats, planIdx, *estimateStats);
        tassert(13312304,
                "no counterpart of the capped-phase stats in the displayed stats tree",
                estimateAlignTarget);
    }
    statsToBsonV3Impl(planStageQsnMap,
                      estimates,
                      stats,
                      estimateStats,
                      estimateAlignTarget,
                      &stats == estimateAlignTarget ? estimateStats : nullptr,
                      explainPolicy,
                      isTrialTree,
                      planIdx,
                      *bob,
                      *topLevelBob);
}

PlanSummaryStats collectExecutionStatsSummary(const PlanStageStats* stats,
                                              const boost::optional<size_t> planIdx) {
    if (STAGE_MULTI_PLAN == stats->stageType) {
        tassert(3420004, "Invalid child plan index", planIdx && planIdx < stats->children.size());
        // Skip the MultiPlanStage when it is at the top of the plan, and extract stats from
        // its child of interest to the caller.
        stats = stats->children[*planIdx].get();
    }

    PlanSummaryStats summary;
    summary.nReturned = stats->common.advanced;
    summary.executionTime = stats->common.executionTime;

    // The visitor counts docs and keys separately, spillingSummary is used as a temp to prevent
    // double counting.
    PlanSummaryStats spillingSummary;
    PlanSummaryStatsVisitor spillingVisitor(spillingSummary);

    const auto statsNodeCallback = [&summary, &spillingVisitor](const PlanStageStats* statsNode) {
        tassert(3420005, "Unexpected MultiPlanStage", STAGE_MULTI_PLAN != statsNode->stageType);
        summary.totalKeysExamined +=
            getKeysExamined(statsNode->stageType, statsNode->specific.get());
        summary.totalDocsExamined +=
            getDocsExamined(statsNode->stageType, statsNode->specific.get());
        if (statsNode->specific) {
            statsNode->specific->acceptVisitor(&spillingVisitor);
        }
    };
    traverseStatsTree(stats, planIdx, statsNodeCallback);

    summary.spillingStatsPerStage = std::move(spillingSummary.spillingStatsPerStage);
    summary.planFailed = stats->common.failed;

    return summary;
}

void appendMultikeyPaths(const BSONObj& keyPattern,
                         const MultikeyPaths& multikeyPaths,
                         BSONObjBuilder* bob) {
    BSONObjBuilder subMultikeyPaths(bob->subobjStart("multiKeyPaths"));

    size_t i = 0;
    for (const auto& keyElem : keyPattern) {
        const FieldRef path{keyElem.fieldNameStringData()};

        BSONArrayBuilder arrMultikeyComponents(
            subMultikeyPaths.subarrayStart(keyElem.fieldNameStringData()));
        for (const auto& multikeyComponent : multikeyPaths[i]) {
            arrMultikeyComponents.append(path.dottedSubstring(0, multikeyComponent + 1));
        }
        arrMultikeyComponents.doneFast();

        ++i;
    }

    subMultikeyPaths.doneFast();
}

bool PlanExplainerImpl::areThereRejectedPlansToExplain() const {
    return _explainData.rejectedPlansWithStages.size() > 0 ||
        // This is needed because the backup plan may still belong in the multi plan stage.
        _explainData.multiPlannerWinningPlanTrialStats ||
        getStageByType(_root, STAGE_MULTI_PLAN) != nullptr;
    ;
}

std::string PlanExplainerImpl::getPlanSummary() const {
    StringBuilder sb;
    addPlanSummaryStr(_root, sb, /*wrapInputs=*/false);
    return sb.str();
}

std::vector<std::string> PlanExplainerImpl::getExplainPlanSummary() const {
    return explainPlanSummary(_root);
}

/**
 * Returns a pointer to a MultiPlanStage under 'root', or null if this plan has no such stage.
 */
MultiPlanStage* getMultiPlanStage(PlanStage* root) {
    if (!root) {
        return nullptr;
    }
    auto stage = getStageByType(root, STAGE_MULTI_PLAN);
    tassert(3420007,
            "Found stage must be MultiPlanStage",
            stage == nullptr || stage->stageType() == STAGE_MULTI_PLAN);
    auto mps = static_cast<MultiPlanStage*>(stage);
    return mps;
}

/**
 * If 'root' has a MultiPlanStage returns the index of its best plan. Otherwise returns an
 * initialized value.
 */
boost::optional<size_t> getWinningPlanIdx(PlanStage* root) {
    if (auto mps = getMultiPlanStage(root); mps) {
        auto planIdx = mps->bestPlanIdx();
        tassert(3420008, "Trying to get stats of a MultiPlanStage without winning plan", planIdx);
        return planIdx;
    }
    return {};
}

/**
 * If 'root' has a MultiPlanStage returns the score of its best plan.
 */
boost::optional<double> getWinningPlanScore(PlanStage* root) {
    if (const auto mps = getMultiPlanStage(root); mps) {
        auto bestPlanIdx = mps->bestPlanIdx();
        tassert(5408300,
                "Trying to get best plan index of a MultiPlanStage without winning plan",
                bestPlanIdx);
        return mps->getCandidateScore(*bestPlanIdx);
    }
    return {};
}

/**
 * If 'root' has a MultiPlanStage returns how the trial period of its best plan ended.
 */
boost::optional<MultiPlannerStopCondition> getWinningPlanStopCondition(PlanStage* root) {
    if (const auto mps = getMultiPlanStage(root); mps) {
        auto bestPlanIdx = mps->bestPlanIdx();
        tassert(13153001,
                "Trying to get best plan index of a MultiPlanStage without winning plan",
                bestPlanIdx);
        return mps->getCandidate(*bestPlanIdx).stopCondition;
    }
    return {};
}

PlanExplainerImpl::PlanExplainerImpl(PlanStage* root,
                                     boost::optional<size_t> cachedPlanHash,
                                     boost::optional<std::string> replanReason,
                                     boost::optional<PlanExplainerData> maybeExplainData,
                                     bool isExplain,
                                     boost::optional<PlanSelectionStrategy> planSelectionStrategy)
    : _root{root},
      _cachedPlanHash(cachedPlanHash),
      _replanReason(std::move(replanReason)),
      _explainData(maybeExplainData.has_value() ? std::move(maybeExplainData.value())
                                                : PlanExplainerData{}),
      _planSelectionStrategy(planSelectionStrategy) {
    // On the pure-multiplanning path the MultiPlanStage stays in the execution tree and the
    // ranking strategies export no winner trial snapshot, so the live tree holds the only copy of
    // the trial statistics - and executing the query keeps mutating the winner's subtree.
    // Construction happens after plan selection and before the explained query executes, so
    // snapshot the whole stats tree here (MultiPlanStage included: it may sit below a wrapping
    // root such as COUNT, and consumers skip it via the winning plan index) into the same slots
    // the ranking strategies populate on the other paths. The winner's "plans[]" entry is sourced
    // from it, showing trial statistics, never final-execution statistics. Explain commands only:
    // normal queries skip the stats-tree copy.
    if (isExplain && !_explainData.multiPlannerWinningPlanTrialStats && getMultiPlanStage(_root)) {
        _explainData.multiPlannerWinningPlanTrialStats = _root->getStats();
        _explainData.multiPlannerWinningPlanScore = getWinningPlanScore(_root);
        _explainData.multiPlannerWinningPlanStopCondition = getWinningPlanStopCondition(_root);
        // The winner's capped-phase stats, when its trial had a capped phase. Cloned, not
        // moved: the candidate stays inside the in-tree MultiPlanStage.
        const auto mps = getMultiPlanStage(_root);
        const auto& winnerCandidate = mps->getCandidate(*mps->bestPlanIdx());
        if (winnerCandidate.estimatePhaseStats) {
            _explainData.multiPlannerWinningPlanEstimateStats =
                std::unique_ptr<PlanStageStats>(winnerCandidate.estimatePhaseStats->clone());
            _explainData.multiPlannerWinningPlanEstimateStopCondition =
                winnerCandidate.estimatePhaseStopCondition;
        }
    }
}

void PlanExplainerImpl::doGetSummaryStats(PlanSummaryStats* statsOut) const {
    tassert(9378600, "Encountered unexpected nullptr for PlanSummaryStats", statsOut);
    // We can get some of the fields we need from the common stats stored in the
    // root stage of the plan tree.
    const CommonStats* common = _root->getCommonStats();
    statsOut->nReturned = common->advanced;
    // A classic plan tree never holds pushed-down pipeline stages, so its root is the access plan.
    statsOut->cursorStageReturned = common->advanced;

    // The other fields are aggregations over the stages in the plan tree. We flatten
    // the tree into a list and then compute these aggregations.
    std::vector<const PlanStage*> stages;
    flattenExecTree(_root, &stages);

    statsOut->totalKeysExamined = 0;
    statsOut->totalDocsExamined = 0;
    statsOut->indexesUsed.clear();
    statsOut->collectionScans = 0;
    statsOut->collectionScansNonTailable = 0;
    statsOut->spillingStatsPerStage.clear();

    statsOut->replanReason = _replanReason;
    statsOut->planSelectionStrategy = _planSelectionStrategy;

    PlanSummaryStatsVisitor visitor(*statsOut);

    for (const auto* stage : stages) {
        auto stageType = stage->stageType();

        if (const auto specificStats = stage->getSpecificStats()) {
            specificStats->acceptVisitor(&visitor);

            statsOut->totalKeysExamined += getKeysExamined(stageType, specificStats);
            statsOut->totalDocsExamined += getDocsExamined(stageType, specificStats);
        }

        switch (stageType) {
            case STAGE_IXSCAN: {
                const IndexScan* ixscan = static_cast<const IndexScan*>(stage);
                const IndexScanStats* ixscanStats =
                    static_cast<const IndexScanStats*>(ixscan->getSpecificStats());
                statsOut->indexesUsed.insert(ixscanStats->indexName);
                break;
            }
            case STAGE_COUNT_SCAN: {
                const CountScan* countScan = static_cast<const CountScan*>(stage);
                const CountScanStats* countScanStats =
                    static_cast<const CountScanStats*>(countScan->getSpecificStats());
                statsOut->indexesUsed.insert(countScanStats->indexName);
                break;
            }
            case STAGE_IDHACK: {
                const IDHackStage* idHackStage = static_cast<const IDHackStage*>(stage);
                const IDHackStats* idHackStats =
                    static_cast<const IDHackStats*>(idHackStage->getSpecificStats());
                statsOut->indexesUsed.insert(idHackStats->indexName);
                break;
            }
            case STAGE_DISTINCT_SCAN: {
                const DistinctScan* distinctScan = static_cast<const DistinctScan*>(stage);
                const DistinctScanStats* distinctScanStats =
                    static_cast<const DistinctScanStats*>(distinctScan->getSpecificStats());
                statsOut->indexesUsed.insert(distinctScanStats->indexName);
                break;
            }
            case STAGE_TEXT_MATCH: {
                const TextMatchStage* textStage = static_cast<const TextMatchStage*>(stage);
                const TextMatchStats* textStats =
                    static_cast<const TextMatchStats*>(textStage->getSpecificStats());
                statsOut->indexesUsed.insert(textStats->indexName);
                break;
            }
            case STAGE_GEO_NEAR_2D:
            case STAGE_GEO_NEAR_2DSPHERE: {
                const NearStage* nearStage = static_cast<const NearStage*>(stage);
                const NearStats* nearStats =
                    static_cast<const NearStats*>(nearStage->getSpecificStats());
                statsOut->indexesUsed.insert(nearStats->indexName);
                break;
            }
            case STAGE_CACHED_PLAN: {
                statsOut->fromPlanCache = true;
                break;
            }
            case STAGE_MULTI_PLAN: {
                const MultiPlanStage* multiPlan = static_cast<const MultiPlanStage*>(stage);
                const MultiPlanStats* multiPlanStats =
                    static_cast<const MultiPlanStats*>(multiPlan->getSpecificStats());
                // We want to ensure that the replanReason isn't both populated in MultiPlanStats
                // and stored in this class. If the replanReason was already populated above then
                // there should not also be a replanReason stored in MultiPlanStats.
                if (!statsOut->replanReason.has_value()) {
                    statsOut->replanReason = multiPlanStats->replanReason;
                } else {
                    tassert(12131700,
                            "Replan reason should only come from one source",
                            !multiPlanStats->replanReason.has_value());
                }

                statsOut->fromMultiPlanner = true;
                break;
            }
            case STAGE_COLLSCAN: {
                statsOut->collectionScans++;
                const auto collScan = static_cast<const CollectionScan*>(stage);
                const auto collScanStats =
                    static_cast<const CollectionScanStats*>(collScan->getSpecificStats());
                if (!collScanStats->tailable)
                    statsOut->collectionScansNonTailable++;
                break;
            }
            case STAGE_COLLSCAN_MULTI_RANGE: {
                statsOut->collectionScans++;
                // Multi-range collscans are clustered.
                // Clustered collscans are not tailable.
                statsOut->collectionScansNonTailable++;
                break;
            }
            default:
                break;
        }
    }
}

PlanExplainer::PlanStatsDetails PlanExplainerImpl::_formatPlanStats(
    const PlanStageStats* stats,
    const ExplainPolicy& explainPolicy,
    boost::optional<size_t> planIdx,
    boost::optional<double> score,
    boost::optional<size_t> solutionHash) const {
    boost::optional<PlanSummaryStats> summary;
    if (explainPolicy.hasExecStats()) {
        summary = collectExecutionStatsSummary(stats, planIdx);
        if (explainPolicy.hasAllPlansStats() && score) {
            summary->score = *score;
        }
    }

    bool isCached = _cachedPlanHash && solutionHash && (*_cachedPlanHash == *solutionHash);
    BSONObjBuilder bob;
    if (internalQueryAllowForcedPlanByHash.load() && solutionHash) {
        bob.append("solutionHashUnstable", (long long)*solutionHash);
    }
    statsToBSON(_explainData.planStageQsnMap,
                _explainData.estimates,
                *stats,
                explainPolicy,
                planIdx,
                &bob,
                &bob,
                isCached);
    return {bob.obj(), std::move(summary)};
}

PlanExplainer::PlanStatsDetails PlanExplainerImpl::getWinningPlanTrialStats() const {
    if (_explainData.multiPlannerWinningPlanTrialStats) {
        boost::optional<size_t> solutionHash;
        if (_solution) {
            solutionHash = _solution->hash();
        }
        // The snapshot is either the winner's own tree (exported by the ranking strategies) or,
        // for an explain whose MultiPlanStage stayed in the execution tree, the whole tree
        // captured at construction. In the latter case the winning plan index selects the
        // winner's subtree inside the MultiPlanStage; in the former it has no effect.
        return _formatPlanStats(_explainData.multiPlannerWinningPlanTrialStats.get(),
                                explainPolicyFor(ExplainOptions::Verbosity::kExecAllPlans),
                                getWinningPlanIdx(_root),
                                _explainData.multiPlannerWinningPlanScore,
                                solutionHash);
    }
    return getWinningPlanStats(ExplainOptions::Verbosity::kExecAllPlans);
}

std::vector<ExplainPlanEntry> PlanExplainerImpl::getPlanEntries(
    const ExplainPolicy& policy,
    PlanStatsFormat format,
    PlanSelectionStrategy decidingPlanRanker) const {
    if (format == PlanStatsFormat::kLegacy) {
        return _getPlanEntriesLegacy(policy);
    }
    return _getPlanEntriesV3(policy, decidingPlanRanker);
}

std::vector<ExplainPlanEntry> PlanExplainerImpl::_getPlanEntriesLegacy(
    const ExplainPolicy& policy) const {
    std::vector<ExplainPlanEntry> entries;

    // The winning (or sole) plan first; this entry is what the base class's getWinningPlanStats()
    // returns.
    const auto winningPlanIdx = getWinningPlanIdx(_root);
    auto winnerStats = _root->getStats();
    boost::optional<double> winnerScore;
    if (policy.hasAllPlansStats()) {
        winnerScore = getWinningPlanScore(_root);
    }
    boost::optional<size_t> solutionHash;
    if (_solution) {
        solutionHash = _solution->hash();
    }
    auto winner =
        _formatPlanStats(winnerStats.get(), policy, winningPlanIdx, winnerScore, solutionHash);
    entries.push_back(ExplainPlanEntry{std::move(winner.first), std::move(winner.second)});

    // Then the remaining candidates, in the order produced by the rejected-plan enumeration -
    // exactly the legacy accessors' semantics. The doc-rule ordering (by the deciding ranker's
    // metric) is a kV3-format behavior; see _getPlanEntriesV3().
    auto pushRejectedEntry = [&](const PlanStage* plan,
                                 const PlanStageStats* stats,
                                 boost::optional<size_t> planIdx,
                                 boost::optional<double> score,
                                 boost::optional<size_t> rejectedSolutionHash) {
        auto details = _formatPlanStats(stats, policy, planIdx, score, rejectedSolutionHash);
        entries.push_back(ExplainPlanEntry{
            std::move(details.first), std::move(details.second), explainPlanSummary(plan)});
    };
    // TODO SERVER-117119. Delete to make plan explainer multiplanner unaware. Leverage
    // _explainsData's contents.
    if (auto mps = getMultiPlanStage(_root)) {
        auto bestPlanIdx = mps->bestPlanIdx();

        tassert(
            3420009, "Trying to get stats of a MultiPlanStage without winning plan", bestPlanIdx);

        const auto mpsStats = mps->getStats();
        // Get the stats from the trial period for all the plans.
        for (size_t i = 0; i < mpsStats->children.size(); ++i) {
            if (i != *bestPlanIdx) {
                const auto& candidate = mps->getCandidate(i);
                boost::optional<double> score;
                if (policy.hasAllPlansStats()) {
                    score = mps->getCandidateScore(i);
                }
                auto stats = _root->getStats();
                pushRejectedEntry(
                    candidate.root, stats.get(), i, score, candidate.solution->hash());
            }
        }
    }

    for (size_t i = 0; i < _explainData.rejectedPlansWithStages.size(); ++i) {
        auto&& rejectedPlan = _explainData.rejectedPlansWithStages[i].planStage;
        auto&& rejectedSoln = _explainData.rejectedPlansWithStages[i].solution;
        boost::optional<double> score;
        if (policy.hasAllPlansStats()) {
            score = rejectedSoln->score;
        }
        auto stats = rejectedPlan->getStats();
        pushRejectedEntry(rejectedPlan.get(), stats.get(), i, score, rejectedSoln->hash());
    }

    return entries;
}

namespace {
/**
 * One candidate plan collected by the V3 per-plan enumeration
 * (PlanExplainerImpl::_getPlanEntriesV3()): a normalized view over the heterogeneous candidate
 * sources (candidates still inside a MultiPlanStage, stored rejected plans, the never-ran
 * CBR-costed duplicates), carrying the plan's stats tree plus the keys the merging and ordering
 * decisions need.
 */
struct NormalizedPlanInfo {
    // The plan's stats tree to display: the trial tree for multi-planned candidates, an
    // unexecuted display tree for plans that never ran.
    std::unique_ptr<PlanStageStats> stats;
    // The MultiPlanStage child index to follow when 'stats' still contains that stage.
    boost::optional<size_t> planIdx;
    // Whether 'stats' carries multi-planning trial counters.
    bool ranTrial = false;
    // How the plan's trial period ended, for plans that ran one.
    boost::optional<MultiPlannerStopCondition> stopCondition;
    // The plan's capped-phase stats and stop condition (SolutionWithPlanStage::estimateStats /
    // estimateStopCondition); null when its trial had no capped phase. Unlike 'stats' the
    // snapshot's root excludes the MultiPlanStage.
    std::unique_ptr<PlanStageStats> estimateStats;
    boost::optional<MultiPlannerStopCondition> estimateStopCondition;
    // The displayed trial score (QuerySolution::score; no tie-breaking bonuses).
    boost::optional<double> score;
    // The final ranking score (trial score plus tie-breaking bonuses): sorting by it descending
    // reproduces PlanRankingDecision::candidateOrder.
    boost::optional<double> adjustedScore;
    // The cost-based ranker's root cost estimate for this plan, when it was costed.
    boost::optional<double> cost;
    boost::optional<size_t> solutionHash;
    // The plan's QuerySolutionNode root for the displayed tree, when known.
    const QuerySolutionNode* solutionRoot = nullptr;
    // When this candidate was merged from a trial tree plus a never-ran CBR-costed duplicate of
    // the same solution, the duplicate's structurally identical solution root: the estimates it
    // carries are remapped onto the displayed (trial) tree at serialization time.
    const QuerySolutionNode* estimateSourceRoot = nullptr;
};

/**
 * Copies the estimates the cost-based ranker computed for the tree rooted at 'sourceRoot' into
 * 'out', re-keyed by the corresponding nodes of the structurally identical tree rooted at
 * 'displayedRoot'. CBR re-enumerates plans internally, so its QSN objects differ from the
 * multi-planner's even when the plans are identical (matched by QuerySolution hash); this is the
 * display-time counterpart of the remapping the ranking strategies perform for the winning plan.
 */
void remapEstimatesForDisplay(const QuerySolutionNode* displayedRoot,
                              const QuerySolutionNode* sourceRoot,
                              const cost_based_ranker::EstimateMap& sourceEstimates,
                              cost_based_ranker::EstimateMap& out) {
    if (auto it = sourceEstimates.find(sourceRoot); it != sourceEstimates.end()) {
        out[displayedRoot] = std::make_unique<cost_based_ranker::QSNEstimate>(*it->second);
    }
    tassert(13052906,
            "QSN tree structure mismatch between the displayed and the estimate-carrying plan",
            displayedRoot->children.size() == sourceRoot->children.size());
    for (size_t i = 0; i < displayedRoot->children.size(); ++i) {
        remapEstimatesForDisplay(
            displayedRoot->children[i].get(), sourceRoot->children[i].get(), sourceEstimates, out);
    }
}

/**
 * The single place where the order of the plans inside the V3 explain "plans[]" array is decided.
 * The winning plan is not part of 'candidates': it is emitted first, unconditionally, exactly as
 * chosen by the ranking machinery (never re-derived here). The plans after the winner are ordered
 * by the metric of the ranker that decided ('decidingPlanRanker', threaded from
 * PlanExplainer::getPlanSelectionStrategy()):
 *
 * - Multi-planner decided: ranked plans by their final ranking score descending - the adjusted
 *   score (trial score plus tie-breaking bonuses, i.e. PlanRankingDecision::candidateOrder) when
 *   available, else the plain trial score - then never-trialed cost-only plans by cost estimate
 *   ascending, then plans lacking both metrics.
 * - Cost-based ranker decided: every plan by root cost estimate ascending. CBR decides only when
 *   it costed every plan, and the duplicate merge has already attached the clone costs to the
 *   trial trees, so every candidate carries a cost and this order is total. Trial statistics and
 *   scores may exist (capped/abandoned trials) but never participate in the ordering - they are
 *   not budget-comparable.
 * - No ranking decision recorded (single plan, cached plan): candidates contains 1 or 0 entries.
 *
 * Ties everywhere are broken by enumeration order (stable sort).
 */
void orderV3PlanCandidates(PlanSelectionStrategy decidingPlanRanker,
                           std::vector<NormalizedPlanInfo>& candidates) {
    switch (decidingPlanRanker) {
        case PlanSelectionStrategy::kCostBasedRanker:
            std::stable_sort(candidates.begin(),
                             candidates.end(),
                             [](const NormalizedPlanInfo& lhs, const NormalizedPlanInfo& rhs) {
                                 tassert(13152500,
                                         "CBR decided the winning plan but a candidate carries no "
                                         "cost estimate",
                                         lhs.cost.has_value() && rhs.cost.has_value());
                                 return *lhs.cost < *rhs.cost;
                             });
            return;
        case PlanSelectionStrategy::kMultiPlanner: {
            // A plan that also carries a CBR cost still sorts by its score: the deciding metric.
            auto rankOf = [](const NormalizedPlanInfo& c) {
                return (c.score || c.adjustedScore) ? 0 : (c.cost ? 1 : 2);
            };
            auto rankingScoreOf = [](const NormalizedPlanInfo& c) {
                return c.adjustedScore ? *c.adjustedScore : *c.score;
            };
            std::stable_sort(candidates.begin(),
                             candidates.end(),
                             [&](const NormalizedPlanInfo& lhs, const NormalizedPlanInfo& rhs) {
                                 const int lhsRank = rankOf(lhs);
                                 const int rhsRank = rankOf(rhs);
                                 if (lhsRank != rhsRank) {
                                     return lhsRank < rhsRank;
                                 }
                                 if (lhsRank == 0) {
                                     return rankingScoreOf(lhs) > rankingScoreOf(rhs);
                                 }
                                 if (lhsRank == 1) {
                                     return *lhs.cost < *rhs.cost;
                                 }
                                 return false;
                             });
            return;
        }
        case PlanSelectionStrategy::kSinglePlan:
        case PlanSelectionStrategy::kCachedPlan:
        case PlanSelectionStrategy::kExpress:
            // No ranking decision (single plan, cached plan, express path): enumeration order.
            return;
        case PlanSelectionStrategy::kJoinOptimization:
        case PlanSelectionStrategy::kJoinCachedPlan:
            MONGO_UNIMPLEMENTED_TASSERT(13518400);
    }
    MONGO_UNREACHABLE_TASSERT(13052907);
}

/**
 * Serializes one collected plan into the entry getPlanEntries() returns. The plan-level summary
 * is collected whenever the policy requests any execution statistics - hasExecStats() or
 * hasAllPlansStats() - so plan-level trial totals exist at the V3 plannerStats verbosity, which
 * requests trial statistics without winner-execution statistics. A plan whose estimates live on a
 * merged duplicate's QSNs (plan.estimateSourceRoot) is serialized with a per-plan remapped
 * estimate map.
 */
ExplainPlanEntry makeV3PlanEntry(const NormalizedPlanInfo& plan,
                                 const ExplainPolicy& policy,
                                 const PlanExplainerData& explainData,
                                 boost::optional<size_t> cachedPlanHash) {
    ExplainPlanEntry entry;
    entry.hasTrialStats = plan.ranTrial;
    entry.isCached = cachedPlanHash && plan.solutionHash && (*cachedPlanHash == *plan.solutionHash);
    entry.solutionHash = plan.solutionHash;
    entry.stopCondition = plan.stopCondition;
    if (policy.hasExecStats() || policy.hasAllPlansStats()) {
        entry.summary = collectExecutionStatsSummary(plan.stats.get(), plan.planIdx);
        if (policy.hasAllPlansStats() && plan.score) {
            entry.summary->score = *plan.score;
        }
        if (plan.estimateStats) {
            // Two-phase trial: the estimate totals come from the capped-phase stats. The
            // finalize totals are the increments the plan accumulated after the capped phase,
            // computed over the snapshot's counterpart node in the final tree.
            // 'finalizeSummary' is set only if the plan did work after the capped phase. The
            // candidate root's works counter is the criterion, since in a classic tree all work
            // flows through the root's work() calls.
            const auto* candidateRoot =
                findMatchingEstimateNode(plan.stats.get(), plan.planIdx, *plan.estimateStats);
            tassert(13312301,
                    "no counterpart of the capped-phase stats in the displayed stats tree",
                    candidateRoot);
            tassert(13312302,
                    "estimate-phase works exceed the cumulative works",
                    candidateRoot->common.works >= plan.estimateStats->common.works);
            entry.estimateSummary =
                collectExecutionStatsSummary(plan.estimateStats.get(), boost::none);
            entry.estimateStopCondition = plan.estimateStopCondition;
            if (candidateRoot->common.works > plan.estimateStats->common.works) {
                const PlanSummaryStats finalTotals =
                    collectExecutionStatsSummary(candidateRoot, boost::none);
                const PlanSummaryStats& estimateTotals = *entry.estimateSummary;
                tassert(13312303,
                        "estimate-phase totals exceed the cumulative totals",
                        finalTotals.nReturned >= estimateTotals.nReturned &&
                            finalTotals.totalKeysExamined >= estimateTotals.totalKeysExamined &&
                            finalTotals.totalDocsExamined >= estimateTotals.totalDocsExamined &&
                            finalTotals.executionTime.executionTimeEstimate >=
                                estimateTotals.executionTime.executionTimeEstimate);
                PlanSummaryStats finalizeTotals;
                finalizeTotals.nReturned = finalTotals.nReturned - estimateTotals.nReturned;
                finalizeTotals.totalKeysExamined =
                    finalTotals.totalKeysExamined - estimateTotals.totalKeysExamined;
                finalizeTotals.totalDocsExamined =
                    finalTotals.totalDocsExamined - estimateTotals.totalDocsExamined;
                finalizeTotals.executionTime =
                    QueryExecTime{finalTotals.executionTime.precision,
                                  finalTotals.executionTime.executionTimeEstimate -
                                      estimateTotals.executionTime.executionTimeEstimate};
                // A state, not a counter: the finalize phase reports the final value.
                finalizeTotals.planFailed = finalTotals.planFailed;
                entry.finalizeSummary = std::move(finalizeTotals);
            }
        } else if (plan.ranTrial) {
            // One-phase trial (no capped phase): the whole trial is the finalize phase, so its
            // totals are the plan's cumulative totals.
            entry.finalizeSummary = *entry.summary;
        }
    }

    boost::optional<cost_based_ranker::EstimateMap> remappedEstimates;
    if (plan.estimateSourceRoot && plan.solutionRoot) {
        remappedEstimates.emplace();
        remapEstimatesForDisplay(
            plan.solutionRoot, plan.estimateSourceRoot, explainData.estimates, *remappedEstimates);
    }

    BSONObjBuilder bob;
    statsToBsonV3(explainData.planStageQsnMap,
                  remappedEstimates ? *remappedEstimates : explainData.estimates,
                  *plan.stats,
                  plan.estimateStats.get(),
                  policy,
                  plan.ranTrial,
                  plan.planIdx,
                  &bob,
                  &bob);
    entry.planStatsTree = bob.obj();
    return entry;
}
}  // namespace

std::vector<ExplainPlanEntry> PlanExplainerImpl::_getPlanEntriesV3(
    const ExplainPolicy& policy, PlanSelectionStrategy decidingPlanRanker) const {
    // The winning (or sole) plan, always first - exactly as chosen by the ranking machinery.
    // Its tree must show trial statistics, not final-execution statistics: at execStats the
    // plan root has accumulated real-execution counters, and using them would make the
    // queryPlanner section differ between plannerStats and execStats. The stats tree is
    // therefore sourced from one of two places:
    // - A pre-execution trial snapshot, when one exists. It has two producers: the CBR-based
    //   ranking strategies export the winner's own tree, and on the pure-multiplanning path
    //   the constructor captures the whole stats tree for explain commands. In the latter
    //   case the snapshot still contains the MultiPlanStage, and the winning plan index
    //   selects the winner's subtree inside it.
    // - The live root, when there is no snapshot. Then no trial ran the root carries no trial
    //   counters to preserve and is safe to read.
    NormalizedPlanInfo winner;
    if (_solution) {
        winner.solutionHash = _solution->hash();
        winner.solutionRoot = _solution->root();
    }
    winner.planIdx = getWinningPlanIdx(_root);
    if (_explainData.multiPlannerWinningPlanTrialStats) {
        winner.stats = std::unique_ptr<PlanStageStats>(
            _explainData.multiPlannerWinningPlanTrialStats->clone());
        winner.score = _explainData.multiPlannerWinningPlanScore;
        winner.ranTrial = true;
        winner.stopCondition = _explainData.multiPlannerWinningPlanStopCondition;
        if (_explainData.multiPlannerWinningPlanEstimateStats) {
            winner.estimateStats = std::unique_ptr<PlanStageStats>(
                _explainData.multiPlannerWinningPlanEstimateStats->clone());
            winner.estimateStopCondition =
                _explainData.multiPlannerWinningPlanEstimateStopCondition;
        }
    } else {
        winner.stats = _root->getStats();
        winner.score = getWinningPlanScore(_root);
        winner.ranTrial = winner.planIdx.has_value();
        // The winner is still a candidate of the in-tree MultiPlanStage, which is also the only way
        // 'ranTrial' can be true here, so its stop condition and capped-phase stats are read
        // from the candidate itself.
        if (winner.ranTrial) {
            if (auto mps = getMultiPlanStage(_root)) {
                const auto& candidate = mps->getCandidate(*winner.planIdx);
                winner.stopCondition = candidate.stopCondition;
                if (candidate.estimatePhaseStats) {
                    winner.estimateStats =
                        std::unique_ptr<PlanStageStats>(candidate.estimatePhaseStats->clone());
                    winner.estimateStopCondition = candidate.estimatePhaseStopCondition;
                }
            }
        }
    }

    // The remaining candidates: collect one NormalizedPlanInfo per plan first, so duplicates can
    // be merged and the set ordered before serialization.
    std::vector<NormalizedPlanInfo> candidates;

    // Candidates still inside an in-tree MultiPlanStage (their trees are trial trees).
    if (auto mps = getMultiPlanStage(_root)) {
        auto bestPlanIdx = mps->bestPlanIdx();
        tassert(
            13052904, "Trying to get stats of a MultiPlanStage without winning plan", bestPlanIdx);
        const auto mpsStats = mps->getStats();
        for (size_t i = 0; i < mpsStats->children.size(); ++i) {
            if (i == *bestPlanIdx) {
                continue;
            }
            const auto& candidate = mps->getCandidate(i);
            // Non-winner subtrees do not accumulate work after plan selection. The candidate's
            // capped-phase stats are cloned: the candidate stays inside the stage and the
            // enumeration must be repeatable.
            candidates.push_back(NormalizedPlanInfo{
                _root->getStats(),
                i,
                /*ranTrial*/ true,
                candidate.stopCondition,
                candidate.estimatePhaseStats
                    ? std::unique_ptr<PlanStageStats>(candidate.estimatePhaseStats->clone())
                    : nullptr,
                candidate.estimatePhaseStopCondition,
                mps->getCandidateScore(i),
                candidate.adjustedScore,
                rootCostOf(_explainData.estimates, candidate.solution->root()),
                candidate.solution->hash(),
                candidate.solution->root()});
        }
    }

    // Stored rejected plans: multi-planned ones carry their trial tree ('ranTrial'); plans that
    // never ran (e.g. CBR-rejected) carry an unexecuted display tree and, since
    // QuerySolution::score is only ever written by the multi-planner's scorer, no score either.
    for (auto&& rejected : _explainData.rejectedPlansWithStages) {
        candidates.push_back(NormalizedPlanInfo{
            rejected.planStage->getStats(),
            boost::none,
            rejected.ranTrial,
            rejected.ranTrial ? rejected.stopCondition : boost::none,
            rejected.estimateStats
                ? std::unique_ptr<PlanStageStats>(rejected.estimateStats->clone())
                : nullptr,
            rejected.estimateStopCondition,
            rejected.ranTrial ? rejected.solution->score : boost::none,
            rejected.ranTrial ? rejected.adjustedScore : boost::none,
            rootCostOf(_explainData.estimates, rejected.solution->root()),
            rejected.solution->hash(),
            rejected.solution->root()});
    }

    // TODO SERVER-132011: move this duplicate-plan pairing and estimate remapping into the
    // ranking strategies, which own the duplication; explain then only skips records marked as
    // duplicates and reads estimates directly off each displayed tree.
    //
    // Merge duplicate representations of the same logical plan. On the mixed ranking paths a
    // plan the cost-based ranker costed can surface twice: as its trial tree (multi-planned, no
    // estimates - CBR keys its estimates by its own internally re-enumerated QSN clones) and as
    // that never-ran CBR clone (estimates, no trial statistics). Each logical plan must appear as
    // ONE plans[] entry whose statistics document carries both families, so match the never-ran
    // clones against the trial-carrying plans (and the winner) by QuerySolution hash, keep the
    // trial tree as the displayed one, and remap the clone's estimates onto it at serialization
    // time. The duplicates themselves stay in the shared explain data untouched.
    //
    // Hash matching is sound here because, within one planning invocation, QuerySolution::hash()
    // - the plan shape, the index identities, and the tagged match expression (which predicates
    // the enumerator assigned to which index) - uniquely identifies an enumerated candidate;
    // index bounds are deliberately excluded (see the hash() overrides in query_solution.h) but
    // they derive from the tagging, so equal-hash candidates of one query are the same plan. The
    // mixed ranking path already stakes plan *selection* on exactly this matching
    // (MultiPlanStage::abandonTrialsExceptHashes), and the estimate remapping below additionally
    // tasserts the matched trees are structurally identical.
    std::vector<bool> consumed(candidates.size(), false);
    auto findMatchingClone = [&](boost::optional<size_t> hash) -> NormalizedPlanInfo* {
        if (!hash) {
            return nullptr;
        }
        // Scan the whole list rather than stopping at the first match: a second never-ran
        // duplicate with the same hash, or a duplicate consumed by an earlier call, would break
        // the hash-uniqueness invariant above, and returning the first (or no) match would
        // silently hide that.
        NormalizedPlanInfo* match = nullptr;
        for (size_t i = 0; i < candidates.size(); ++i) {
            if (!candidates[i].ranTrial && candidates[i].solutionRoot &&
                candidates[i].solutionHash == hash) {
                tassert(13052908,
                        "solution hash matched more than one never-ran duplicate plan",
                        !match);
                tassert(13052909,
                        "never-ran duplicate plan matched by two displayed plans",
                        !consumed[i]);
                consumed[i] = true;
                match = &candidates[i];
            }
        }
        return match;
    };
    if (winner.solutionRoot && !_explainData.estimates.contains(winner.solutionRoot)) {
        // The winner's own QSNs carry no estimates (their remapping is the ranking strategies'
        // job on the CBR-win path); a never-ran duplicate of the winner supplies them.
        if (auto* clone = findMatchingClone(winner.solutionHash)) {
            winner.estimateSourceRoot = clone->solutionRoot;
        }
    }
    for (auto& candidate : candidates) {
        // The merge always pairs two representations of the same logical plan with fixed,
        // asymmetric roles:
        // - Keeper — the trial tree (ranTrial == true): the multi-planner's tree for that
        //   candidate, carrying trial counters. Its QSNs carry no CBR estimates, because CBR
        //   re-enumerates internally and keyed its estimates to its own QSN clones.
        //   This is the tree V3 displays.
        // - Donor — the never-ran clone (ranTrial == false): CBR's costed duplicate of the same
        //   plan. Its QSNs carry the estimates, but its stage tree was built after the fact for
        //   display only and has no meaningful counters. It gets absorbed: its estimates are
        //   remapped onto the keeper's tree (estimateSourceRoot).
        if (!candidate.ranTrial || !candidate.solutionRoot) {
            continue;
        }
        if (auto* clone = findMatchingClone(candidate.solutionHash)) {
            candidate.estimateSourceRoot = clone->solutionRoot;
            if (!candidate.cost) {
                candidate.cost = clone->cost;
            }
        }
    }
    {
        std::vector<NormalizedPlanInfo> unconsumed;
        unconsumed.reserve(candidates.size());
        for (size_t i = 0; i < candidates.size(); ++i) {
            if (!consumed[i]) {
                unconsumed.push_back(std::move(candidates[i]));
            }
        }
        candidates = std::move(unconsumed);
    }

    // All ordering decisions live in this one function.
    orderV3PlanCandidates(decidingPlanRanker, candidates);

    // Serialize: winner first, then the ordered candidates.
    std::vector<ExplainPlanEntry> entries;
    entries.push_back(makeV3PlanEntry(winner, policy, _explainData, _cachedPlanHash));
    for (auto&& candidate : candidates) {
        entries.push_back(makeV3PlanEntry(candidate, policy, _explainData, _cachedPlanHash));
    }

    return entries;
}

PlanStage* getStageByType(PlanStage* root, StageType type) {
    tassert(3420010, "Can't find a stage in a NULL plan root", root != nullptr);
    if (root->stageType() == type) {
        return root;
    }

    for (const auto& child : root->getChildren()) {
        PlanStage* result = getStageByType(child.get(), type);
        if (result) {
            return result;
        }
    }

    return nullptr;
}

std::vector<PlanExplainer::PlanStatsDetails> getCachedPlanStats(
    const plan_cache_debug_info::DebugInfo& debugInfo, ExplainOptions::Verbosity verbosity) {
    const ExplainPolicy explainPolicy = explainPolicyFor(verbosity);
    const auto& decision = *debugInfo.decision;
    std::vector<PlanExplainer::PlanStatsDetails> res;
    auto winningPlanIdx = getWinningPlanIdx(nullptr);

    for (auto&& stats : decision.stats.candidatePlanStats) {
        BSONObjBuilder bob;
        statsToBSON({}, {}, *stats, explainPolicy, winningPlanIdx, &bob, &bob);
        res.push_back({bob.obj(),
                       {explainPolicy.hasExecStats(),
                        collectExecutionStatsSummary(stats.get(), winningPlanIdx)}});
    }
    return res;
}
}  // namespace mongo
