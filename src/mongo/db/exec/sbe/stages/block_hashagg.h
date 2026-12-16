// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/exec/sbe/expressions/expression.h"
#include "mongo/db/exec/sbe/stages/hashagg_base.h"
#include "mongo/db/exec/sbe/stages/stages.h"
#include "mongo/db/exec/sbe/values/block_interface.h"
#include "mongo/db/exec/sbe/values/slot.h"
#include "mongo/db/exec/sbe/vm/vm.h"
#include "mongo/db/query/plan_yield_policy_sbe.h"
#include "mongo/util/modules.h"

#include <tuple>

namespace mongo {
namespace sbe {

/**
 * Block equivalent of the HashAgg stage. Only supports algebraic accumulators (median for example
 * is not supported).
 *
 * The group-by keys are visible above the stage through 'groupSlotOutIds', parallel to
 * 'groupSlotIds', as blocks of the stored group keys. The stage's output bitset, which selects
 * every output row, is visible through 'blockBitsetOutSlotId'.
 *
 * Debug string representation:
 * block_group bitset [bitmapOutSlotId = bitmapInSlotId] [<groupby slot>]
 *     [groupbyOut_1 = groupby_1, ..., groupbyOut_k = groupby_k]
 *     [slot_1 = block_expr_1, ..., slot_n = block_expr_n]
 *     [slot_1 = row_expr_1, ..., slot_n = row_expr_n] [_rowAccSlotId]
 *     childStage
 */
class BlockHashAggStage final : public HashAggBaseStage<BlockHashAggStage> {
    friend class HashAggBaseStage<BlockHashAggStage>;
    friend class BlockHashAggStageTest;

public:
    BlockHashAggStage(std::unique_ptr<PlanStage> input,
                      value::SlotVector groupSlotIds,
                      value::SlotVector groupSlotOutIds,
                      value::SlotId blockBitsetInSlotId,
                      value::SlotId blockBitsetOutSlotId,
                      value::SlotVector blockDataInSlotIds,
                      value::SlotVector accumulatorDataSlotIds,
                      value::SlotId accumulatorBitsetSlotId,
                      BlockAggExprTupleVector aggs,
                      bool allowDiskUse,
                      SlotExprPairVector mergingExprs,
                      PlanYieldPolicySBE* yieldPolicy,
                      PlanNodeId planNodeId,
                      bool participateInTrialRunTracking = true,
                      bool forceIncreasedSpilling = false);

    std::unique_ptr<PlanStage> clone() const final;

    void prepare(CompileCtx& ctx) final;
    value::SlotAccessor* getAccessor(CompileCtx& ctx, value::SlotId slot) final;
    void open(bool reOpen) final;
    PlanState getNext() final;
    void close() final;

    std::unique_ptr<PlanStageStats> getStats(bool includeDebugInfo) const final;
    const SpecificStats* getSpecificStats() const final;
    BlockHashAggStats* getHashAggStats();
    void doDebugPrint(std::vector<DebugPrinter::Block>& ret,
                      DebugPrintInfo& debugPrintInfo) const final;
    size_t estimateCompileTimeSize() const final;

    void doSaveState() override {
        HashAggBaseStage<BlockHashAggStage>::doSaveState();
        // We don't need to store this across yields, as we resize it each time.
        _compoundKeys.clear();
    }

    /*
     * TODO SERVER-85731 tune this parameter.
     * The partition approach is essentially O(partition_size*block_size).
     * The elementwise approach is O(block_size).
     * So we could tune this with some constant, or make a possibly smarter decision based on the
     * ratio of block size to number of partitions. If the "num_partitions/block_size" is high, we
     * choose element-wise approach. If it's low, we choose the partition approach.
     */
    static const size_t kMaxNumPartitionsForTokenizedPath = 5;
    // TODO SERVER-85731: Determine what block size is optimal.
    static constexpr size_t kBlockOutSize = 128;

protected:
    // Set the in memory data iterator to the next record that should be returned.
    void setIteratorToNextRecord() {
        if (_htIt == _ht->end()) {
            _htIt = _ht->begin();
        } else {
            ++_htIt;
        }
    }

