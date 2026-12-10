// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/stage_builder/sbe/sbe_stage_lowering.h"

#include "mongo/db/exec/sbe/stages/agg_accumulator.h"
#include "mongo/db/exec/sbe/stages/agg_project.h"
#include "mongo/db/exec/sbe/stages/and_hash.h"
#include "mongo/db/exec/sbe/stages/batched_simple_ix_scan.h"
#include "mongo/db/exec/sbe/stages/block_hashagg.h"
#include "mongo/db/exec/sbe/stages/block_to_row.h"
#include "mongo/db/exec/sbe/stages/branch.h"
#include "mongo/db/exec/sbe/stages/co_scan.h"
#include "mongo/db/exec/sbe/stages/compact_hash_agg.h"
#include "mongo/db/exec/sbe/stages/exchange_gather.h"
#include "mongo/db/exec/sbe/stages/extract_field_paths.h"
#include "mongo/db/exec/sbe/stages/fetch.h"
#include "mongo/db/exec/sbe/stages/filter.h"
#include "mongo/db/exec/sbe/stages/generic_scan.h"
#include "mongo/db/exec/sbe/stages/hash_agg.h"
#include "mongo/db/exec/sbe/stages/hash_agg_accumulator.h"
#include "mongo/db/exec/sbe/stages/hash_join.h"
#include "mongo/db/exec/sbe/stages/hash_lookup.h"
#include "mongo/db/exec/sbe/stages/hash_lookup_unwind.h"
#include "mongo/db/exec/sbe/stages/ix_scan.h"
#include "mongo/db/exec/sbe/stages/limit_skip.h"
#include "mongo/db/exec/sbe/stages/merge_join.h"
#include "mongo/db/exec/sbe/stages/multi_range_clustered_scan_stage.h"
#include "mongo/db/exec/sbe/stages/project.h"
#include "mongo/db/exec/sbe/stages/sort.h"
#include "mongo/db/exec/sbe/stages/sorted_merge.h"
#include "mongo/db/exec/sbe/stages/streaming_agg.h"
#include "mongo/db/exec/sbe/stages/ts_bucket_to_cell_block.h"
#include "mongo/db/exec/sbe/stages/union.h"
#include "mongo/db/exec/sbe/stages/unique.h"
#include "mongo/db/exec/sbe/stages/unordered_fetch.h"
#include "mongo/db/exec/sbe/stages/unwind.h"
#include "mongo/db/exec/sbe/stages/virtual_scan.h"
#include "mongo/db/query/query_knobs/query_knob_configuration.h"
#include "mongo/db/query/stage_builder/sbe/builder_data.h"
#include "mongo/util/overloaded_visitor.h"
#include "mongo/util/string_listset.h"

#include <algorithm>
#include <concepts>
#include <memory>
#include <utility>
#include <variant>

namespace mongo::stage_builder {
namespace {

/**
 * Lowerer consumes a blueprint subtree bottom-up and produces a concrete sbe::PlanStage tree by
 * calling makeS<T>() for each node. Each node is moved out of the vector as it is lowered.
 */
struct Lowerer {
    SbBlueprint& _blueprint;
    StageBuilderState& _state;
    const VariableTypes* _varTypes = nullptr;

    // ----------------------------------------------------------------
    // Recursive entry point: lower the subtree rooted at 'idx'. The node is replaced by
    // SbBlueprintLowered in the blueprint.
    // ----------------------------------------------------------------
    std::unique_ptr<sbe::PlanStage> lower(SbBlueprintNodeIdx idx) {
        auto node = _blueprint.takeForLowering(idx);
        return std::visit(
            [&](auto&& n) -> std::unique_ptr<sbe::PlanStage> { return (*this)(std::move(n)); },
            std::move(node));
    }

    // ----------------------------------------------------------------
    // Expression helpers
    // ----------------------------------------------------------------
    std::unique_ptr<sbe::EExpression> le(SbExpr& e) {
        return e.lower(_state, _varTypes);
    }

