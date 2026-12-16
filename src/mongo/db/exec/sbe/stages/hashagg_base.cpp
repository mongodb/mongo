// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/sbe/stages/hashagg_base.h"

#include "mongo/base/error_codes.h"
#include "mongo/db/exec/sbe/stages/block_hashagg.h"
#include "mongo/db/exec/sbe/stages/compact_hash_agg.h"
#include "mongo/db/exec/sbe/stages/hash_agg.h"
#include "mongo/db/exec/sbe/util/spilling.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/stats/counters.h"
#include "mongo/db/storage/spill_util.h"
#include "mongo/db/storage/storage_options.h"

#include <memory>
#include <string_view>
#include <tuple>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo {
namespace sbe {

MONGO_FAIL_POINT_DEFINE(sleepInSbeGroupSpillMergeLoop);

template <class Derived>
HashAggBaseStage<Derived>::HashAggBaseStage(std::string_view stageName,
                                            PlanYieldPolicySBE* yieldPolicy,
                                            PlanNodeId planNodeId,
                                            value::SlotAccessor* collatorAccessor,
                                            bool participateInTrialRunTracking,
                                            bool allowDiskUse,
                                            bool forceIncreasedSpilling)
    : PlanStage(stageName, yieldPolicy, planNodeId, participateInTrialRunTracking),
      _collatorAccessor(collatorAccessor),
      _allowDiskUse(allowDiskUse),
      _forceIncreasedSpilling(forceIncreasedSpilling) {
    if (_forceIncreasedSpilling) {
        tassert(7039554, "'forceIncreasedSpilling' set but disk use not allowed", _allowDiskUse);
    }
}

template <class Derived>
void HashAggBaseStage<Derived>::doSaveState() {
    if (_recordStore && _rsCursor) {
        _recordStore->saveCursor(_opCtx, _rsCursor);
    }
}

template <class Derived>
void HashAggBaseStage<Derived>::doRestoreState() {
    invariant(_opCtx);
    if (_recordStore && _rsCursor) {
        auto couldRestore = _recordStore->restoreCursor(_opCtx, _rsCursor);
        uassert(6196500, "HashAggStage could not restore cursor", couldRestore);
    }
}

template <class Derived>
void HashAggBaseStage<Derived>::doDetachFromOperationContext() {
    if (_rsCursor) {
        _rsCursor->detachFromOperationContext();
    }
}

template <class Derived>
void HashAggBaseStage<Derived>::doAttachToOperationContext(OperationContext* opCtx) {
    if (_rsCursor) {
        _rsCursor->reattachToOperationContext(opCtx);
    }
}

template <class Derived>
typename HashAggBaseStage<Derived>::SpilledRow HashAggBaseStage<Derived>::deserializeSpilledRecord(
    const Record& record, size_t numKeys, BufBuilder& keyBuffer) {
    // Read the values and type bits out of the value part of the record.
    BufReader valReader(record.data.data(), record.data.size());

    auto val = value::MaterializedRow::deserializeForSorter(
        valReader, {nullptr /*collator*/, [opCtx = _opCtx] {
                        opCtx->checkForInterrupt();
                    }});
    auto typeBits =
        key_string::TypeBits::fromBuffer(key_string::Version::kLatestVersion, &valReader);

    keyBuffer.reset();
    auto key = value::MaterializedRow::deserializeFromKeyString(
        decodeKeyString(record.id, typeBits), &keyBuffer, /*numPrefixValsToRead=*/numKeys);
    return std::make_pair(std::move(key), std::move(val));
}

template <class Derived>
void HashAggBaseStage<Derived>::makeInternalRecordStore() {
    tassert(
        5907500,
        "HashAggStage attempted to write to disk in an environment which is not prepared to do so",
        _opCtx->getServiceContext());
    tassert(5907501,
            "No storage engine so HashAggStage cannot spill to disk",
            _opCtx->getServiceContext()->getStorageEngine());
    assertIgnorePrepareConflictsBehavior(_opCtx);
    _recordStore = std::make_unique<SpillingStore>(_opCtx);

    static_cast<Derived*>(this)->getHashAggStats()->usedDisk = true;
}

template <class Derived>
int64_t HashAggBaseStage<Derived>::spillRowToDisk(const value::MaterializedRow& key,
                                                  const value::MaterializedRow& val) {
    CollatorInterface* collator = nullptr;
    if (_collatorAccessor) {
        auto [colTag, colVal] = _collatorAccessor->getViewOfValue();
        collator = value::getCollatorView(colVal);
    }

    key_string::Builder kb{key_string::Version::kLatestVersion};
    // Serialize the key that will be used as the record id (rid) when storing the record in the
    // record store. Use a keystring for the spilled entry's rid such that partial aggregates are
    // guaranteed to have identical keystrings when their keys are equal with respect to the
    // collation.
    key.serializeIntoKeyString(kb, collator);
    // Add a unique integer to the end of the key, since record ids must be unique. We want equal
    // keys to be adjacent in the 'RecordStore' so that we can merge the partial aggregates with a
    // single pass.
    kb.appendNumberLong(_ridSuffixCounter++);
    auto rid = RecordId(kb.getView());

    int spilledBytes = 0;
    if (collator) {
        // The keystring cannot always be deserialized back to the original keys when a collation is
        // in use, so we also store the unmodified key in the data part of the spilled record.
        spilledBytes = _recordStore->upsertToRecordStore(_opCtx, rid, key, val, /*update=*/false);
    } else {
        auto typeBits = kb.getTypeBits();
        spilledBytes =
            _recordStore->upsertToRecordStore(_opCtx, rid, val, typeBits, /*update=*/false);
    }

    return spilledBytes;
}

template <class Derived>
void HashAggBaseStage<Derived>::spill(PlanYieldPolicy* yieldPolicy) {
    invariant(_opCtx);
    auto& ht = derived().ht();
    auto& htIt = derived().htIt();

    // The stage returns results using an iterator '_htIt' over the hashTable '_ht'. At any moment
    // '_htIt' points to the record that should be returned in the next getNext() invocation. When
    // we spill, we want to spill only the records in '_ht' that have not been already returned to
    // the caller.
    if (htIt == ht->end()) {
        LOGV2_DEBUG(9915700,
                    2,
                    "All in memory data has been consumed. HashAgg stage has nothing to spill. "
                    "Clearing memory.");
        // Destruction cannot usefully check interrupts, so exclude it from delinquency.
        runWithoutInterruptionOrDelinquency(_opCtx, [&] { ht->clear(); });
        htIt = ht->end();
        _memoryTracker.value().set(0);
        _opCtx->checkForInterrupt();
        return;
    }

    // SBE never runs on the router.
    _memoryTracker.value().assertCanSpill(
        _allowDiskUse, _commonStats.stageType, /*inRouter=*/false);

    // Ensure there is sufficient disk space for spilling
    uassertStatusOK(ensureSufficientDiskSpaceForSpilling(
        storageGlobalParams.dbpath,
        static_cast<int64_t>(internalQuerySpillingMinAvailableDiskSpaceBytes.load())));

    if (!_recordStore) {
        makeInternalRecordStore();
    }

    auto [spilledBytes, spilledRecords] = derived().spillImpl(_recordStore.get(), yieldPolicy);

    // Destruction cannot usefully check interrupts, so exclude it from delinquency.
    runWithoutInterruptionOrDelinquency(_opCtx, [&] { ht->clear(); });
    htIt = ht->end();
    _memoryTracker.value().set(0);

    auto spilledDataStorageIncrease =
        static_cast<Derived*>(this)->getHashAggStats()->spillingStats.updateSpillingStats(
            /*additionalSpills=*/1,
            spilledBytes,
            spilledRecords,
            _recordStore->storageSize(_opCtx));
    groupCounters.incrementPerSpilling(
        /*spills=*/1, spilledBytes, spilledRecords, spilledDataStorageIncrease);
    _recordStore->updateSpillStorageStatsForOperation(_opCtx);
    _opCtx->checkForInterrupt();
}

template <class Derived>
void HashAggBaseStage<Derived>::spill(MemoryCheckData& mcd) {
    spill(_yieldPolicy);

    // Since we flush the entire hash table to disk, we also clear any state related to estimating
    // memory consumption.
    mcd.reset();
}

template <class Derived>
void HashAggBaseStage<Derived>::doForceSpill(PlanYieldPolicy* yieldPolicy) {
    // The state has already finished (_ht is set in open and unset in close)
    if (!derived().ht()) {
        LOGV2_DEBUG(9915601, 2, "HashAggStage has finished its execution");
        return;
    }

    // If we've already spilled, then there is nothing else to do.
    if (_recordStore) {
        return;
    }

    // Check before advancing _htIt.
    uassert(ErrorCodes::QueryExceededMemoryLimitNoDiskUseAllowed,
            "$group Received a spilling request, but didn't allow external spilling;"
            " pass allowDiskUse:true to opt in",
            _allowDiskUse);

    static_assert(
        std::is_member_function_pointer_v<decltype(&Derived::setIteratorToNextRecord)>,
        "A class derived from HashAggBaseStage must implement 'setIteratorToNextRecord' method");

    derived().setIteratorToNextRecord();

    spill(yieldPolicy);

    if (_recordStore) {
        static_assert(std::is_member_function_pointer_v<decltype(&Derived::switchToDisk)>,
                      "A class derived from HashAggBaseStage must implement 'switchToDisk' method");

        derived().switchToDisk();
    }

    doSaveState();
}

// Checks memory usage. Ideally, we'd want to know the exact size of already accumulated data, but
// we cannot, so we estimate it based on the last updated/inserted row, if we have one, or the first
// row in the '_ht' table. If the estimated memory usage exceeds the allowed, this method initiates
// spilling.
template <class Derived>
void HashAggBaseStage<Derived>::checkMemoryUsageAndSpillIfNecessary(MemoryCheckData& mcd) {
    auto& ht = derived().ht();

    if (ht->empty()) {
        // Simply nothing to spill.
        return;
    }

    mcd.memoryCheckpointCounter++;
    if (mcd.memoryCheckpointCounter < mcd.nextMemoryCheckpoint) {
        // We haven't reached the next checkpoint at which we estimate memory usage and decide if we
        // should spill.
        return;
    }

    const long lastEstimatedMemoryUsage = _memoryTracker.value().inUseTrackedMemoryBytes();
    const auto [estimatedRowFull, estimatedRowUnique] = derived().estimatedEntrySizeFigures();
    _memoryTracker.value().set(ht->size() * estimatedRowFull, ht->size() * estimatedRowUnique);
    static_cast<Derived*>(this)->getHashAggStats()->peakTrackedMemBytes =
        _memoryTracker.value().peakTrackedMemoryBytes();

    if (!_memoryTracker.value().withinMemoryLimit(_opCtx)) {
        // It is safe to set this to the begining because spilling outside the releaseMemory only
        // happens before any results have been consumed and every time data is spilled the _ht is
        // cleared.
        derived().htIt() = ht->begin();
        spill(mcd);
    } else {
        // Calculate the next memory checkpoint. We estimate it based on the prior growth of the
        // '_ht' and the remaining available memory. If 'estimatedGainPerChildAdvance' suggests that
        // the hash table is growing, then the checkpoint is estimated as some configurable
        // percentage of the number of additional input rows that we would have to process to
        // consume the remaining memory. On the other hand, a value of
        // 'estimatedGainPerChildAdvance' close to zero indicates a stable hash stable size, in
        // which case we can delay the next check progressively.
        const double estimatedGainPerChildAdvance =
            (static_cast<double>(_memoryTracker.value().inUseTrackedMemoryBytes() -
                                 lastEstimatedMemoryUsage) /
             mcd.memoryCheckpointCounter);

        const long nextCheckpointCandidate = (estimatedGainPerChildAdvance > 0.1)
            ? mcd.checkpointMargin *
                (_memoryTracker.value().maxAllowedMemoryUsageBytes(_opCtx) -
                 _memoryTracker.value().inUseTrackedMemoryBytes()) /
                estimatedGainPerChildAdvance
            : mcd.nextMemoryCheckpoint * 2;

        mcd.nextMemoryCheckpoint =
            std::min<long>(mcd.memoryCheckFrequency,
                           std::max<long>(mcd.atMostCheckFrequency, nextCheckpointCandidate));

        mcd.memoryCheckpointCounter = 0;
        mcd.memoryCheckFrequency =
            std::min<long>(mcd.memoryCheckFrequency * 2, mcd.atLeastMemoryCheckFrequency);
    }
}

template class HashAggBaseStage<HashAggStage>;
template class HashAggBaseStage<BlockHashAggStage>;
template class HashAggBaseStage<CompactHashAggStage>;
}  // namespace sbe
}  // namespace mongo