    // The stage has spilled to disk. Results will be returned from there.
    void switchToDisk() {
        tassert(9915600,
                "_recordStore should have been initialised before switching to reading from disk",
                _recordStore);

        // Establish a cursor, positioned at the beginning of the record store.
        _rsCursor = _recordStore->getCursor(_opCtx);

        // Callers will be obtaining the results from the spill table, so set the
        // 'SwitchAccessors' so that they refer to the rows recovered from the record store
        // under the hood.
        for (auto&& aggAccessor : _rowAggAccessors) {
            aggAccessor->setIndex(1);
        }
    }

private:
    friend class HashAggBaseStage<BlockHashAggStage>;

    boost::optional<TableType>& ht() {
        return _ht;
    }
    TableType::iterator& htIt() {
        return _htIt;
    }

    std::pair<int64_t, int64_t> spillImpl(SpillingStore* recordStore, PlanYieldPolicy* yieldPolicy);

    // The (full, unique) size of one hash table entry. 'unique' leaves out the values of the key
    // and the accumulator state that were charged at allocation, so they are not counted twice.
    std::tuple<int64_t, int64_t> estimatedEntrySizeFigures() const {
        const auto [keyFull, keyUnique] = _htIt->first.memUsageFigures();
        const auto [valFull, valUnique] = _htIt->second.memUsageFigures();
        return {static_cast<int64_t>(keyFull + valFull),
                static_cast<int64_t>(keyUnique + valUnique)};
    }

    /*
     * Given the groupby key, looks up the entry in our hash table and runs the block and row
     * accumulators. Assumes that our input slots to these accumulators are already setup.
     */
    void executeBlockLevelAccumulatorCode(const value::MaterializedRow& key);

    void executeRowLevelAccumulatorCode(
        const value::DeblockedTagVals& extractedBitmap,
        const std::vector<value::DeblockedTagVals>& extractedGbInputs,
        const std::vector<value::DeblockedTagVals>& extractedData);

    struct TokenizedKeys {
        std::vector<value::MaterializedRow> keys;
        std::vector<size_t> idxs;
    };

    /**
     * Given a 2d matrix of tokens, assigns a number to each row indicating which 'token', or
     * unique value it is.
     *
     * Returns a 1d-vector of the assigned numbers (one value per row). E.g.
     *
     * Input matrix:     Output vector:
     * ------------
     * 1    2    3 |      0
     * 1    2    4 |      1
     * 2    3    4 |      2
     * 1    2    4 |      1 // Second occurrence of row '1,2,4' which is assigned token ID 1.
     * 2    3    5 |      3
     * 2    3    4 |      2 // Second occurrence of row '2,3,4' which is assigned token ID 2.
     *
     * If it's discovered that there are more than kMaxNumPartitionsForTokenizedPath, returns
     * boost::none, and we fall back to row-by-row processing.
     */
    boost::optional<std::vector<size_t>> tokenizeTokenInfos(
        const std::vector<value::TokenizedBlock>& tokenInfos);

    boost::optional<BlockHashAggStage::TokenizedKeys> tryTokenizeGbs();

    /*
     * Finds the unique values in our input key blocks and processes them in together. For example
     * if half of the keys are 1 and the other half are 2, we can avoid many hash table lookups and
     * accumulator calls by processing the data with the same keys together. This is best if there
     * are only a few partitions.
     */
    void runAccumulatorsTokenized(const TokenizedKeys& tokenizedKeys,
                                  const value::DeblockedTagVals& inBitmap);

    /*
     * Runs the accumulators on each element of the inputs, one at a time. This is best if the
     * number of unique keys is high so the partitioning approach would be quadratic.
     */
    void runAccumulatorsElementWise(const value::DeblockedTagVals& extractedBitmap);

    // Returns false if we've run out of spilled keys, otherwise returns true.
    bool getNextSpilledHelper();
    PlanState getNextSpilled();

    /*
     * Populates the bitmap out-slot with a block of 'nElements' true values.
     */
    void populateBitmapSlot(size_t nElements);

    value::ValueBlock* makeMonoBlock(value::TypeTags tag, value::Value val);

    // Groupby key slots, and the slots that expose the keys above this stage.
    const value::SlotVector _groupSlots;
    const value::SlotVector _groupOutSlots;
    std::vector<value::SlotAccessor*> _idInAccessors;