    std::vector<std::unique_ptr<sbe::HashAggAccumulator>> lowerHashAggAccumulators(
        std::vector<SbBlueprintHashAggAccumulator>& accumulators,
        boost::optional<sbe::value::SlotId> collatorSlot) {
        const auto& knobConfig = _state.expCtx->getQueryKnobConfiguration();

        std::vector<std::unique_ptr<sbe::HashAggAccumulator>> loweredAccumulators;
        loweredAccumulators.reserve(accumulators.size());

        for (auto& acc : accumulators) {
            auto lowered = std::visit(
                OverloadedVisitor{
                    [&](SbHashAggCompiledAccumulator& impl)
                        -> std::unique_ptr<sbe::HashAggAccumulator> {
                        return std::make_unique<sbe::CompiledHashAggAccumulator>(acc.outSlot,
                                                                                 acc.spillSlot,
                                                                                 le(impl.agg),
                                                                                 le(impl.merge),
                                                                                 le(impl.init));
                    },
                    [&](SbHashAggSinglePurposeScalarAccumulator<sbe::AddToSetHashAggAccumulator>&
                            impl) -> std::unique_ptr<sbe::HashAggAccumulator> {
                        return std::make_unique<sbe::AddToSetHashAggAccumulator>(
                            acc.outSlot,
                            acc.spillSlot,
                            le(impl.transform),
                            collatorSlot,
                            knobConfig.getMaxAddToSetBytes());
                    },
                    [&](SbHashAggSinglePurposeScalarAccumulator<sbe::SetUnionHashAggAccumulator>&
                            impl) -> std::unique_ptr<sbe::HashAggAccumulator> {
                        return std::make_unique<sbe::SetUnionHashAggAccumulator>(
                            acc.outSlot,
                            acc.spillSlot,
                            le(impl.transform),
                            collatorSlot,
                            knobConfig.getMaxSetUnionBytes());
                    },
                    [&](SbHashAggSinglePurposeScalarAccumulator<sbe::PushHashAggAccumulator>& impl)
                        -> std::unique_ptr<sbe::HashAggAccumulator> {
                        return std::make_unique<sbe::PushHashAggAccumulator>(
                            acc.outSlot,
                            acc.spillSlot,
                            le(impl.transform),
                            collatorSlot,
                            knobConfig.getMaxPushBytes());
                    },
                    [&]<std::derived_from<sbe::HashAggAccumulator> Impl>(
                        SbHashAggSinglePurposeScalarAccumulator<Impl>& impl)
                        -> std::unique_ptr<sbe::HashAggAccumulator> {
                        return std::make_unique<Impl>(
                            acc.outSlot, acc.spillSlot, le(impl.transform), collatorSlot);
                    },
                    [](auto&) -> std::unique_ptr<sbe::HashAggAccumulator> {
                        MONGO_UNREACHABLE_TASSERT(13901601);
                    },
                    [&]<class Impl>(SbHashAggMinMaxNAccumulator<Impl>& impl)
                        -> std::unique_ptr<sbe::HashAggAccumulator> {
                        return std::make_unique<Impl>(acc.outSlot,
                                                      acc.spillSlot,
                                                      le(impl.transform),
                                                      collatorSlot,
                                                      le(impl.maxSizeExpr),
                                                      impl.memLimit);
                    }},
                acc.implementation);

            loweredAccumulators.push_back(std::move(lowered));
        }

        return loweredAccumulators;
    }

