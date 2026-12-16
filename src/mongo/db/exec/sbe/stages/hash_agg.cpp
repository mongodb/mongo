// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/sbe/stages/hash_agg.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/exec/sbe/expressions/compile_ctx.h"
#include "mongo/db/exec/sbe/size_estimator.h"
#include "mongo/db/exec/sbe/stages/hashagg_base.h"
#include "mongo/db/exec/sbe/util/debug_print.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/query/collation/collator_interface.h"
#include "mongo/db/query/stage_memory_limit_knobs/knobs.h"
#include "mongo/db/storage/record_data.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/bufreader.h"
#include "mongo/util/str.h"
#include "mongo/util/time_support.h"

#include <string_view>
#include <tuple>
#include <type_traits>

#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo {
namespace sbe {
using namespace std::literals::string_view_literals;
HashAggStage::HashAggStage(std::unique_ptr<PlanStage> input,
                           value::SlotVector gbs,
                           value::SlotVector gbsOut,
                           std::vector<std::unique_ptr<HashAggAccumulator>> accumulatorList,
                           bool optimizedClose,
                           boost::optional<value::SlotId> collatorSlot,
                           bool allowDiskUse,
                           PlanYieldPolicySBE* yieldPolicy,
                           PlanNodeId planNodeId,
                           bool participateInTrialRunTracking,
                           bool forceIncreasedSpilling)
    : HashAggBaseStage("group"sv,
                       yieldPolicy,
                       planNodeId,
                       /*_collatorAccessor=*/nullptr,
                       participateInTrialRunTracking,
                       allowDiskUse,
                       forceIncreasedSpilling),
      _gbs(std::move(gbs)),
      _gbsOut(std::move(gbsOut)),
      _accumulatorList(std::move(accumulatorList)),
      _collatorSlot(collatorSlot),
      _optimizedClose(optimizedClose) {
    _children.emplace_back(std::move(input));
    tassert(13871410,
            "HashAggStage needs one output slot for each group-by slot",
            _gbsOut.size() == _gbs.size());
}

std::unique_ptr<PlanStage> HashAggStage::clone() const {
    std::vector<std::unique_ptr<HashAggAccumulator>> clonedAccumulators;
    clonedAccumulators.reserve(_accumulatorList.size());
    for (auto& accumulator : _accumulatorList) {
        clonedAccumulators.emplace_back(accumulator->clone());
    }

    return std::make_unique<HashAggStage>(_children[0]->clone(),
                                          _gbs,
                                          _gbsOut,
                                          std::move(clonedAccumulators),
                                          _optimizedClose,
                                          _collatorSlot,
                                          _allowDiskUse,
                                          _yieldPolicy,
                                          _commonStats.nodeId,
                                          participateInTrialRunTracking(),
                                          _forceIncreasedSpilling);
}

void HashAggStage::prepare(CompileCtx& ctx) {
    _bytecode = ctx.getByteCode();
    _children[0]->prepare(ctx);

    if (_collatorSlot) {
        _collatorAccessor = getAccessor(ctx, *_collatorSlot);
        tassert(5402501,
                "collator accessor should exist if collator slot provided to HashAggStage",
                _collatorAccessor != nullptr);
    }

    value::SlotSet dupCheck;
    auto throwIfDupSlot = [&dupCheck](value::SlotId slot) {
        auto [_, inserted] = dupCheck.emplace(slot);
        tassert(7039551, "duplicate slot id", inserted);
    };

    size_t accIdx = 0;
    // Process group by columns.
    for (size_t i = 0; i < _gbs.size(); ++i) {
        auto slot = _gbs[i];
        throwIfDupSlot(slot);
        throwIfDupSlot(_gbsOut[i]);

        _inKeyAccessors.emplace_back(_children[0]->getAccessor(ctx, slot));

        // Construct accessors for obtaining the key values from either the hash table '_ht' or the
        // '_recordStore'.
        _outHashKeyAccessors.emplace_back(std::make_unique<HashKeyAccessor>(_htIt, accIdx));
        _outRecordStoreKeyAccessors.emplace_back(
            std::make_unique<value::MaterializedSingleRowAccessor>(_outKeyRowRecordStore, accIdx));

        // A 'SwitchAccessor' is used to point the '_outKeyAccessors' to the key coming from the
        // '_ht' or the '_recordStore' when draining the HashAgg stage in getNext(). If no spilling
        // occurred, the keys will be obtained from the hash table. If spilling kicked in, then all
        // of the data is written out to the record store, so the 'SwitchAccessor' is reconfigured
        // to obtain all of the keys from the spill table.
        _outKeyAccessors.emplace_back(
            std::make_unique<value::SwitchAccessor>(std::vector<value::SlotAccessor*>{
                _outHashKeyAccessors.back().get(), _outRecordStoreKeyAccessors.back().get()}));

        _outAccessors[_gbsOut[i]] = _outKeyAccessors.back().get();

        ++accIdx;
    }

    accIdx = 0;
    for (auto& accumulator : _accumulatorList) {
        throwIfDupSlot(accumulator->getOutSlot());

        // Just like with the output accessors for the keys, we construct output accessors for the
        // aggregate values that read from either the hash table '_ht' or the '_recordStore'.
        _outRecordStoreAggAccessors.emplace_back(
            std::make_unique<value::MaterializedSingleRowAccessor>(_outAggRowRecordStore, accIdx));
        _outHashAggAccessors.emplace_back(std::make_unique<HashAggAccessor>(_htIt, accIdx));

        // A 'SwitchAccessor' is used to toggle the '_outAggAccessors' between the '_ht' and the
        // '_recordStore'. Just like the key values, the aggregate values are always obtained from
        // the hash table if no spilling occurred and are always obtained from the record store if
        // spilling occurred.
        _outAggAccessors.emplace_back(
            std::make_unique<value::SwitchAccessor>(std::vector<value::SlotAccessor*>{
                _outHashAggAccessors.back().get(), _outRecordStoreAggAccessors.back().get()}));

        _outAccessors[accumulator->getOutSlot()] = _outAggAccessors.back().get();

        ctx.root = this;
        accumulator->prepare(ctx, _outAggAccessors.back().get());

        ++accIdx;
    }

    // Merging expressions are used to merge partial accumulator values after spilling them
    // to disk, so we only compile them when spilling is enabled.
    if (_allowDiskUse) {
        accIdx = 0;
        for (auto& accumulator : _accumulatorList) {
            throwIfDupSlot(accumulator->getSpillSlot());

            // Create an accessor to store a partial value recovered from disk, making it available
            // to the merging expression.
            _spilledAggsAccessors.push_back(
                std::make_unique<value::MaterializedSingleRowAccessor>(_spilledAggRow, accIdx));
            _spilledAggsAccessorMap[accumulator->getSpillSlot()] =
                _spilledAggsAccessors.back().get();

            ctx.root = this;
            accumulator->prepareForMerge(ctx, _outAggAccessors[accIdx].get());

            ++accIdx;
        }
    }

    _compiled = true;

    _memoryTracker = OperationMemoryUsageTracker::createSimpleMemoryUsageTrackerForSBE(
        _opCtx, loadMemoryLimit(StageMemoryLimit::QuerySBEAggApproxMemoryUseInBytesBeforeSpill));
}

value::SlotAccessor* HashAggStage::getAccessor(CompileCtx& ctx, value::SlotId slot) {
    if (_compiled) {
        if (auto it = _outAccessors.find(slot); it != _outAccessors.end()) {
            return it->second;
        }
    } else {
        // The slots into which we read spilled partial aggregates, accessible via
        // '_spilledAggsAccessors', should only be visible to this stage. They are used internally
        // when merging spilled partial aggregates and should never be read by ancestor stages.
        // Therefore, they are only made visible when this stage is in the process of compiling
        // itself.
        if (auto it = _spilledAggsAccessorMap.find(slot); it != _spilledAggsAccessorMap.end()) {
            return it->second;
        }

        return _children[0]->getAccessor(ctx, slot);
    }

    return ctx.getAccessor(slot);
}

void HashAggStage::open(bool reOpen) {
    auto optTimer(getOptTimer(_opCtx));

    _commonStats.opens++;

    tassert(10226701, "Expecting _opCtx to be populated", _opCtx);
    _children[0]->open(_childOpened);
    _childOpened = true;
    if (_collatorAccessor) {
        auto [tag, collatorVal] = _collatorAccessor->getViewOfValue();
        uassert(5402503, "collatorSlot must be of collator type", tag == value::TypeTags::collator);
        auto collatorView = value::getCollatorView(collatorVal);
        const value::MaterializedRowHasher hasher(collatorView);
        _keyEq = value::MaterializedRowEq(collatorView);
        _ht.emplace(0, hasher, _keyEq);
    } else {
        _ht.emplace();
    }


    // Reset switch accessors to point to '_ht' (index 0) not '_recordStore' (index 1) since
    // this stage may have been previously opened.
    for (auto&& accessor : _outKeyAccessors) {
        accessor->setIndex(0);
    }
    for (auto&& accessor : _outAggAccessors) {
        accessor->setIndex(0);
    }
    if (_recordStore) {
        _recordStore->resetCursor(_opCtx, _rsCursor);
    }
    _rsCursor.reset();
    _recordStore.reset();
    _outKeyRowRecordStore = {0};
    _outAggRowRecordStore = {0};
    _spilledAggRow = {0};
    _stashedNextRow = {0, 0};

    MemoryCheckData memoryCheckData;

    value::MaterializedRow key{_inKeyAccessors.size()};

    // If the group-by key is empty, we aggregate into a single row. In this case, avoid hash
    // table lookups for each child document.
    bool firstDoc = true;
    const bool groupByListHasSlots = !_inKeyAccessors.empty();
    while (_children[0]->getNext() == PlanState::ADVANCED) {
        bool newKey = false;  // tells if the current key is NOT in '_ht' so must be inserted
        if (groupByListHasSlots || firstDoc) {
            // Copy keys in order to do the lookup.
            size_t idx = 0;
            for (auto& p : _inKeyAccessors) {
                key.reset(idx++, p->getViewOfValue());
            }
            _htIt = _ht->find(key);
            firstDoc = false;
        }
        dassert(_htIt == _ht->find(key));
        if (_htIt == _ht->end()) {
            // The key is not present in the hash table yet, so we insert it and initialize the
            // corresponding accumulator. Note that as a future optimization, we could avoid
            // doing a lookup both in the 'find()' call and in 'emplace()'.
            newKey = true;
            value::MaterializedRow keyCopy(key);
            keyCopy.makeOwned();
            auto [it, _] =
                _ht->emplace(std::move(keyCopy), value::MaterializedRow{_outAggAccessors.size()});

            _htIt = it;

            // Run all acc initializers for this key.
            for (size_t idx = 0; idx < _outAggAccessors.size(); ++idx) {
                _accumulatorList[idx]->initialize(*_bytecode, *_outHashAggAccessors[idx], _opCtx);
            }
        }

        // Accumulate state in '_ht' value, which is a materialized row of '_outAggAccessors'
        // each of which contains the current accumulator state for one accumulator.
        for (size_t idx = 0; idx < _outAggAccessors.size(); ++idx) {
            _accumulatorList[idx]->accumulate(*_bytecode, *_outHashAggAccessors[idx], _opCtx);
        }

        // If the group-by key is empty we will only ever aggregate into a single row so no
        // sense in spilling.
        if (groupByListHasSlots) {
            if (_forceIncreasedSpilling && !newKey) {
                // If configured to spill more than usual, we spill after seeing the same key
                // twice.
                _htIt = _ht->begin();
                spill(memoryCheckData);
            } else {
                // Estimates how much memory is being used. If we estimate that the hash table
                // exceeds the allotted memory budget, its contents are spilled to the
                // '_recordStore' and '_ht' is cleared.
                checkMemoryUsageAndSpillIfNecessary(memoryCheckData);
            }
        }
    }  // while child's getNext advanced

    if (_optimizedClose) {
        _children[0]->close();
        _childOpened = false;
    }

    // If we spilled at any point while consuming the input, then do one final spill to write
    // any leftover contents of '_ht' to the record store. That way, when recovering the input
    // from the record store and merging partial aggregates we don't have to worry about the
    // possibility of some of the data being in the hash table and some being in the record
    // store.
    if (_recordStore) {
        if (!_ht->empty()) {
            _htIt = _ht->begin();
            spill(memoryCheckData);
        }

        // Data will be returned from disk.
        switchToDisk();
    }


    _htIt = _ht->end();
}

HashAggBaseStage<HashAggStage>::SpilledRow HashAggStage::deserializeSpilledRecordWithCollation(
    const Record& record, const CollatorInterface& collator) {
    BufReader valReader(record.data.data(), record.data.size());

    // When a collator has been defined, both the key and the value are stored in the data part of
    // the record. First read the key and then read the value.
    auto key = value::MaterializedRow::deserializeForSorter(valReader, {&collator});
    auto val =
        value::MaterializedRow::deserializeForSorter(valReader, {&collator, [opCtx = _opCtx] {
                                                                     opCtx->checkForInterrupt();
                                                                 }});
    return {std::move(key), std::move(val)};
}

std::pair<int64_t, int64_t> HashAggStage::spillImpl(SpillingStore* recordStore,
                                                    PlanYieldPolicy* yieldPolicy) {
    int64_t spilledBytes = 0;
    int64_t spilledRecords = 0;

    // Spill only the records that have not been already consumed. Each write is a safe yield
    // boundary: the hash table remains alive and no spill-store operation is in progress.
    for (; _htIt != _ht->end(); ++_htIt) {
        checkForInterruptAndYield(_opCtx, yieldPolicy);
        spilledBytes += spillRowToDisk(_htIt->first, _htIt->second);
        spilledRecords++;
    }

    return {spilledBytes, spilledRecords};
}

PlanState HashAggStage::getNextSpilled() {
    CollatorInterface* collator = nullptr;
    if (_collatorAccessor) {
        auto [colTag, colVal] = _collatorAccessor->getViewOfValue();
        collator = value::getCollatorView(colVal);
    }

    // Use the appropriate method to deserialize the record based on whether a collator is used.
    auto recoverSpilledRecord =
        [this](const Record& record, BufBuilder& keyBuffer, const CollatorInterface* collator) {
            if (collator) {
                return deserializeSpilledRecordWithCollation(record, *collator);
            }
            return deserializeSpilledRecord(record, _gbs.size(), keyBuffer);
        };

    tassert(10226700, "Expecting _rsCursor to be populated", _rsCursor);
    if (_stashedNextRow.first.isEmpty()) {
        // Yield before the first read of a key. RecordData is unowned and must not stay live
        // across a yield. A high-cardinality spill never enters the merge loop below.
        checkForInterruptAndYield(_opCtx);
        auto nextRecord = _rsCursor->next();
        if (!nextRecord) {
            return trackPlanState(PlanState::IS_EOF);
        }

        // We are just starting the process of merging the spilled file segments.
        auto recoveredRow = recoverSpilledRecord(*nextRecord, _outKeyRowRSBuffer, collator);

        _outKeyRowRecordStore = std::move(recoveredRow.first);
        _outAggRowRecordStore = std::move(recoveredRow.second);
    } else {
        // We peeked at the next key last time around.
        _outKeyRowRSBuffer = std::move(_stashedKeyBuffer);
        _outKeyRowRecordStore = std::move(_stashedNextRow.first);
        _outAggRowRecordStore = std::move(_stashedNextRow.second);
        // Clear the stashed row.
        _stashedNextRow = {0, 0};
    }

    // Find additional partial aggregates for the same key and merge them in order to compute the
    // final output.
    while (true) {
        // Yield before reading the next record. RecordData returned by the cursor is unowned and
        // must not remain live across a yield.
        checkForInterruptAndYield(_opCtx);
        auto nextRecord = _rsCursor->next();
        if (!nextRecord) {
            break;
        }

        // A few expensive partial merges can finish before an amortized check fires. Retain a
        // direct interrupt check for every partial, including when no yield policy is configured.
        _opCtx->checkForInterrupt();
        if (MONGO_unlikely(sleepInSbeGroupSpillMergeLoop.shouldFail())) {
            sleepInSbeGroupSpillMergeLoop.execute(
                [&](const BSONObj& data) { sleepmillis(data["millis"].numberLong()); });
        }

        auto recoveredRow = recoverSpilledRecord(*nextRecord, _stashedKeyBuffer, collator);
        if (!_keyEq(recoveredRow.first, _outKeyRowRecordStore)) {
            // The newly recovered spilled row belongs to a new key, so we're done merging partial
            // aggregates for the old key. Save the new row for later and return advanced.
            _stashedNextRow = std::move(recoveredRow);
            return trackPlanState(PlanState::ADVANCED);
        }

        // Merge in the new partial aggregate values. The current in-memory partial state value is
        // in _outRecordStoreAggAccessors[idx].get()->getViewOfValue(). The incoming disk partial
        // state to be merged into it is in _spilledAggRow.getViewOfValue(idx).
        _spilledAggRow = std::move(recoveredRow.second);
        for (size_t idx = 0; idx < _accumulatorList.size(); ++idx) {
            _accumulatorList[idx]->merge(*_bytecode, *_outRecordStoreAggAccessors[idx], _opCtx);
        }
    }

    return trackPlanState(PlanState::ADVANCED);
}

PlanState HashAggStage::getNext() {
    auto optTimer(getOptTimer(_opCtx));
    checkForInterruptAndYield(_opCtx);

    // If we've spilled, then we need to produce the output by merging the spilled segments from the
    // spill file.
    if (_recordStore) {
        PlanState planState = getNextSpilled();
        if (planState == PlanState::ADVANCED) {
            for (size_t accIdx = 0; accIdx < _accumulatorList.size(); ++accIdx) {
                _accumulatorList[accIdx]->finalize(*_bytecode,
                                                   *_outRecordStoreAggAccessors[accIdx]);
            }
        }
        return planState;
    }

    // We didn't spill. Obtain the next output row from the hash table.
    setIteratorToNextRecord();

    if (_htIt == _ht->end()) {
        // The hash table has been drained (and we never spilled to disk) so we're done.
        return trackPlanState(PlanState::IS_EOF);
    }

    for (size_t accIdx = 0; accIdx < _accumulatorList.size(); ++accIdx) {
        _accumulatorList[accIdx]->finalize(*_bytecode, *_outHashAggAccessors[accIdx]);
    }
    return trackPlanState(PlanState::ADVANCED);
}

std::unique_ptr<PlanStageStats> HashAggStage::getStats(bool includeDebugInfo) const {
    auto ret = std::make_unique<PlanStageStats>(_commonStats);
    ret->specific = std::make_unique<HashAggStats>(_specificStats);

    if (includeDebugInfo) {
        DebugPrinter printer;
        BSONObjBuilder bob;
        bob.append("groupBySlots", _gbs.begin(), _gbs.end());
        bob.append("groupByOutSlots", _gbsOut.begin(), _gbsOut.end());
        if (!_accumulatorList.empty()) {
            BSONObjBuilder exprBuilder(bob.subobjStart("expressions"));

            for (auto& accumulator : _accumulatorList) {
                exprBuilder.append(str::stream() << accumulator->getOutSlot(),
                                   printer.print(accumulator->debugPrintAccumulate()));
            }

            BSONObjBuilder initExprBuilder(bob.subobjStart("initExprs"));
            for (auto& accumulator : _accumulatorList) {
                if (auto initializer = accumulator->debugPrintInitialize(); initializer) {
                    initExprBuilder.append(str::stream() << accumulator->getOutSlot(),
                                           printer.print(std::move(*initializer)));
                } else {
                    initExprBuilder.appendNull(str::stream() << accumulator->getOutSlot());
                }
            }

            BSONObjBuilder nestedBuilder{bob.subobjStart("mergingExprs")};
            for (auto& accumulator : _accumulatorList) {
                nestedBuilder.append(str::stream() << accumulator->getSpillSlot(),
                                     printer.print(accumulator->debugPrintMerge()));
            }
        }

        // Spilling stats.
        bob.appendBool("usedDisk", _specificStats.usedDisk);
        bob.appendNumber("spills",
                         static_cast<long long>(_specificStats.spillingStats.getSpills()));
        bob.appendNumber("spilledBytes",
                         static_cast<long long>(_specificStats.spillingStats.getSpilledBytes()));
        bob.appendNumber("spilledRecords",
                         static_cast<long long>(_specificStats.spillingStats.getSpilledRecords()));
        bob.appendNumber(
            "spilledDataStorageSize",
            static_cast<long long>(_specificStats.spillingStats.getSpilledDataStorageSize()));

        if (feature_flags::gFeatureFlagQueryMemoryTracking.isEnabled()) {
            bob.appendNumber("peakTrackedMemBytes",
                             static_cast<long long>(_specificStats.peakTrackedMemBytes));
        }

        ret->debugInfo = bob.obj();
    }

    ret->children.emplace_back(_children[0]->getStats(includeDebugInfo));
    return ret;
}

const SpecificStats* HashAggStage::getSpecificStats() const {
    return &_specificStats;
}

HashAggStats* HashAggStage::getHashAggStats() {
    return &_specificStats;
}

void HashAggStage::close() {
    auto optTimer(getOptTimer(_opCtx));

    trackClose();

    _ht = boost::none;
    if (_recordStore && _opCtx) {
        _recordStore->resetCursor(_opCtx, _rsCursor);
    }
    _rsCursor.reset();
    _recordStore.reset();
    _outKeyRowRecordStore = {0};
    _outAggRowRecordStore = {0};
    _spilledAggRow = {0};
    _stashedNextRow = {0, 0};

    _children[0]->close();
    _childOpened = false;

    _memoryTracker.value().set(0);
    _specificStats.peakTrackedMemBytes = _memoryTracker.value().peakTrackedMemoryBytes();
}

void HashAggStage::doDebugPrint(std::vector<DebugPrinter::Block>& ret,
                                DebugPrintInfo& debugPrintInfo) const {
    ret.emplace_back(DebugPrinter::Block("[`"));
    for (size_t idx = 0; idx < _gbs.size(); ++idx) {
        if (idx) {
            ret.emplace_back(DebugPrinter::Block("`,"));
        }

        DebugPrinter::addIdentifier(ret, _gbs[idx]);
    }
    ret.emplace_back(DebugPrinter::Block("`]"));

    ret.emplace_back(DebugPrinter::Block("[`"));
    for (size_t idx = 0; idx < _gbs.size(); ++idx) {
        if (idx) {
            ret.emplace_back(DebugPrinter::Block("`,"));
        }

        DebugPrinter::addIdentifier(ret, _gbsOut[idx]);
        ret.emplace_back("=");
        DebugPrinter::addIdentifier(ret, _gbs[idx]);
    }
    ret.emplace_back(DebugPrinter::Block("`]"));

    ret.emplace_back(DebugPrinter::Block("[`"));
    bool first = true;
    for (const auto& accumulator : _accumulatorList) {
        if (!first) {
            ret.emplace_back(DebugPrinter::Block("`,"));
        }

        DebugPrinter::addIdentifier(ret, accumulator->getOutSlot());
        ret.emplace_back(DebugPrinter::Block("="));
        DebugPrinter::addBlocks(ret, accumulator->debugPrintAccumulate());

        if (auto initializer = accumulator->debugPrintInitialize(); initializer) {
            ret.emplace_back(DebugPrinter::Block("init{`"));
            DebugPrinter::addBlocks(ret, std::move(*initializer));
            ret.emplace_back(DebugPrinter::Block("`}"));
        }
        first = false;
    }
    ret.emplace_back("`]");

    ret.emplace_back(DebugPrinter::Block("spillSlots[`"));
    first = true;
    for (const auto& accumulator : _accumulatorList) {
        if (!first) {
            ret.emplace_back(DebugPrinter::Block("`,"));
        }

        DebugPrinter::addIdentifier(ret, accumulator->getSpillSlot());
        first = false;
    }
    ret.emplace_back("`]");

    ret.emplace_back(DebugPrinter::Block("mergingExprs[`"));
    first = true;
    for (const auto& accumulator : _accumulatorList) {
        if (!first) {
            ret.emplace_back(DebugPrinter::Block("`,"));
        }

        DebugPrinter::addBlocks(ret, accumulator->debugPrintMerge());
        first = false;
    }
    ret.emplace_back("`]");

    if (!_optimizedClose) {
        ret.emplace_back("reopen");
    }

    if (_collatorSlot) {
        DebugPrinter::addIdentifier(ret, *_collatorSlot);
    }

    DebugPrinter::addNewLine(ret);

    if (debugPrintInfo.printBytecode) {
        for (const auto& accumulator : _accumulatorList) {
            accumulator->debugPrintCode(ret);
        }
    }

    DebugPrinter::addBlocks(ret, _children[0]->debugPrint(debugPrintInfo));
}

size_t HashAggStage::estimateCompileTimeSize() const {
    size_t size = sizeof(*this);
    size += size_estimator::estimate(_children);
    size += size_estimator::estimate(_gbs);
    size += size_estimator::estimate(_gbsOut);
    size += size_estimator::estimate(_accumulatorList);
    return size;
}
}  // namespace sbe
}  // namespace mongo
