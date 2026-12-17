// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/sbe/stages/scan.h"

#include "mongo/base/data_type_endian.h"
#include "mongo/base/data_view.h"
#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/config.h"  // IWYU pragma: keep
#include "mongo/db/admission/ticketing/admission_context.h"
#include "mongo/db/client.h"
#include "mongo/db/exec/sbe/expressions/compile_ctx.h"
#include "mongo/db/exec/sbe/size_estimator.h"
#include "mongo/db/exec/sbe/stages/generic_scan.h"
#include "mongo/db/exec/sbe/stages/multi_range_clustered_scan_stage.h"
#include "mongo/db/exec/sbe/stages/random_scan.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/record_id_helpers.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/platform/compiler.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/overloaded_visitor.h"  // IWYU pragma: keep
#include "mongo/util/str.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>
#include <tuple>
#include <utility>

#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo {
namespace sbe {
// External linkage so other scan-stage translation units (e.g.
// multi_range_clustered_scan_stage.cpp) can reuse the same failpoint name and registration.
MONGO_FAIL_POINT_DEFINE(hangScanGetNext);

using namespace std::literals::string_view_literals;

std::shared_ptr<ParallelScanChunks> ParallelScanChunks::make(
    CompileCtx& ctx, OperationContext* opCtx, const UUID& collUuid, bool forward, size_t dop) {
    tassert(12546103, "MultipleCollectionAccessor must be set on CompileCtx", ctx.mca);
    auto coll = ctx.mca->getCollectionAcquisitionFromUuid(collUuid);
    if (!coll) {
        // Collection not found.
        return nullptr;
    }
    auto store = coll->getCollectionPtr()->getRecordStore();
    auto cursor = store->getRandomCursor(opCtx, *shard_role_details::getRecoveryUnit(opCtx));
    if (!cursor) {
        return nullptr;
    }

    // Sample many more boundaries than there are threads: the resulting chunks are then small
    // enough that a chunk which happens to hold far more records than the others cannot dominate
    // the runtime of the whole scan, since the threads that finish early pick up the remaining
    // chunks. A random cursor gives no guarantee about how evenly it spreads its samples, so
    // oversampling is what keeps the work balanced.
    size_t maxSamples = std::min(std::max(store->numRecords() / 100LL, 24LL), 1024LL);

    std::vector<RecordId> boundaries;
    boundaries.reserve(maxSamples + 2);
    for (size_t i = 0; i < maxSamples; i++) {
        auto boundary = cursor->next();
        if (!boundary) {
            break;
        }
        boundaries.push_back(boundary->id);
    }
    // The sentinels must have the same format as the sampled ids, as ids of different formats
    // cannot be compared. Clustered collections use binary string ids.
    const auto keyFormat = store->keyFormat();
    constexpr char kMinStr[] = {'\0'};
    boundaries.push_back(keyFormat == KeyFormat::Long ? RecordId::minLong()
                                                      : RecordId(std::span<const char>(kMinStr)));
    boundaries.push_back(record_id_helpers::maxRecordId(keyFormat));

    std::sort(boundaries.begin(),
              boundaries.end(),
              [forward](const RecordId& left, const RecordId& right) {
                  return forward ? left < right : right < left;
              });
    // A random cursor may well return the same record twice; a duplicate boundary would only
    // produce an empty chunk.
    boundaries.erase(std::unique(boundaries.begin(), boundaries.end()), boundaries.end());
    if (boundaries.size() <= dop) {
        // Not enough boundaries to make 'dop' chunks, refuse parallelization.
        return nullptr;
    }
    return std::make_shared<ParallelScanChunks>(std::move(boundaries), dop);
}

/**
 * Regular constructor. Initializes static '_state' managed by a shared_ptr.
 */
ScanStageBase::ScanStageBase(UUID collUuid,
                             DatabaseName dbName,
                             boost::optional<value::SlotId> recordSlot,
                             boost::optional<value::SlotId> recordIdSlot,
                             boost::optional<value::SlotId> snapshotIdSlot,
                             boost::optional<value::SlotId> indexIdentSlot,
                             boost::optional<value::SlotId> indexKeySlot,
                             boost::optional<value::SlotId> indexKeyPatternSlot,
                             std::vector<std::string> scanFieldNames,
                             value::SlotVector scanFieldSlots,
                             PlanYieldPolicySBE* yieldPolicy,
                             PlanNodeId nodeId,
                             ScanOpenCallback scanOpenCallback,
                             bool forward,
                             // Optional arguments:
                             bool participateInTrialRunTracking,
                             boost::optional<size_t> maxBatchSize)
    : PlanStage("scan"sv,
                yieldPolicy,
                nodeId,
                participateInTrialRunTracking,
                TrialRunTrackingType::TrackReads),
      _state(std::make_shared<ScanStageBaseState>(collUuid,
                                                  dbName,
                                                  recordSlot,
                                                  recordIdSlot,
                                                  snapshotIdSlot,
                                                  indexIdentSlot,
                                                  indexKeySlot,
                                                  indexKeyPatternSlot,
                                                  scanFieldNames,
                                                  scanFieldSlots,
                                                  scanOpenCallback,
                                                  forward,
                                                  maxBatchSize)) {}

/**
 * Constructor for clone(). Copies '_state' shared_ptr.
 */
ScanStageBase::ScanStageBase(std::shared_ptr<ScanStageBaseState> state,
                             PlanYieldPolicySBE* yieldPolicy,
                             PlanNodeId nodeId,
                             bool participateInTrialRunTracking)
    : PlanStage("scan"sv,
                yieldPolicy,
                nodeId,
                participateInTrialRunTracking,
                TrialRunTrackingType::TrackReads),
      _state(std::move(state)) {}  // ScanStageBase constructor for clone()

void ScanStageBase::prepareShared(CompileCtx& ctx) {
    const size_t numScanFields = _state->getNumScanFields();
    _scanFieldAccessors.resize(numScanFields);
    for (size_t idx = 0; idx < numScanFields; ++idx) {
        auto accessorPtr = &_scanFieldAccessors[idx];

        auto [itRename, insertedRename] =
            _scanFieldAccessorsMap.emplace(_state->scanFieldSlots[idx], accessorPtr);
        uassert(4822815,
                str::stream() << "duplicate field: " << _state->scanFieldSlots[idx],
                insertedRename);
    }

    if (_state->snapshotIdSlot) {
        _snapshotIdAccessor = ctx.getAccessor(*(_state->snapshotIdSlot));
    }

    if (_state->indexIdentSlot) {
        _indexIdentAccessor = ctx.getAccessor(*(_state->indexIdentSlot));
    }

    if (_state->indexKeySlot) {
        _indexKeyAccessor = ctx.getAccessor(*(_state->indexKeySlot));
    }

    if (_state->indexKeyPatternSlot) {
        _indexKeyPatternAccessor = ctx.getAccessor(*(_state->indexKeyPatternSlot));
    }

    tassert(12546101, "MultipleCollectionAccessor must be set on CompileCtx", ctx.mca);
    _coll = ctx.mca->getCollectionAcquisitionFromUuid(_state->collUuid);
}

value::SlotAccessor* ScanStageBase::getAccessor(CompileCtx& ctx, value::SlotId slot) {
    if (_state->recordSlot && *(_state->recordSlot) == slot) {
        return &_recordAccessor;
    }

    if (_state->recordIdSlot && *(_state->recordIdSlot) == slot) {
        return &_recordIdAccessor;
    }

    if (auto it = _scanFieldAccessorsMap.find(slot); it != _scanFieldAccessorsMap.end()) {
        return it->second;
    }

    return ctx.getAccessor(slot);
}

// TODO SERVER-141224: Report 'maxBatchSize' in explain.
void ScanStageBase::getStatsShared(BSONObjBuilder& bob) const {
    bob.appendNumber("numReads", static_cast<long long>(_specificStats.numReads));
    if (_state->recordSlot) {
        bob.appendNumber("recordSlot", static_cast<long long>(*(_state->recordSlot)));
    }
    if (_state->recordIdSlot) {
        bob.appendNumber("recordIdSlot", static_cast<long long>(*(_state->recordIdSlot)));
    }
    if (_state->snapshotIdSlot) {
        bob.appendNumber("snapshotIdSlot", static_cast<long long>(*(_state->snapshotIdSlot)));
    }
    if (_state->indexIdentSlot) {
        bob.appendNumber("indexIdentSlot", static_cast<long long>(*(_state->indexIdentSlot)));
    }
    if (_state->indexKeySlot) {
        bob.appendNumber("indexKeySlot", static_cast<long long>(*(_state->indexKeySlot)));
    }
    if (_state->indexKeyPatternSlot) {
        bob.appendNumber("indexKeyPatternSlot",
                         static_cast<long long>(*(_state->indexKeyPatternSlot)));
    }
    bob.append("scanFieldNames", _state->scanFieldNames.getUnderlyingVector());
    bob.append("scanFieldSlots", _state->scanFieldSlots.begin(), _state->scanFieldSlots.end());
}

void ScanStageBase::debugPrintShared(std::vector<DebugPrinter::Block>& ret) const {
    bool first = true;
    ret.emplace_back(DebugPrinter::Block("[`"));
    if (_state->recordSlot) {
        DebugPrinter::addIdentifier(ret, _state->recordSlot.value());
        ret.emplace_back("=");
        DebugPrinter::addKeyword(ret, "record");
        first = false;
    }

    if (_state->recordIdSlot) {
        if (!first) {
            ret.emplace_back(DebugPrinter::Block("`,"));
        }
        DebugPrinter::addIdentifier(ret, _state->recordIdSlot.value());
        ret.emplace_back("=");
        DebugPrinter::addKeyword(ret, "recordId");
        first = false;
    }

    if (_state->snapshotIdSlot) {
        if (!first) {
            ret.emplace_back(DebugPrinter::Block("`,"));
        }
        DebugPrinter::addIdentifier(ret, _state->snapshotIdSlot.value());
        ret.emplace_back("=");
        DebugPrinter::addKeyword(ret, "snapshotId");
        first = false;
    }

    if (_state->indexIdentSlot) {
        if (!first) {
            ret.emplace_back(DebugPrinter::Block("`,"));
        }
        DebugPrinter::addIdentifier(ret, _state->indexIdentSlot.value());
        ret.emplace_back("=");
        DebugPrinter::addKeyword(ret, "indexIdent");
        first = false;
    }

    if (_state->indexKeySlot) {
        if (!first) {
            ret.emplace_back(DebugPrinter::Block("`,"));
        }
        DebugPrinter::addIdentifier(ret, _state->indexKeySlot.value());
        ret.emplace_back("=");
        DebugPrinter::addKeyword(ret, "indexKey");
        first = false;
    }

    if (_state->indexKeyPatternSlot) {
        if (!first) {
            ret.emplace_back(DebugPrinter::Block("`,"));
        }
        DebugPrinter::addIdentifier(ret, _state->indexKeyPatternSlot.value());
        ret.emplace_back("=");
        DebugPrinter::addKeyword(ret, "indexKeyPattern");
        first = false;
    }
    ret.emplace_back(DebugPrinter::Block("`]"));

    if (_state->scanFieldNames.size()) {
        ret.emplace_back(DebugPrinter::Block("[`"));
        for (size_t idx = 0; idx < _state->scanFieldNames.size(); ++idx) {
            if (idx) {
                ret.emplace_back(DebugPrinter::Block("`,"));
            }
            DebugPrinter::addIdentifier(ret, _state->scanFieldSlots[idx]);
            ret.emplace_back("=");
            DebugPrinter::addIdentifier(ret, _state->scanFieldNames[idx]);
        }
        ret.emplace_back(DebugPrinter::Block("`]"));
    }

    ret.emplace_back("@\"`");
    DebugPrinter::addIdentifier(ret, _state->collUuid.toString());
    ret.emplace_back("`\"");
}

template <typename Derived>
PlanState ScanStageBaseImpl<Derived>::getNext() {
    self()->getNextHangFailPoint();

    auto optTimer(getOptTimer(_opCtx));

    // A clustered collection scan may have an end bound we have already passed.
    if (self()->pastEnd()) {
        return trackPlanState(PlanState::IS_EOF);
    }

    handleInterruptAndSlotAccess();

    boost::optional<Record> nextRecord = self()->getNextInternal();

    if (!nextRecord) {
        handleEOF();
        return trackPlanState(PlanState::IS_EOF);
    }

    resetRecordId(nextRecord);

    if (_state->recordIdSlot) {
        _recordId = std::move(nextRecord->id);
        _recordIdAccessor.reset(value::TagValueView{value::TypeTags::RecordId,
                                                    value::bitcastFrom<RecordId*>(&_recordId)});
    }

    if (!_scanFieldAccessors.empty()) {
        placeFieldsFromRecordInAccessors(*nextRecord, _state->scanFieldNames, _scanFieldAccessors);
    }

    ++_specificStats.numReads;
    trackRead();
    return trackPlanState(PlanState::ADVANCED);
}

template <typename Derived>
void ScanStageBaseImpl<Derived>::doSaveState() {
#if defined(MONGO_CONFIG_DEBUG_BUILD)
    if (slotsAccessible()) {
        if (_state->recordSlot &&
            _recordAccessor.getViewOfValue().tag != value::TypeTags::Nothing) {
            auto [tag, val] = _recordAccessor.getViewOfValue();
            tassert(5975900, "expected scan to produce bson", tag == value::TypeTags::bsonObject);

            auto* raw = value::bitcastTo<const char*>(val);
            const auto size = ConstDataView(raw).read<LittleEndian<uint32_t>>();
            _lastReturned.clear();
            _lastReturned.assign(raw, raw + size);
        }
    }
#endif

    if (_state->recordSlot) {
        prepareForYielding(_recordAccessor, slotsAccessible());
    }
    if (_state->recordIdSlot) {
        // TODO: SERVER-72054
        // RecordId are currently (incorrectly) accessed after EOF, therefore we must treat them
        // as always accessible rather than invalidate them when slots are disabled. We should
        // use slotsAccessible() instead of true, once the bug is fixed.
        prepareForYielding(_recordIdAccessor, true);
    }
    for (auto& accessor : _scanFieldAccessors) {
        prepareForYielding(accessor, slotsAccessible());
    }

#if defined(MONGO_CONFIG_DEBUG_BUILD)
    if (!_state->recordSlot || !slotsAccessible()) {
        _lastReturned.clear();
    }
#endif

    if (auto cursor = self()->getActiveCursor(); cursor != nullptr) {
        cursor->save();
    }

    _indexCatalogEntryMap.clear();
}

template <typename Derived>
void ScanStageBaseImpl<Derived>::doRestoreState() {
    invariant(_opCtx);

    tassert(12499902, "Expected collection to be an acquisition", _coll.has_value());

    if (auto cursor = self()->getActiveCursor(); cursor != nullptr) {
        const auto tolerateCappedCursorRepositioning = false;
        const bool couldRestore = cursor->restore(*shard_role_details::getRecoveryUnit(_opCtx),
                                                  tolerateCappedCursorRepositioning);
        uassert(ErrorCodes::CappedPositionLost,
                str::stream()
                    << "CollectionScan died due to position in capped collection being deleted. ",
                couldRestore);
    }

#if defined(MONGO_CONFIG_DEBUG_BUILD)
    if (_state->recordSlot && !_lastReturned.empty()) {
        auto [tag, val] = _recordAccessor.getViewOfValue();
        tassert(5975901, "expected scan to produce bson", tag == value::TypeTags::bsonObject);

        auto* raw = value::bitcastTo<const char*>(val);
        const auto size = ConstDataView(raw).read<LittleEndian<uint32_t>>();

        tassert(5975902,
                "expected scan recordAccessor contents to remain the same after yield",
                size == _lastReturned.size());
        tassert(5975903,
                "expected scan recordAccessor contents to remain the same after yield",
                std::memcmp(&_lastReturned[0], raw, size) == 0);
    }
#endif
}

template <typename Derived>
void ScanStageBaseImpl<Derived>::doDetachFromOperationContext() {
    if (auto cursor = self()->getActiveCursor()) {
        cursor->detachFromOperationContext();
    }
}

template <typename Derived>
void ScanStageBaseImpl<Derived>::doAttachToOperationContext(OperationContext* opCtx) {
    if (auto cursor = self()->getActiveCursor()) {
        cursor->reattachToOperationContext(opCtx);
    }
}

void ScanStage::scanResetState(bool reOpen) {
    // Reuse existing cursor if possible in the reOpen case (i.e. when we will do a seek).
    if (!reOpen || (_state->forward ? !_minRecordIdAccessor : !_maxRecordIdAccessor)) {
        _cursor = _coll->getCollectionPtr()->getCursor(_opCtx, _state->forward);
    }

    if (_minRecordIdAccessor) {
        setMinRecordId();
    }
    if (_maxRecordIdAccessor) {
        setMaxRecordId();
    }

    if (_parallelChunks) {
        _parallelChunks->reset(_parallelId);
    }

    _firstGetNext = true;
    _hasScanEndRecordId = _state->forward ? !!_maxRecordIdAccessor : !!_minRecordIdAccessor;
    _havePassedScanEndRecordId = false;
}

void ScanStage::getNextHangFailPoint() {
    if (MONGO_unlikely(hangScanGetNext.shouldFail())) {
        hangScanGetNext.pauseWhileSet();
    }
}

void ScanStage::setMinRecordId() {
    auto [tag, val] = _minRecordIdAccessor->getViewOfValue();
    const auto msgTag = tag;
    tassert(7452101,
            str::stream() << "minRecordId is wrong type: " << msgTag,
            tag == value::TypeTags::RecordId);

    _minRecordId = *value::getRecordIdView(val);
}

void ScanStage::setMaxRecordId() {
    auto [tag, val] = _maxRecordIdAccessor->getViewOfValue();
    const auto msgTag = tag;
    tassert(7452102,
            str::stream() << "maxRecordId is wrong type: " << msgTag,
            tag == value::TypeTags::RecordId);

    _maxRecordId = *value::getRecordIdView(val);
}

template <typename Derived>
void ScanStageBaseImpl<Derived>::open(bool reOpen) {
    auto optTimer(getOptTimer(_opCtx));

    _commonStats.opens++;

    dassert(_opCtx);

    // Fast-path for handling the case where 'reOpen' is true.
    if (MONGO_likely(reOpen)) {
        dassert(_open && _coll && self()->getActiveCursor());
        self()->scanResetState(reOpen);
        return;
    }

    // If we reach here, 'reOpen' is false. That means this stage is either being opened for the
    // first time ever, or this stage is being opened for the first time after calling close().
    tassert(5071004, "first open to ScanStageBase but reOpen=true", !reOpen && !_open);
    tassert(5071005, "ScanStageBase is not open but has a cursor", !self()->getActiveCursor());
    tassert(12499903, "Expected collection to be an acquisition", _coll.has_value());

    if (_state->scanOpenCallback) {
        _state->scanOpenCallback(_opCtx, _coll->getCollectionPtr());
    }

    self()->scanResetState(reOpen);
    _open = true;
}

template <typename Derived>
ScanStageBaseImpl<Derived>::ScanStageBaseImpl(UUID collUuid,
                                              DatabaseName dbName,
                                              boost::optional<value::SlotId> recordSlot,
                                              boost::optional<value::SlotId> recordIdSlot,
                                              boost::optional<value::SlotId> snapshotIdSlot,
                                              boost::optional<value::SlotId> indexIdentSlot,
                                              boost::optional<value::SlotId> indexKeySlot,
                                              boost::optional<value::SlotId> indexKeyPatternSlot,
                                              std::vector<std::string> scanFieldNames,
                                              value::SlotVector scanFieldSlots,
                                              PlanYieldPolicySBE* yieldPolicy,
                                              PlanNodeId nodeId,
                                              ScanOpenCallback scanOpenCallback,
                                              bool forward,
                                              // Optional arguments:
                                              bool participateInTrialRunTracking,
                                              boost::optional<size_t> maxBatchSize)
    : ScanStageBase(collUuid,
                    dbName,
                    recordSlot,
                    recordIdSlot,
                    snapshotIdSlot,
                    indexIdentSlot,
                    indexKeySlot,
                    indexKeyPatternSlot,
                    scanFieldNames,
                    scanFieldSlots,
                    yieldPolicy,
                    nodeId,
                    scanOpenCallback,
                    forward,
                    // Optional arguments:
                    participateInTrialRunTracking,
                    maxBatchSize){};


template <typename Derived>
ScanStageBaseImpl<Derived>::ScanStageBaseImpl(std::shared_ptr<ScanStageBaseState> state,
                                              PlanYieldPolicySBE* yieldPolicy,
                                              PlanNodeId nodeId,
                                              bool participateInTrialRunTracking)
    : ScanStageBase(std::move(state), yieldPolicy, nodeId, participateInTrialRunTracking){};

ScanStage::ScanStage(UUID collUuid,
                     DatabaseName dbName,
                     boost::optional<value::SlotId> recordSlot,
                     boost::optional<value::SlotId> recordIdSlot,
                     boost::optional<value::SlotId> snapshotIdSlot,
                     boost::optional<value::SlotId> indexIdentSlot,
                     boost::optional<value::SlotId> indexKeySlot,
                     boost::optional<value::SlotId> indexKeyPatternSlot,
                     std::vector<std::string> scanFieldNames,
                     value::SlotVector scanFieldSlots,
                     boost::optional<value::SlotId> minRecordIdSlot,
                     boost::optional<value::SlotId> maxRecordIdSlot,
                     bool forward,
                     PlanYieldPolicySBE* yieldPolicy,
                     PlanNodeId nodeId,
                     ScanOpenCallback scanOpenCallback,
                     // Optional arguments:
                     bool participateInTrialRunTracking,
                     bool includeScanStartRecordId,
                     bool includeScanEndRecordId)
    : ScanStageBaseImpl(collUuid,
                        dbName,
                        recordSlot,
                        recordIdSlot,
                        snapshotIdSlot,
                        indexIdentSlot,
                        indexKeySlot,
                        indexKeyPatternSlot,
                        scanFieldNames,
                        scanFieldSlots,
                        yieldPolicy,
                        nodeId,
                        scanOpenCallback,
                        forward,
                        participateInTrialRunTracking),
      _includeScanStartRecordId(includeScanStartRecordId),
      _includeScanEndRecordId(includeScanEndRecordId),
      _maxRecordIdSlot(maxRecordIdSlot),
      _minRecordIdSlot(minRecordIdSlot) {}

/**
 * Constructor for clone(). Copies '_state' shared_ptr.
 */
ScanStage::ScanStage(std::shared_ptr<ScanStageBaseState> state,
                     PlanYieldPolicySBE* yieldPolicy,
                     PlanNodeId nodeId,
                     boost::optional<value::SlotId> minRecordIdSlot,
                     boost::optional<value::SlotId> maxRecordIdSlot,
                     bool participateInTrialRunTracking,
                     bool includeScanStartRecordId,
                     bool includeScanEndRecordId,
                     std::shared_ptr<ParallelScanChunks> parallelChunks,
                     size_t parallelId)
    : ScanStageBaseImpl(std::move(state), yieldPolicy, nodeId, participateInTrialRunTracking),
      _includeScanStartRecordId(includeScanStartRecordId),
      _includeScanEndRecordId(includeScanEndRecordId),
      _maxRecordIdSlot(maxRecordIdSlot),
      _minRecordIdSlot(minRecordIdSlot),
      _parallelChunks(std::move(parallelChunks)),
      _parallelId(parallelId) {}  // ScanStageBaseImpl constructor for clone()

std::vector<std::unique_ptr<PlanStage>> ScanStage::cloneForParallelExecution(CompileCtx& ctx,
                                                                             size_t dop) const {
    std::vector<std::unique_ptr<PlanStage>> clones;
    auto chunks = ParallelScanChunks::make(ctx, _opCtx, _state->collUuid, _state->forward, dop);
    if (!chunks) {
        return clones;
    }
    for (size_t i = 0; i < dop; i++) {
        clones.push_back(std::make_unique<ScanStage>(_state,
                                                     _yieldPolicy,
                                                     _commonStats.nodeId,
                                                     _minRecordIdSlot,
                                                     _maxRecordIdSlot,
                                                     participateInTrialRunTracking(),
                                                     _includeScanStartRecordId,
                                                     _includeScanEndRecordId,
                                                     chunks,
                                                     i));
    }

    return clones;
}

std::unique_ptr<PlanStage> ScanStage::clone() const {
    return std::make_unique<ScanStage>(_state,
                                       _yieldPolicy,
                                       _commonStats.nodeId,
                                       _minRecordIdSlot,
                                       _maxRecordIdSlot,
                                       participateInTrialRunTracking(),
                                       _includeScanStartRecordId,
                                       _includeScanEndRecordId,
                                       nullptr);
}

boost::optional<Record> ScanStage::getNextInternal() {
    if (MONGO_unlikely(_parallelChunks)) {
        return getNextInternalParallel();
    }
    // Optimized so the most common case has as short a codepath as possible.
    // '_minRecordIdAccessor' and/or '_maxRecordIdAccessor' mean we are doing a bounded scan on
    // a clustered collection, and we will do a seek() to the start bound on the first call.
    // - If the bound(s) came in via an expression, we are to assume both bounds are inclusive.
    //   A FilterStage above this stage will exist to filter out any that are really exclusive.
    // - If the bound(s) came in via the "min" and/or "max" keywords, this stage must enforce
    //   them directly as there may be no FilterStage above it. In this case the start bound is
    //   always inclusive, so the logic is unchanged, but the end bound is always exclusive, so
    //   we use '_includeScanEndRecordId' to indicate this for scan termination.
    boost::optional<Record> nextRecord;
    if (!_firstGetNext) {
        nextRecord = _cursor->next();
    } else {
        _firstGetNext = false;
        if (_minRecordIdAccessor && _state->forward) {
            // The range may be exclusive of the start record.
            nextRecord = _cursor->seek(_minRecordId,
                                       _includeScanStartRecordId
                                           ? SeekableRecordCursor::BoundInclusion::kInclude
                                           : SeekableRecordCursor::BoundInclusion::kExclude);
        } else if (_maxRecordIdAccessor && !_state->forward) {
            nextRecord = _cursor->seek(_maxRecordId,
                                       _includeScanStartRecordId
                                           ? SeekableRecordCursor::BoundInclusion::kInclude
                                           : SeekableRecordCursor::BoundInclusion::kExclude);
        } else {
            nextRecord = _cursor->next();
        }
    }

    if (!nextRecord) {
        return boost::none;
    }

    // End-bound check (only relevant when the caller cares about the recordId slot, which is what
    // gates the bound enforcement on the original single-range code path).
    if (_state->recordIdSlot && _hasScanEndRecordId) {
        if (_includeScanEndRecordId) {
            _havePassedScanEndRecordId =
                _state->forward ? (nextRecord->id > _maxRecordId) : (nextRecord->id < _minRecordId);
        } else {
            _havePassedScanEndRecordId = _state->forward ? (nextRecord->id >= _maxRecordId)
                                                         : (nextRecord->id <= _minRecordId);
        }
        if (_havePassedScanEndRecordId) {
            ++_specificStats.numReads;
            return boost::none;
        }
    }

    return nextRecord;
}

boost::optional<Record> ScanStage::getNextInternalParallel() {
    boost::optional<Record> nextRecord;
    while (true) {
        if (!_firstGetNext) {
            nextRecord = _cursor->next();
        } else {
            _firstGetNext = false;

            auto chunk = _parallelChunks->nextChunk(_parallelId);
            if (!chunk) {
                // Every chunk of the collection has been claimed by some thread.
                return boost::none;
            }
            RecordId includedLowerBound;
            std::tie(includedLowerBound, _excludedHigherBound) = *chunk;

            if (_minRecordIdAccessor && _state->forward) {
                if (includedLowerBound > _minRecordId) {
                    // Check if we just ended the chunk coming right before this one, in this case
                    // we are already on the correct record and we can avoid the seek operation.
                    if (!nextRecord || nextRecord->id != includedLowerBound) {
                        nextRecord = _cursor->seek(includedLowerBound,
                                                   SeekableRecordCursor::BoundInclusion::kInclude);
                    }
                } else {
                    // The range may be exclusive of the start record.
                    nextRecord = _cursor->seek(
                        _minRecordId,
                        _includeScanStartRecordId ? SeekableRecordCursor::BoundInclusion::kInclude
                                                  : SeekableRecordCursor::BoundInclusion::kExclude);
                }
            } else if (_maxRecordIdAccessor && !_state->forward) {
                if (includedLowerBound < _maxRecordId) {
                    // Check if we just ended the chunk coming right before this one, in this case
                    // we are already on the correct record and we can avoid the seek operation.
                    if (!nextRecord || nextRecord->id != includedLowerBound) {
                        nextRecord = _cursor->seek(includedLowerBound,
                                                   SeekableRecordCursor::BoundInclusion::kInclude);
                    }
                } else {
                    nextRecord = _cursor->seek(
                        _maxRecordId,
                        _includeScanStartRecordId ? SeekableRecordCursor::BoundInclusion::kInclude
                                                  : SeekableRecordCursor::BoundInclusion::kExclude);
                }
            } else {
                // Check if we just ended the chunk coming right before this one, in this case
                // we are already on the correct record and we can avoid the seek operation.
                if (!nextRecord || nextRecord->id != includedLowerBound) {
                    nextRecord = _cursor->seek(includedLowerBound,
                                               SeekableRecordCursor::BoundInclusion::kInclude);
                }
            }
        }

        if (!nextRecord || (_state->forward && nextRecord->id >= _excludedHigherBound) ||
            (!_state->forward && nextRecord->id <= _excludedHigherBound)) {
            // Done with this chunk; claim the next one and carry on from its lower bound.
            _firstGetNext = true;
            continue;
        }

        // End-bound check (only relevant when the caller cares about the recordId slot, which is
        // what gates the bound enforcement on the original single-range code path).
        if (_state->recordIdSlot && _hasScanEndRecordId) {
            if (_includeScanEndRecordId) {
                _havePassedScanEndRecordId = _state->forward ? (nextRecord->id > _maxRecordId)
                                                             : (nextRecord->id < _minRecordId);
            } else {
                _havePassedScanEndRecordId = _state->forward ? (nextRecord->id >= _maxRecordId)
                                                             : (nextRecord->id <= _minRecordId);
            }
            if (_havePassedScanEndRecordId) {
                ++_specificStats.numReads;
                // Done with this chunk; claim the next one and carry on from its lower bound.
                _firstGetNext = true;
                continue;
            }
        }

        return nextRecord;
    }
}

void ScanStageBase::closeShared() {
    auto optTimer(getOptTimer(_opCtx));

    trackClose();
    _indexCatalogEntryMap.clear();
    _open = false;
}

void ScanStage::close() {
    closeShared();
    _cursor.reset();
}

void ScanStage::prepare(CompileCtx& ctx) {
    prepareShared(ctx);

    if (_minRecordIdSlot) {
        _minRecordIdAccessor = ctx.getAccessor(*_minRecordIdSlot);
    }

    if (_maxRecordIdSlot) {
        _maxRecordIdAccessor = ctx.getAccessor(*_maxRecordIdSlot);
    }
}

std::unique_ptr<PlanStageStats> ScanStage::getStats(bool includeDebugInfo) const {
    auto ret = std::make_unique<PlanStageStats>(_commonStats);
    ret->specific = std::make_unique<ScanStats>(_specificStats);

    if (includeDebugInfo) {
        BSONObjBuilder bob;
        getStatsShared(bob);
        if (_minRecordIdSlot) {
            bob.appendNumber("minRecordIdSlot", static_cast<long long>(*_minRecordIdSlot));
        }
        if (_maxRecordIdSlot) {
            bob.appendNumber("maxRecordIdSlot", static_cast<long long>(*_maxRecordIdSlot));
        }
        ret->debugInfo = bob.obj();
    }
    return ret;
}

void ScanStage::doDebugPrint(std::vector<DebugPrinter::Block>& ret,
                             DebugPrintInfo& debugPrintInfo) const {
    bool first = true;
    if (_minRecordIdSlot) {
        DebugPrinter::addIdentifier(ret, _minRecordIdSlot.value());
        ret.emplace_back("=");
        DebugPrinter::addKeyword(ret, "minRecordId");
        first = false;
    }
    if (_maxRecordIdSlot) {
        if (!first) {
            ret.emplace_back(DebugPrinter::Block("`,"));
        }
        DebugPrinter::addIdentifier(ret, _maxRecordIdSlot.value());
        ret.emplace_back("=");
        DebugPrinter::addKeyword(ret, "maxRecordId");
    }
    debugPrintShared(ret);
    ret.emplace_back(_state->forward ? "forward" : "reverse");
}

const SpecificStats* ScanStageBase::getSpecificStats() const {
    return &_specificStats;
}

size_t ScanStageBase::estimateCompileTimeSize() const {
    size_t size = sizeof(*this);
    size += size_estimator::estimate(_state->scanFieldNames.getUnderlyingVector());
    size += size_estimator::estimate(_state->scanFieldNames.getUnderlyingMap());
    size += size_estimator::estimate(_state->scanFieldSlots);
    size += size_estimator::estimate(_specificStats);
    return size;
}
}  // namespace sbe
}  // namespace mongo

template class mongo::sbe::ScanStageBaseImpl<mongo::sbe::ScanStage>;
template class mongo::sbe::ScanStageBaseImpl<mongo::sbe::MultiRangeClusteredScanStage>;
template class mongo::sbe::ScanStageBaseImpl<mongo::sbe::RandomScanStage>;
template class mongo::sbe::ScanStageBaseImpl<mongo::sbe::GenericScanStage>;