    std::vector<std::unique_ptr<sbe::AggAccumulator>> lowerAccumulators(
        std::vector<SbBlueprintHashAggAccumulator>& accumulators,
        boost::optional<sbe::value::SlotId> collatorSlot) {
        const auto& knobConfig = _state.expCtx->getQueryKnobConfiguration();
        std::vector<std::unique_ptr<sbe::AggAccumulator>> loweredAccumulators;
        loweredAccumulators.reserve(accumulators.size());
        for (auto& acc : accumulators) {
            loweredAccumulators.push_back(std::visit(
                OverloadedVisitor{
                    [&](SbHashAggSinglePurposeScalarAccumulator<sbe::CompactPushHashAggAccumulator>&
                            impl) -> std::unique_ptr<sbe::AggAccumulator> {
                        return std::make_unique<sbe::CompactPushHashAggAccumulator>(
                            acc.outSlot, le(impl.transform), knobConfig.getMaxPushBytes());
                    },
                    [&]<std::derived_from<sbe::AggAccumulator> Impl>(
                        SbHashAggSinglePurposeScalarAccumulator<Impl>& impl)
                        -> std::unique_ptr<sbe::AggAccumulator> {
                        if constexpr (std::constructible_from<Impl, sbe::value::SlotId>) {
                            return std::make_unique<Impl>(acc.outSlot);
                        } else if constexpr (std::constructible_from<
                                                 Impl,
                                                 sbe::value::SlotId,
                                                 std::unique_ptr<sbe::EExpression>,
                                                 boost::optional<sbe::value::SlotId>>) {
                            return std::make_unique<Impl>(
                                acc.outSlot, le(impl.transform), collatorSlot);
                        } else {
                            return std::make_unique<Impl>(acc.outSlot, le(impl.transform));
                        }
                    },
                    [](auto&) -> std::unique_ptr<sbe::AggAccumulator> {
                        MONGO_UNREACHABLE_TASSERT(13901600);
                    }},
                acc.implementation));
        }
        return loweredAccumulators;
    }

    sbe::SlotExprPairVector lowerSlotExprPair(SbExprSlotVector& esv,
                                              const VariableTypes* varTypes) {
        sbe::SlotExprPairVector result;
        result.reserve(esv.size());
        for (auto& [expr, slot] : esv) {
            result.emplace_back(slot.getId(), expr.lower(_state, varTypes));
        }
        return result;
    }

    static std::vector<sbe::value::SortDirection> toStdVector(const SbSortDirectionVector& dirs) {
        return {dirs.begin(), dirs.end()};
    }

    static boost::optional<sbe::value::SlotId> lowerSlotId(const boost::optional<SbSlot>& s) {
        return s ? boost::make_optional(s->getId()) : boost::none;
    }

