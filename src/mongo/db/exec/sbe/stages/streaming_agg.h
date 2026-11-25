// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/exec/sbe/stages/compact_hash_agg_accumulator.h"
#include "mongo/db/exec/sbe/stages/compact_hash_agg_state.h"
#include "mongo/db/exec/sbe/stages/stages.h"
#include "mongo/db/exec/sbe/util/debug_print.h"
#include "mongo/db/exec/sbe/values/row.h"
#include "mongo/db/exec/sbe/values/slot.h"
#include "mongo/db/exec/sbe/vm/vm.h"
#include "mongo/util/modules.h"

#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include <boost/optional/optional.hpp>

namespace mongo::sbe {
/**
 * Performs a streaming aggregation, clustering incoming rows on cluster key and grouping on group
 * keys within each cluster. Incoming rows with equal clustering keys must be contiguous. For
 * example, they may be sorted on the clustering key or the clustering keys may be unique. Within a
 * clustering key, multiple group-by keys may appear. Each distinct grouping will produce a single
 * output, consisting of the values of the group-by keys and the results of the aggregate functions.
 *
 * The 'keySlots' parameter defines the group-by slots. The group keys are visible above the stage
 * through 'keyOutSlots', parallel to 'keySlots'. 'keyOutSlots[i]' holds the key of the emitted
 * group, taken from the group's first row. The 'clusterKeySlots' parameter defines
 * the cluster key slots. If the rows for a specific group-by slot are already contiguous, the
 * clustering key may reuse the group-by slot for the clustering key. However if for a specific key
 * slot values may appear interleaved, the clustering slot should apply some transformation such
 * that the same clustering keys are contiguous.
 *
 * The 'collatorSlot', if provided, changes the definition of string equality used when determining
 * whether two adjacent group-by keys or cluster keys are equal. This must match the collator of the
 * input.
 *
 * The 'accumulators' parameter defines compact accumulators and their output slots.
 *
 * Slots from the input stage are not visible in the output. When a group is finalized, the input
 * slots hold values from the following group (or are EOF).
 *
 * Appears as the "streaming_group" stage in debug output:
 *
 *  streaming_group [<key slots>] [keyOut_1 = key_1, ..., keyOut_k = key_k]
 *      clustered [<cluster key slots>] [slot_1 = expr_1, ..., slot_n = expr_n]
 *      (collator collatorSlot)?
 *  childStage
 */
class StreamingAggStage final : public PlanStage {
public:
    // The maximum number of group keys with a cluster key slot different from the group-by slot.
    static constexpr size_t kMaxClusteredGroupKeys = 4;

    StreamingAggStage(std::unique_ptr<PlanStage> input,
                      value::SlotVector keySlots,
                      value::SlotVector keyOutSlots,
                      value::SlotVector clusterKeySlots,
                      boost::optional<value::SlotId> collatorSlot,
                      std::vector<std::unique_ptr<CompactHashAggAccumulator>> accumulators,
                      PlanNodeId planNodeId,
                      bool participateInTrialRunTracking = true);

    std::unique_ptr<PlanStage> clone() const final;
    void prepare(CompileCtx& ctx) final;
    value::SlotAccessor* getAccessor(CompileCtx& ctx, value::SlotId slot) final;
    void open(bool reOpen) final;
    PlanState getNext() final;
    void close() final;

    std::unique_ptr<PlanStageStats> getStats(bool includeDebugInfo) const final;
    const SpecificStats* getSpecificStats() const final;
    void doDebugPrint(std::vector<DebugPrinter::Block>& ret,
                      DebugPrintInfo& debugPrintInfo) const final;
    size_t estimateCompileTimeSize() const final;


protected:
    bool shouldOptimizeSaveState(size_t) const final {
        return true;
    }

private:
    // Limit on the number of parallel groups we expect to see at a single time. At most 2 values
    // per clustered field, plus the first row of the next cluster.
    static constexpr size_t kMaxParallelGroups = (1 << kMaxClusteredGroupKeys) + 1;
    static_assert(kMaxParallelGroups == CompactStateVector::kInlineCapacity,
                  "Every group of a cluster, plus the next cluster's first group, must fit in the "
                  "group vector's inline storage");

    using GroupVector = CompactStateVector;

    void readInGroupKey();
    void readInClusterKey();
    void storeClusterKey();

    /**
     * Reads the next row's group key and points _curGroup at its group, creating the group if this
     * is the first row for it. Returns true if the new group starts a new cluster, so the previous
     * cluster is ready to be emitted.
     */
    bool prepareGroup();

    /* Accumulates the current row into _curGroup. */
    void accumulate();
    /* Closes the last cluster and emits one group. */
    void endCluster();
    /* Finalizes the accumulators of _emitGroup into the output accessors. */
    void finalizeEmitGroup();
    /* If ready, finalizes the next group to be emitted and returns true, otherwise false */
    bool emitNext();
    /* True while [_emitGroup, _emitEnd) still holds groups to emit. */
    bool isEmitting() const {
        return _emitGroup != _emitEnd;
    }
    /* Erases the emitted cluster's groups and makes the next cluster's first group current. */
    void finishEmitting();

    const value::SlotVector _keySlots;
    // The slots that expose the group keys above this stage, parallel to '_keySlots'.
    const value::SlotVector _keyOutSlots;
    const value::SlotVector _clusterKeySlots;
    const boost::optional<value::SlotId> _collatorSlot;
    // True when every group keys map 1-1 to cluster keys, so each cluster contains a single group.
    bool _noClustering;

    // _clusterKey is the owned clustered key of the last row accumulated. _inClusterKey and
    // _inGroupKey are scratch views of the current row's clustered and group-by keys.
    value::MaterializedRow _clusterKey;
    value::MaterializedRow _inClusterKey;
    value::MaterializedRow _inGroupKey;
    value::MaterializedRowEq _keyEq;
    std::vector<value::SlotAccessor*> _inKeyAccessors;
    std::vector<value::SlotAccessor*> _clusteredInKeyAccessors;
    // Read the emitted group's key directly from _groups through _emitGroup.
    std::vector<value::MaterializedRowKeyAccessor<GroupVector::iterator>> _outKeyAccessors;

    const std::vector<std::unique_ptr<CompactHashAggAccumulator>> _accumulatorList;

    // Vector storing the groups that are being accumulated for the current cluster.
    // While accumulating, _curGroup points to the most recently read group.
    // Once EOF or a group from a new cluster is seen, the groups from the old cluster are emitted.
    // Then the emitted groups are erased, which moves the first group of the next cluster (the last
    // _curGroup), if present, to position 0 in the vector.
    //
    // Layout when reading:  [ ...groups being accumulated... ]
    //                              ^ _curGroup
    // Layout when emitting: [ groups emitted | groups to be emitted | next cluster, if not EOF ]
    //                                        ^ _emitGroup           ^ _emitEnd
    GroupVector _groups;
    // The group being accumulated into. Not valid while emitting.
    GroupVector::iterator _curGroup{};
    // The range [_emitGroup, _emitEnd), if non-empty, is ready to be emitted.
    GroupVector::iterator _emitGroup{};
    GroupVector::iterator _emitEnd{};

    std::vector<value::OwnedValueAccessor> _outAggAccessors;

    value::SlotAccessor* _collatorAccessor = nullptr;
    value::SlotAccessorMap _outAccessors;

    std::shared_ptr<vm::ByteCode> _bytecode;

    bool _compiled = false;
    bool _isEOF = false;
};
}  // namespace mongo::sbe
