// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/sbe/stages/unordered_fetch.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/exec/sbe/expressions/compile_ctx.h"
#include "mongo/db/exec/sbe/size_estimator.h"
#include "mongo/db/exec/sbe/stages/index_key_checks.h"
#include "mongo/db/exec/sbe/stages/scan_helpers.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/record_data.h"
#include "mongo/util/assert_util.h"

#include <algorithm>
#include <utility>
#include <vector>

namespace mongo::sbe {
using namespace std::literals::string_view_literals;

UnorderedFetchStage::UnorderedFetchStage(
    std::unique_ptr<PlanStage> child,
    UUID collectionUuid,
    DatabaseName dbName,
    value::SlotId seekSlot,
    value::SlotId resultSlot,
    value::SlotId recordIdSlot,
    boost::optional<value::SlotId> inSnapshotIdSlot,
    boost::optional<value::SlotId> indexEntryAndDocumentSnapshotsMatchSlot,
    std::vector<std::string> scanFieldNames,
    value::SlotVector scanFieldSlots,
    size_t maxRecordIdBatchCount,
    PlanYieldPolicySBE* yieldPolicy,
    PlanNodeId nodeId,
    bool participateInTrialRunTracking)
    : PlanStage("unordered_fetch"sv,
                yieldPolicy,
                nodeId,
                participateInTrialRunTracking,
                TrialRunTrackingType::TrackReads),
      _collectionUuid(collectionUuid),
      _dbName(std::move(dbName)),
      _seekSlot(seekSlot),
      _resultSlot(resultSlot),
      _recordIdSlot(recordIdSlot),
      _inSnapshotIdSlot(inSnapshotIdSlot),
      _indexEntryAndDocumentSnapshotsMatchSlot(indexEntryAndDocumentSnapshotsMatchSlot),
      _scanFieldNames(std::move(scanFieldNames)),
      _scanFieldSlots(std::move(scanFieldSlots)),
      _maxRecordIdBatchCount(maxRecordIdBatchCount) {
    tassert(13624807,
            "Unordered fetch maxRecordIdBatchCount must be positive",
            _maxRecordIdBatchCount > 0);
    tassert(13624808,
            "Unordered fetch field names and slots must have matching sizes",
            _scanFieldNames.size() == _scanFieldSlots.size());
    tassert(13624809,
            "Unordered fetch result and RecordId slots must be distinct",
            _resultSlot != _recordIdSlot);
    tassert(
        13675400,
        "Unordered fetch indexEntryAndDocumentSnapshotsMatch slot requires an inSnapshotId slot",
        !_indexEntryAndDocumentSnapshotsMatchSlot || _inSnapshotIdSlot);
    tassert(13675401,
            "Unordered fetch indexEntryAndDocumentSnapshotsMatch slot must be distinct",
            !_indexEntryAndDocumentSnapshotsMatchSlot ||
                (*_indexEntryAndDocumentSnapshotsMatchSlot != _resultSlot &&
                 *_indexEntryAndDocumentSnapshotsMatchSlot != _recordIdSlot));
    _children.emplace_back(std::move(child));
}

std::unique_ptr<PlanStage> UnorderedFetchStage::clone() const {
    return std::make_unique<UnorderedFetchStage>(
        _children[0]->clone(),
        _collectionUuid,
        _dbName,
        _seekSlot,
        _resultSlot,
        _recordIdSlot,
        _inSnapshotIdSlot,
        _indexEntryAndDocumentSnapshotsMatchSlot,
        std::vector<std::string>(_scanFieldNames.begin(), _scanFieldNames.end()),
        _scanFieldSlots,
        _maxRecordIdBatchCount,
        _yieldPolicy,
        _commonStats.nodeId,
        participateInTrialRunTracking());
}

void UnorderedFetchStage::prepare(CompileCtx& ctx) {
    _children[0]->prepare(ctx);
    _seekAccessor = _children[0]->getAccessor(ctx, _seekSlot);
    if (_inSnapshotIdSlot) {
        _inSnapshotIdAccessor = _children[0]->getAccessor(ctx, *_inSnapshotIdSlot);
    }
    _scanFieldAccessors.resize(_scanFieldNames.size());
    _scanFieldAccessorsMap.reserve(_scanFieldNames.size());

    for (size_t i = 0; i < _scanFieldNames.size(); ++i) {
        const auto slot = _scanFieldSlots[i];
        auto [it, inserted] = _scanFieldAccessorsMap.emplace(slot, &_scanFieldAccessors[i]);
        tassert(13624810,
                "Unordered fetch output slots must be distinct",
                inserted && slot != _resultSlot && slot != _recordIdSlot &&
                    slot != _indexEntryAndDocumentSnapshotsMatchSlot);
    }

    tassert(13624811, "MultipleCollectionAccessor must be set on CompileCtx", ctx.mca);
    _coll = ctx.mca->getCollectionAcquisitionFromUuid(_collectionUuid);
}

value::SlotAccessor* UnorderedFetchStage::getAccessor(CompileCtx& ctx, value::SlotId slot) {
    if (slot == _resultSlot) {
        return &_recordAccessor;
    }

    if (slot == _recordIdSlot) {
        return &_recordIdAccessor;
    }

    if (_indexEntryAndDocumentSnapshotsMatchSlot &&
        slot == *_indexEntryAndDocumentSnapshotsMatchSlot) {
        return &_indexEntryAndDocumentSnapshotsMatchAccessor;
    }

    if (auto it = _scanFieldAccessorsMap.find(slot); it != _scanFieldAccessorsMap.end()) {
        return it->second;
    }

    return ctx.getAccessor(slot);
}

void UnorderedFetchStage::resetBufferedState() {
    _recordIdBatch.clear();
    _numIdsConsumedFromBatch = 0;

    _pendingRecordIds.clear();
    _pendingSnapshotId = boost::none;

    _inputIdsExhausted = false;
    _batchSnapshotId = boost::none;

    _recordAccessor.reset();
    _recordIdAccessor.reset();
    _indexEntryAndDocumentSnapshotsMatchAccessor.reset();

    for (auto& accessor : _scanFieldAccessors) {
        accessor.reset();
    }
}

void UnorderedFetchStage::open(bool reOpen) {
    auto optTimer(getOptTimer(_opCtx));
    ++_commonStats.opens;

    tassert(13624812, "Expected collection to be an acquisition", _coll.has_value());

    resetBufferedState();
    _recordIdBatch.reserve(_maxRecordIdBatchCount);

    if (!reOpen) {
        _cursor = _coll->getCollectionPtr()->getCursor(_opCtx, true /* forward */);
    }

    tassert(13624813, "Unordered fetch cursor must be initialized", _cursor);

    _children[0]->open(reOpen);

    _recordIdAccessor.reset(
        value::TagValueView{value::TypeTags::RecordId, value::bitcastFrom<RecordId*>(&_seekRid)});
}

void UnorderedFetchStage::fillBatch() {
    _recordIdBatch.clear();
    _numIdsConsumedFromBatch = 0;
    // TODO SERVER-140906: Avoid forcing sequential scan+fetch during trial run tracking.
    // Match the index scan's trial-run behavior even when this fetch has a scalar child.
    const auto batchLimit = hasTrialRunTracker() ? 1 : _maxRecordIdBatchCount;

    // Record the id of the snapshot that we expect to read record ids from. If we see record ids
    // from any other snapshot, we set this value to 'boost::none' to indicate that the batch of ids
    // came from multiple snapshots.
    _batchSnapshotId = shard_role_details::getRecoveryUnit(_opCtx)->getSnapshotId().toNumber();

    if (_inputIdsExhausted) {
        return;
    }

    const std::vector<int64_t>* incomingRecordIds = &_pendingRecordIds;
    size_t numIncomingIdsConsumed = 0;
    boost::optional<uint64_t> incomingSnapshotId = _pendingSnapshotId;

    while (true) {
        // Check for interrupts but leave it up to the child index scan to yield if necessary.
        checkForInterruptNoYield(_opCtx);

        // In the common case, we have a block of incoming record ids from the child index scan that
        // was either read in a previous loop iteration or left over from a previous 'fillBatch()'
        // call. Append as many of those record ids to the batch as can fit.
        if (incomingRecordIds && numIncomingIdsConsumed < incomingRecordIds->size()) {
            if (incomingSnapshotId != _batchSnapshotId) {
                _batchSnapshotId = _recordIdBatch.empty() ? incomingSnapshotId : boost::none;
            }
            const auto count = std::min(batchLimit - _recordIdBatch.size(),
                                        incomingRecordIds->size() - numIncomingIdsConsumed);
            _recordIdBatch.insert(_recordIdBatch.end(),
                                  incomingRecordIds->begin() + numIncomingIdsConsumed,
                                  incomingRecordIds->begin() + numIncomingIdsConsumed + count);
            numIncomingIdsConsumed += count;
        }

        // Stop once we've filled the batch.
        if (_recordIdBatch.size() >= batchLimit) {
            break;
        }

        // Read one or more record ids from the child stage.
        incomingRecordIds = nullptr;
        numIncomingIdsConsumed = 0;
        if (_children[0]->getNext() == PlanState::IS_EOF) {
            _inputIdsExhausted = true;
            break;
        }

        // Read the snapshot id for the record ids provided by the child stage.
        if (_inSnapshotIdAccessor) {
            auto [tagSnapshotId, valSnapshotId] = _inSnapshotIdAccessor->getViewOfValue();
            tassert(13675402,
                    "Unordered fetch inSnapshotId must be an int64",
                    tagSnapshotId == value::TypeTags::NumberInt64);
            incomingSnapshotId = value::bitcastTo<uint64_t>(valSnapshotId);
        }

        auto [tagRecordIds, valRecordIds] = _seekAccessor->getViewOfValue();
        if (tagRecordIds == value::TypeTags::valueBlock) {
            auto recordIdBlock =
                value::getValueBlock(valRecordIds)->as<value::Int64RecordIdBlock>();
            tassert(13624814,
                    "Unordered fetch input must be an Int64RecordIdBlock",
                    recordIdBlock != nullptr);

            incomingRecordIds = &recordIdBlock->getVector();
        } else if (tagRecordIds == value::TypeTags::RecordId) {
            // Single record id provided directly.
            auto recordId = value::getRecordIdView(valRecordIds);
            tassert(
                13624815, "Unordered fetch input must be an integer RecordId", recordId->isLong());
            if (_batchSnapshotId != incomingSnapshotId) {
                _batchSnapshotId = _recordIdBatch.empty() ? incomingSnapshotId : boost::none;
            }
            _recordIdBatch.push_back(recordId->getLong());
        } else {
            tasserted(13624816,
                      "Unordered fetch input must be either a record id or block of record ids");
        }
    }

    // If there are any leftover incoming record ids that did not fit into this batch, save them for
    // the next batch.
    if (incomingRecordIds && numIncomingIdsConsumed < incomingRecordIds->size()) {
        std::vector<int64_t> leftoverRecordIds(incomingRecordIds->begin() + numIncomingIdsConsumed,
                                               incomingRecordIds->end());

        std::swap(_pendingRecordIds, leftoverRecordIds);
        _pendingSnapshotId = incomingSnapshotId;
    } else {
        _pendingRecordIds.clear();
        _pendingSnapshotId = boost::none;
    }

    std::sort(_recordIdBatch.begin(), _recordIdBatch.end());

    if (!_recordIdBatch.empty()) {
        ++_batches;
    }
    _rids += _recordIdBatch.size();
}

PlanState UnorderedFetchStage::getNext() {
    auto optTimer(getOptTimer(_opCtx));

    disableSlotAccess();

    while (true) {
        if (_numIdsConsumedFromBatch >= _recordIdBatch.size()) {
            fillBatch();

            if (_recordIdBatch.empty()) {
                return trackPlanState(PlanState::IS_EOF);
            }
        }

        checkForInterruptAndYield(_opCtx);

        _seekRid = RecordId(_recordIdBatch[_numIdsConsumedFromBatch++]);
        auto record = _cursor->seekExact(_seekRid);

        auto documentSnapshot =
            shard_role_details::getRecoveryUnit(_opCtx)->getSnapshotId().toNumber();
        bool indexEntryAndDocumentSnapshotsMatch =
            (_batchSnapshotId && *_batchSnapshotId == documentSnapshot);

        if (!record) {
            if (indexEntryAndDocumentSnapshotsMatch) {
                // We are fetching from the same snapshot that our index scan obtained its record id
                // from, so we expect to find the record unless we are observing the effects of a
                // prepared transaction conflict.
                tassert(13675404, "Collection name should be initialized", _coll.has_value());
                checkIndexKeyCorruption(_opCtx, _seekRid, _coll->getCollectionPtr()->ns());
            }

            // Assume the record was deleted and move on to the next one.
            continue;
        }

        if (_indexEntryAndDocumentSnapshotsMatchSlot) {
            _indexEntryAndDocumentSnapshotsMatchAccessor.reset(
                value::TypeTags::Boolean,
                value::bitcastFrom<bool>(indexEntryAndDocumentSnapshotsMatch));
        }

        _recordAccessor.reset(value::TagValueView{
            value::TypeTags::bsonObject, value::bitcastFrom<const char*>(record->data.data())});
        if (!_scanFieldAccessors.empty()) {
            placeFieldsFromRecordInAccessors(*record, _scanFieldNames, _scanFieldAccessors);
        }

        ++_specificStats.numReads;
        trackRead();

        return trackPlanState(PlanState::ADVANCED);
    }
}

void UnorderedFetchStage::doSaveState() {
    prepareForYielding(_recordAccessor, slotsAccessible());

    // Note: there is no need to prepare the '_recordIdAccessor' here, because it only ever
    // references an int64 record id that is always owned by the '_seekRid' member variable.

    for (auto& accessor : _scanFieldAccessors) {
        prepareForYielding(accessor, slotsAccessible());
    }

    if (_cursor) {
        // This stage only ever calls seekExact(), so the cursor position does not need to be
        // preserved.
        _cursor->saveUnpositioned();
    }
}

void UnorderedFetchStage::doRestoreState() {
    invariant(_opCtx);
    tassert(13624817, "Expected collection to be an acquisition", _coll.has_value());

    if (_cursor) {
        // The return value only indicates whether a positioned capped cursor can continue, which
        // is irrelevant because every read starts with a seekExact().
        _cursor->restore(*shard_role_details::getRecoveryUnit(_opCtx));
    }
}

void UnorderedFetchStage::doDetachFromOperationContext() {
    if (_cursor) {
        _cursor->detachFromOperationContext();
    }
}

void UnorderedFetchStage::doAttachToOperationContext(OperationContext* opCtx) {
    if (_cursor) {
        _cursor->reattachToOperationContext(opCtx);
    }
}

void UnorderedFetchStage::close() {
    auto optTimer(getOptTimer(_opCtx));

    trackClose();

    _children[0]->close();

    resetBufferedState();

    // Release the memory used by the record id batch.
    std::vector<int64_t>().swap(_recordIdBatch);

    _cursor.reset();
}

std::unique_ptr<PlanStageStats> UnorderedFetchStage::getStats(bool includeDebugInfo) const {
    auto ret = std::make_unique<PlanStageStats>(_commonStats);
    ret->children.emplace_back(_children[0]->getStats(includeDebugInfo));
    ret->specific = std::make_unique<FetchStats>(_specificStats);

    if (includeDebugInfo) {
        BSONObjBuilder bob;
        bob.appendNumber("numReads", static_cast<long long>(_specificStats.numReads));
        bob.appendNumber("maxRecordIdBatchCount", static_cast<long long>(_maxRecordIdBatchCount));
        bob.appendNumber("batches", static_cast<long long>(_batches));
        bob.appendNumber("rids", static_cast<long long>(_rids));
        ret->debugInfo = bob.obj();
    }

    return ret;
}

const SpecificStats* UnorderedFetchStage::getSpecificStats() const {
    return &_specificStats;
}

void UnorderedFetchStage::doDebugPrint(std::vector<DebugPrinter::Block>& ret,
                                       DebugPrintInfo& debugPrintInfo) const {
    DebugPrinter::addIdentifier(ret, _seekSlot);
    DebugPrinter::addIdentifier(ret, _resultSlot);
    DebugPrinter::addIdentifier(ret, _recordIdSlot);
    if (_inSnapshotIdSlot) {
        DebugPrinter::addIdentifier(ret, *_inSnapshotIdSlot);
    }
    if (_indexEntryAndDocumentSnapshotsMatchSlot) {
        DebugPrinter::addIdentifier(ret, *_indexEntryAndDocumentSnapshotsMatchSlot);
    }
    ret.emplace_back(DebugPrinter::Block("[`"));
    for (size_t i = 0; i < _scanFieldNames.size(); ++i) {
        if (i) {
            ret.emplace_back(DebugPrinter::Block("`,"));
        }
        DebugPrinter::addIdentifier(ret, _scanFieldSlots[i]);
        ret.emplace_back("=");
        DebugPrinter::addIdentifier(ret, _scanFieldNames[i]);
    }
    ret.emplace_back(DebugPrinter::Block("`]"));
    ret.emplace_back(std::to_string(_maxRecordIdBatchCount));
    ret.emplace_back("@\"`");
    DebugPrinter::addIdentifier(ret, _collectionUuid.toString());
    ret.emplace_back("`\"");
    DebugPrinter::addNewLine(ret);
    DebugPrinter::addBlocks(ret, _children[0]->debugPrint(debugPrintInfo));
}

size_t UnorderedFetchStage::estimateCompileTimeSize() const {
    return sizeof(*this) + size_estimator::estimate(_children) +
        size_estimator::estimate(_scanFieldNames) + size_estimator::estimate(_scanFieldSlots) +
        size_estimator::estimate(_specificStats);
}
}  // namespace mongo::sbe