    // ----------------------------------------------------------------
    // Leaf nodes
    // ----------------------------------------------------------------

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintLowered) {
        MONGO_UNREACHABLE_TASSERT(13833637);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintCoScan node) {
        return sbe::makeS<sbe::CoScanStage>(node.nodeId, nullptr, true, node.numRows);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintVirtualScan node) {
        return sbe::makeS<sbe::VirtualScanStage>(
            node.nodeId, node.outSlot, sbe::value::TagValueMaybeOwned(std::move(node.input)));
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintScan node) {
        if (node.info->scanBounds.minRecordIdSlot || node.info->scanBounds.maxRecordIdSlot) {
            return sbe::makeS<sbe::ScanStage>(
                node.info->collectionUuid,
                std::move(node.info->dbName),
                node.info->recordSlot,
                node.info->recordIdSlot,
                lowerSlotId(node.info->indexInfoSlots.snapshotIdSlot),
                lowerSlotId(node.info->indexInfoSlots.indexIdentSlot),
                lowerSlotId(node.info->indexInfoSlots.indexKeySlot),
                lowerSlotId(node.info->indexInfoSlots.indexKeyPatternSlot),
                std::move(node.info->scanFieldNames),
                std::move(node.info->scanFieldSlots),
                lowerSlotId(node.info->scanBounds.minRecordIdSlot),
                lowerSlotId(node.info->scanBounds.maxRecordIdSlot),
                node.info->forward,
                _state.yieldPolicy,
                node.nodeId,
                std::move(node.info->scanOpenCallback),
                /*participateInTrialRunTracking=*/true,
                node.info->scanBounds.includeScanStartRecordId,
                node.info->scanBounds.includeScanEndRecordId);
        }

        return sbe::makeS<sbe::GenericScanStage>(
            node.info->collectionUuid,
            std::move(node.info->dbName),
            node.info->recordSlot,
            node.info->recordIdSlot,
            lowerSlotId(node.info->indexInfoSlots.snapshotIdSlot),
            lowerSlotId(node.info->indexInfoSlots.indexIdentSlot),
            lowerSlotId(node.info->indexInfoSlots.indexKeySlot),
            lowerSlotId(node.info->indexInfoSlots.indexKeyPatternSlot),
            std::move(node.info->scanFieldNames),
            std::move(node.info->scanFieldSlots),
            node.info->forward,
            _state.yieldPolicy,
            node.nodeId,
            std::move(node.info->scanOpenCallback),
            /*participateInTrialRunTracking=*/true,
            node.info->maxBatchSize);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintMultiRangeScan node) {
        return sbe::makeS<sbe::MultiRangeClusteredScanStage>(
            node.info->collectionUuid,
            std::move(node.info->dbName),
            node.info->recordSlot,
            node.info->recordIdSlot,
            lowerSlotId(node.info->indexInfoSlots.snapshotIdSlot),
            lowerSlotId(node.info->indexInfoSlots.indexIdentSlot),
            lowerSlotId(node.info->indexInfoSlots.indexKeySlot),
            lowerSlotId(node.info->indexInfoSlots.indexKeyPatternSlot),
            std::move(node.info->scanFieldNames),
            std::move(node.info->scanFieldSlots),
            std::move(node.info->scanBounds),
            node.info->forward,
            _state.yieldPolicy,
            node.nodeId,
            std::move(node.info->scanOpenCallback),
            /*participateInTrialRunTracking=*/true);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintSimpleIndexScan node) {
        return sbe::makeS<sbe::SimpleIndexScanStage>(
            std::move(node.info->collectionUuid),
            std::move(node.info->dbName),
            node.info->indexName,
            node.info->forward,
            lowerSlotId(node.info->indexInfoSlots.indexKeySlot),
            node.info->recordIdSlot,
            lowerSlotId(node.info->indexInfoSlots.snapshotIdSlot),
            lowerSlotId(node.info->indexInfoSlots.indexIdentSlot),
            std::move(node.info->indexKeysToInclude),
            std::move(node.info->indexKeySlots),
            le(node.info->lowKeyExpr),
            le(node.info->highKeyExpr),
            _state.yieldPolicy,
            node.nodeId);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintGenericIndexScan node) {
        const int direction = node.info->forward ? 1 : -1;
        sbe::GenericIndexScanStageParams params{le(node.info->boundsExpr),
                                                node.info->keyPattern,
                                                direction,
                                                node.info->version,
                                                node.info->ordering};

        return sbe::makeS<sbe::GenericIndexScanStage>(
            std::move(node.info->collectionUuid),
            std::move(node.info->dbName),
            node.info->indexName,
            std::move(params),
            lowerSlotId(node.info->indexInfoSlots.indexKeySlot),
            node.info->recordIdSlot,
            lowerSlotId(node.info->indexInfoSlots.snapshotIdSlot),
            lowerSlotId(node.info->indexInfoSlots.indexIdentSlot),
            std::move(node.info->indexKeysToInclude),
            std::move(node.info->indexKeySlots),
            _state.yieldPolicy,
            node.nodeId);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintBatchedIndexScan node) {
        // The batched index scan operator currently supports only forward cursors.
        tassert(13780800, "Batched index scans only support forward cursors", node.info->forward);
        return sbe::makeS<sbe::BatchedSimpleIndexScanStage>(
            std::move(node.info->collectionUuid),
            std::move(node.info->dbName),
            node.info->indexName,
            node.maxIndexKeyBatchCount,
            node.info->recordIdSlot,
            lowerSlotId(node.info->indexInfoSlots.snapshotIdSlot),
            lowerSlotId(node.info->indexInfoSlots.indexIdentSlot),
            le(node.info->lowKeyExpr),
            le(node.info->highKeyExpr),
            _state.yieldPolicy,
            node.nodeId);
    }