    // Input and output slots for the bitset.
    // The input bitset indicates which rows are to be included in the group by.
    // The output bitset is all 1s, for use by additional block operations.
    const value::SlotId _blockBitsetInSlotId;
    const value::SlotId _blockBitsetOutSlotId;
    value::SlotAccessor* _blockBitsetInAccessor = nullptr;
    value::OwnedValueAccessor _blockBitsetOutAccessor;

    // Input slots for data, eventually passed to the accumulator data slots.
    value::SlotVector _blockDataInSlotIds;
    std::vector<value::SlotAccessor*> _blockDataInAccessors;

    // Slot for bitset used by block accumulators.
    const value::SlotId _accumulatorBitsetSlotId;
    value::OwnedValueAccessor _accumulatorBitsetAccessor;

    // Used as the input for row-level accumulators.
    const value::SlotVector _accumulatorDataSlotIds;
    std::vector<value::ViewOfValueAccessor> _accumulatorDataAccessors;
    value::SlotAccessorMap _accumulatorDataAccessorMap;

    /*
     * A map from SlotId to a pair of {blockAccumulator, rowAccumulator}. This SlotId is the
     * input the block accumulator reads from, and is also the output that the row accumulator
     * writes to.
     */
    BlockAggExprTupleVector _aggs;

    SlotExprPairVector _mergingExprs;

    BlockHashAggStats _specificStats;

    value::SlotAccessorMap _outAccessorsMap;

    std::vector<value::OwnedValueAccessor> _outIdBlockAccessors;
    std::vector<value::HeterogeneousBlock> _outIdBlocks;

    std::vector<value::OwnedValueAccessor> _outAggBlockAccessors;
    std::vector<value::HeterogeneousBlock> _outAggBlocks;

    // Code for block and row accumulators.
    std::vector<std::unique_ptr<vm::CodeFragment>> _initCodes;
    std::vector<std::unique_ptr<vm::CodeFragment>> _blockAggCodes;
    std::vector<std::unique_ptr<vm::CodeFragment>> _aggCodes;

    // Bytecode for the merging expressions, executed if partial aggregates are spilled to a record
    // store and need to be subsequently combined.
    std::vector<std::unique_ptr<vm::CodeFragment>> _mergingExprCodes;

    std::vector<std::unique_ptr<HashAggAccessor>> _rowAggHtAccessors;
    value::MaterializedRow _outAggRowRecordStore{0};
    std::vector<std::unique_ptr<value::MaterializedSingleRowAccessor>> _rowAggRSAccessors;
    std::vector<std::unique_ptr<value::SwitchAccessor>> _rowAggAccessors;

    value::MaterializedRow _outKeyRowRecordStore{0};

    // Hash table where we'll map groupby key to the accumulators.
    std::vector<std::unique_ptr<HashKeyAccessor>> _idHtAccessors;

    // Hash table where we'll map groupby key to the accumulators.
    boost::optional<TableType> _ht;
    TableType::iterator _htIt;

    size_t _currentBlockSize = 0;
    value::ValueBlock* _bitmapBlock = nullptr;
    std::vector<value::ValueBlock*> _gbBlocks;
    std::vector<value::ValueBlock*> _dataBlocks;
    std::deque<boost::optional<value::MonoBlock>> _monoBlocks;

    std::shared_ptr<vm::ByteCode> _bytecode;
    bool _compiled = false;

    bool _done = false;

    // Partial aggregates that have been spilled and restored are passed into the bytecode in
    // '_mergingExprCodes' via '_spilledAccessors' so that they can be merged to compute the
    // final aggregate value.
    value::MaterializedRow _spilledAggRow{0};
    std::vector<std::unique_ptr<value::MaterializedSingleRowAccessor>> _spilledAccessors;
    value::SlotAccessorMap _spilledAccessorMap;

    // Place to stash the next keys and values during the streaming phase. The record store cursor
    // doesn't offer a "peek" API, so we need to hold onto the next row between getNext() calls when
    // the key value advances.
    BufBuilder _stashedBuffer;
    BufBuilder _currentBuffer;
    boost::optional<SpilledRow> _stashedNextRow;

    // Table used for computing compound keys. Stored here to avoid repeated
    // allocation/deallocation.
    std::vector<value::TokenizedBlock> _tokenInfos;
    std::vector<value::DeblockedTagVals> _deblockedTokens;
    std::vector<size_t> _compoundKeys;
};

}  // namespace sbe
}  // namespace mongo