    // ----------------------------------------------------------------
    // Unary stages
    // ----------------------------------------------------------------

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintFilter node) {
        auto child = lower(node.child);
        auto cond = le(node.condition);
        switch (node.filterType) {
            case SbBlueprintFilter::FilterType::kStandard:
                return sbe::makeS<sbe::FilterStage<false>>(
                    std::move(child), std::move(cond), node.nodeId);
            case SbBlueprintFilter::FilterType::kConst:
                return sbe::makeS<sbe::FilterStage<true>>(
                    std::move(child), std::move(cond), node.nodeId);
            case SbBlueprintFilter::FilterType::kEofOnFirstFalse:
                return sbe::makeS<sbe::FilterStage<false, true>>(
                    std::move(child), std::move(cond), node.nodeId);
        }
        MONGO_UNREACHABLE_TASSERT(13833638);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintProject node) {
        auto child = lower(node.child);
        return sbe::makeS<sbe::ProjectStage>(std::move(child),
                                             lowerSlotExprPair(node.projects, _varTypes),
                                             node.nodeId,
                                             node.binding);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintLimitSkip node) {
        auto child = lower(node.child);
        return sbe::makeS<sbe::LimitSkipStage>(
            std::move(child), le(node.limitExpr), le(node.skipExpr), node.nodeId);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintSort node) {
        auto child = lower(node.child);
        return sbe::makeS<sbe::SortStage>(std::move(child),
                                          std::move(node.orderBy),
                                          toStdVector(node.dirs),
                                          std::move(node.forwardedSlots),
                                          le(node.limitExpr),
                                          node.memoryLimit,
                                          _state.allowDiskUse,
                                          _state.yieldPolicy,
                                          node.nodeId);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintExchangeGather node) {
        auto child = lower(node.child);
        return sbe::makeS<sbe::ExchangeGather>(
            std::move(child), std::move(node.inputVals), node.dop, _state.yieldPolicy, node.nodeId);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintUnique node) {
        auto child = lower(node.child);
        return sbe::makeS<sbe::UniqueStage>(std::move(child), std::move(node.keys), node.nodeId);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintUniqueRoaring node) {
        auto child = lower(node.child);
        return sbe::makeS<sbe::UniqueRoaringStage>(std::move(child), node.key, node.nodeId);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintUnwind node) {
        auto child = lower(node.child);
        return sbe::makeS<sbe::UnwindStage>(std::move(child),
                                            node.inSlot,
                                            node.outSlot,
                                            node.idxSlot,
                                            node.preserveNullAndEmptyArrays,
                                            node.nodeId);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintHashAgg node) {
        auto child = lower(node.child);

        if (node.compact) {
            auto compactAccumulators = lowerAccumulators(node.accumulators, node.collatorSlot);

            return sbe::makeS<sbe::CompactHashAggStage>(std::move(child),
                                                        std::move(node.groupBySlots),
                                                        std::move(node.groupByOutSlots),
                                                        std::move(compactAccumulators),
                                                        node.collatorSlot,
                                                        _state.yieldPolicy,
                                                        node.nodeId);
        }

        auto loweredAccumulators = lowerHashAggAccumulators(node.accumulators, node.collatorSlot);

        return sbe::makeS<sbe::HashAggStage>(std::move(child),
                                             std::move(node.groupBySlots),
                                             std::move(node.groupByOutSlots),
                                             std::move(loweredAccumulators),
                                             true /* optimized close */,
                                             node.collatorSlot,
                                             _state.allowDiskUse,
                                             _state.yieldPolicy,
                                             node.nodeId,
                                             /*participateInTrialRunTracking=*/true,
                                             node.forceIncreasedSpilling);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintStreamingAgg node) {
        auto child = lower(node.child);

        auto loweredAccumulators = lowerAccumulators(node.accumulators, node.collatorSlot);

        return sbe::makeS<sbe::StreamingAggStage>(std::move(child),
                                                  std::move(node.groupBySlots),
                                                  std::move(node.groupByOutSlots),
                                                  std::move(node.clusterKeySlots),
                                                  node.collatorSlot,
                                                  std::move(loweredAccumulators),
                                                  node.nodeId);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintBlockHashAgg node) {
        auto child = lower(node.info->child);

        sbe::BlockAggExprTupleVector aggs;
        aggs.reserve(node.info->aggs.size());
        for (auto& [outSlot, sbExpr] : node.info->aggs) {
            std::unique_ptr<sbe::EExpression> init, blockAgg, agg;
            if (sbExpr.init) {
                init = le(sbExpr.init);
            }
            if (sbExpr.blockAgg) {
                blockAgg = le(sbExpr.blockAgg);
            }
            agg = le(sbExpr.agg);

            aggs.emplace_back(
                outSlot,
                sbe::BlockAggExprTuple{std::move(init), std::move(blockAgg), std::move(agg)});
        }

        // The merging expressions are lowered without type information.
        auto mergingExprs = lowerSlotExprPair(node.info->mergingExprs, nullptr);

        return sbe::makeS<sbe::BlockHashAggStage>(std::move(child),
                                                  std::move(node.info->groupBySlots),
                                                  std::move(node.info->groupByOutSlots),
                                                  node.info->selectivityBitmapSlot,
                                                  node.info->selectivityBitmapOutSlot,
                                                  std::move(node.info->blockAccArgSlots),
                                                  std::move(node.info->accumulatorDataSlots),
                                                  node.info->bitmapInternalSlot,
                                                  std::move(aggs),
                                                  _state.allowDiskUse,
                                                  std::move(mergingExprs),
                                                  _state.yieldPolicy,
                                                  node.nodeId,
                                                  /*participateInTrialRunTracking=*/true,
                                                  node.info->forceIncreasedSpilling);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintAggProject node) {
        auto child = lower(node.child);

        sbe::AggExprVector aggExprsVec;
        aggExprsVec.reserve(node.aggs.size());
        for (auto& [outSlot, sbExpr] : node.aggs) {
            auto exprPair = sbe::AggExprPair{le(sbExpr.init), le(sbExpr.agg)};
            aggExprsVec.emplace_back(outSlot, std::move(exprPair));
        }

        return sbe::makeS<sbe::AggProjectStage>(
            std::move(child), std::move(aggExprsVec), node.nodeId);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintBlockToRow node) {
        auto child = lower(node.child);
        return sbe::makeS<sbe::BlockToRowStage>(std::move(child),
                                                std::move(node.blockSlots),
                                                std::move(node.outputSlots),
                                                node.bitmapSlot,
                                                node.nodeId,
                                                _state.yieldPolicy);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintTsBucketToCellBlock node) {
        auto child = lower(node.info->child);

        // Combine topLevel and traverse path requests and slots.
        std::vector<sbe::value::PathRequest> allReqs = std::move(node.info->topLevelReqs);
        allReqs.insert(
            allReqs.end(), node.info->traverseReqs.begin(), node.info->traverseReqs.end());

        sbe::value::SlotVector allCellSlots = std::move(node.info->topLevelSlots);
        allCellSlots.insert(
            allCellSlots.end(), node.info->traverseSlots.begin(), node.info->traverseSlots.end());

        return sbe::makeS<sbe::TsBucketToCellBlockStage>(std::move(child),
                                                         node.info->bucketSlot,
                                                         std::move(allReqs),
                                                         std::move(allCellSlots),
                                                         boost::none,  // metaSlot
                                                         node.info->bitmapSlot,
                                                         node.info->timeField,
                                                         node.nodeId);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintFetch node) {
        auto child = lower(node.info->child);

        auto stageState = std::make_shared<sbe::FetchStageState>(
            node.info->seekSlot,
            lowerSlotId(node.info->indexInfoSlots.snapshotIdSlot),
            lowerSlotId(node.info->indexInfoSlots.indexIdentSlot),
            lowerSlotId(node.info->indexInfoSlots.indexKeySlot),
            lowerSlotId(node.info->indexInfoSlots.indexKeyPatternSlot),
            node.info->recordSlot,
            node.info->recordIdSlot,
            StringListSet(node.info->scanFieldNames),
            std::move(node.info->scanFieldSlots));

        return sbe::makeS<sbe::FetchStage>(std::move(child),
                                           std::move(node.info->collectionUuid),
                                           std::move(node.info->dbName),
                                           std::move(stageState),
                                           _state.yieldPolicy,
                                           node.nodeId,
                                           /*participateInTrialRunTracking=*/true);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintBatchedFetch node) {
        auto child = lower(node.info->child);
        return sbe::makeS<sbe::UnorderedFetchStage>(
            std::move(child),
            std::move(node.info->collectionUuid),
            std::move(node.info->dbName),
            node.info->seekSlot,
            node.info->recordSlot,
            node.info->recordIdSlot,
            lowerSlotId(node.info->indexInfoSlots.snapshotIdSlot),
            boost::none,  // TODO: SERVER-140298 populate this slot
            std::move(node.info->scanFieldNames),
            std::move(node.info->scanFieldSlots),
            node.maxRecordIdBatchCount,
            _state.yieldPolicy,
            node.nodeId);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintExtractFieldPaths node) {
        auto child = lower(node.child);
        return sbe::makeS<sbe::ExtractFieldPathsStage>(
            std::move(child), std::move(node.inputs), std::move(node.outputs), node.nodeId);
    }

    // ----------------------------------------------------------------
    // Binary and n-ary stages
    // ----------------------------------------------------------------

    sbe::PlanStage::Vector lowerChildren(const SbBlueprintChildVector& children) {
        sbe::PlanStage::Vector stages;
        stages.reserve(children.size());
        for (auto child : children) {
            stages.push_back(lower(child));
        }
        return stages;
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintUnion node) {
        return sbe::makeS<sbe::UnionStage>(lowerChildren(node.children),
                                           std::move(node.inputSlots),
                                           std::move(node.outputSlots),
                                           node.nodeId);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintSortedMerge node) {
        return sbe::makeS<sbe::SortedMergeStage>(lowerChildren(node.info->children),
                                                 std::move(node.info->inputKeys),
                                                 toStdVector(node.info->dirs),
                                                 std::move(node.info->inputVals),
                                                 std::move(node.info->outputVals),
                                                 node.nodeId);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintBranch node) {
        auto thenStage = lower(node.thenChild);
        auto elseStage = lower(node.elseChild);
        return sbe::makeS<sbe::BranchStage>(std::move(thenStage),
                                            std::move(elseStage),
                                            le(node.conditionExpr),
                                            std::move(node.thenSlots),
                                            std::move(node.elseSlots),
                                            std::move(node.outputSlots),
                                            node.nodeId);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintLoopJoin node) {
        auto outer = lower(node.outer);
        auto inner = lower(node.inner);
        if (node.innerTrialRunTracking == InnerTrialRunTracking::kExclude) {
            inner->disableTrialRunTracking();
        }
        return sbe::makeS<sbe::LoopJoinStage>(std::move(outer),
                                              std::move(inner),
                                              std::move(node.outerProjects),
                                              std::move(node.outerCorrelated),
                                              std::move(node.innerProjects),
                                              std::move(node.innerProjectOutputs),
                                              le(node.predicate),
                                              node.joinType,
                                              node.nodeId,
                                              true /* participateInTrialRunTracking */,
                                              node.intermediateTracking);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintHashJoin node) {
        auto outer = lower(node.info->outer);
        auto inner = lower(node.info->inner);
        return sbe::makeS<sbe::HashJoinStage>(std::move(outer),
                                              std::move(inner),
                                              std::move(node.info->outerCondSlots),
                                              std::move(node.info->outerProjectSlots),
                                              std::move(node.info->innerCondSlots),
                                              std::move(node.info->innerProjectSlots),
                                              node.info->collatorSlot,
                                              _state.allowDiskUse,
                                              _state.yieldPolicy,
                                              node.nodeId,
                                              node.info->estimatedBuildCardinality,
                                              true /* participateInTrialRunTracking */,
                                              node.info->intermediateTracking);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintMergeJoin node) {
        auto outer = lower(node.info->outer);
        auto inner = lower(node.info->inner);
        return sbe::makeS<sbe::MergeJoinStage>(std::move(outer),
                                               std::move(inner),
                                               std::move(node.info->outerKeySlots),
                                               std::move(node.info->outerProjectSlots),
                                               std::move(node.info->innerKeySlots),
                                               std::move(node.info->innerProjectSlots),
                                               std::move(node.info->keyOutputs),
                                               std::move(node.info->outerProjectOutputs),
                                               std::move(node.info->innerProjectOutputs),
                                               toStdVector(node.info->dirs),
                                               node.nodeId);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintAndHash node) {
        auto outer = lower(node.info->outer);
        auto inner = lower(node.info->inner);
        return sbe::makeS<sbe::AndHashStage>(std::move(outer),
                                             std::move(inner),
                                             std::move(node.info->outerCondSlots),
                                             std::move(node.info->outerProjectSlots),
                                             std::move(node.info->innerCondSlots),
                                             std::move(node.info->innerProjectSlots),
                                             node.info->collatorSlot,
                                             _state.yieldPolicy,
                                             node.nodeId);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintHashLookup node) {
        auto localStage = lower(node.localStage);
        auto foreignStage = lower(node.foreignStage);
        // The foreign side's reads must not influence trial runs of the local side.
        foreignStage->disableTrialRunTracking();

        sbe::SlotExprPair agg{node.outSlot, le(node.aggExpr)};

        return sbe::makeS<sbe::HashLookupStage>(std::move(localStage),
                                                std::move(foreignStage),
                                                node.localKeySlot,
                                                node.foreignKeySlot,
                                                node.foreignRecordSlot,
                                                std::move(agg),
                                                node.collatorSlot,
                                                node.nodeId);
    }

    std::unique_ptr<sbe::PlanStage> operator()(SbBlueprintHashLookupUnwind node) {
        auto localStage = lower(node.localStage);
        auto foreignStage = lower(node.foreignStage);
        // The foreign side's reads must not influence trial runs of the local side.
        foreignStage->disableTrialRunTracking();

        return sbe::makeS<sbe::HashLookupUnwindStage>(std::move(localStage),
                                                      std::move(foreignStage),
                                                      node.localKeySlot,
                                                      node.foreignKeySlot,
                                                      node.foreignRecordSlot,
                                                      node.outSlot,
                                                      node.collatorSlot,
                                                      node.joinType,
                                                      node.indexSlot,
                                                      node.nodeId);
    }
};

}  // namespace

std::unique_ptr<sbe::PlanStage> lowerSbeBlueprint(SbBlueprint& blueprint,
                                                  SbBlueprintNodeIdx root,
                                                  StageBuilderState& state,
                                                  const VariableTypes* varTypes) {
    Lowerer lowerer{blueprint, state, varTypes};
    auto stage = lowerer.lower(root);
    blueprint.assertAddedNodesLowered();
    return stage;
}

}  // namespace mongo::stage_builder
