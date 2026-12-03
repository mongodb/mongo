// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/sbe/stages/streaming_agg.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/exec/sbe/size_estimator.h"
#include "mongo/db/exec/sbe/values/value.h"

#include <iterator>
#include <string_view>
#include <utility>

namespace mongo::sbe {
using namespace std::literals::string_view_literals;

StreamingAggStage::StreamingAggStage(std::unique_ptr<PlanStage> input,
                                     value::SlotVector keySlots,
                                     value::SlotVector keyOutSlots,
                                     value::SlotVector clusterKeySlots,
                                     boost::optional<value::SlotId> collatorSlot,
                                     std::vector<std::unique_ptr<AggAccumulator>> accumulators,
                                     PlanNodeId planNodeId,
                                     bool participateInTrialRunTracking)
    : PlanStage("streaming_group"sv,
                /*yieldPolicy=*/nullptr,
                planNodeId,
                participateInTrialRunTracking),
      _keySlots(std::move(keySlots)),
      _keyOutSlots(std::move(keyOutSlots)),
      _clusterKeySlots(std::move(clusterKeySlots)),
      _collatorSlot(collatorSlot),
      _accumulatorList(std::move(accumulators)),
      _groups(buildLayout(_accumulatorList)) {
    tassert(13625700,
            "clusterKeySlots must hold one slot per key slot",
            _clusterKeySlots.size() == _keySlots.size());
    tassert(13907900,
            "keyOutSlots must hold one slot per key slot",
            _keyOutSlots.size() == _keySlots.size());
    size_t clusteredGroupKeys = 0;
    for (size_t i = 0; i < _keySlots.size(); ++i) {
        if (_keySlots[i] != _clusterKeySlots[i]) {
            ++clusteredGroupKeys;
        }
    }
    tassert(
        13625701, "Too many clustered group keys", clusteredGroupKeys <= kMaxClusteredGroupKeys);
    _noClustering = clusteredGroupKeys == 0;

    _children.emplace_back(std::move(input));
}

std::unique_ptr<PlanStage> StreamingAggStage::clone() const {
    std::vector<std::unique_ptr<AggAccumulator>> accumulators;
    accumulators.reserve(_accumulatorList.size());
    for (const auto& accumulator : _accumulatorList) {
        accumulators.emplace_back(accumulator->clone());
    }

    return std::make_unique<StreamingAggStage>(_children[0]->clone(),
                                               _keySlots,
                                               _keyOutSlots,
                                               _clusterKeySlots,
                                               _collatorSlot,
                                               std::move(accumulators),
                                               _commonStats.nodeId,
                                               participateInTrialRunTracking());
}

void StreamingAggStage::prepare(CompileCtx& ctx) {
    _bytecode = ctx.getByteCode();
    _children[0]->prepare(ctx);

    if (_collatorSlot) {
        _collatorAccessor = getAccessor(ctx, *_collatorSlot);
        tassert(11200200,
                "collator accessor should exist if collator slot provided to StreamingAggStage",
                _collatorAccessor != nullptr);
    }

    // Cluster key slots may repeat a group-by slot id, so they only need to be unique among
    // themselves.
    value::SlotSet dupCheck;
    auto throwIfDupSlot = [&dupCheck](value::SlotId slot) {
        auto [_, inserted] = dupCheck.emplace(slot);
        tassert(11200201, "Duplicate slot id", inserted);
    };
    value::SlotSet clusteredDupCheck;
    auto throwIfDupClusteredSlot = [&clusteredDupCheck](value::SlotId slot) {
        auto [_, inserted] = clusteredDupCheck.emplace(slot);
        tassert(13625703, "Duplicate cluster key slot id", inserted);
    };

    _outKeyAccessors.reserve(_keySlots.size());
    for (size_t i = 0; i < _keySlots.size(); ++i) {
        auto keySlot = _keySlots[i];
        throwIfDupSlot(keySlot);
        throwIfDupSlot(_keyOutSlots[i]);
        throwIfDupClusteredSlot(_clusterKeySlots[i]);
        _inKeyAccessors.emplace_back(_children[0]->getAccessor(ctx, keySlot));
        _clusteredInKeyAccessors.emplace_back(_children[0]->getAccessor(ctx, _clusterKeySlots[i]));
        _outKeyAccessors.emplace_back(_emitGroup, i);
        _outAccessors[_keyOutSlots[i]] = &_outKeyAccessors.back();
    }

    _outAggAccessors.reserve(_accumulatorList.size());
    for (size_t i = 0; i < _accumulatorList.size(); ++i) {
        auto& accumulator = _accumulatorList[i];
        throwIfDupSlot(accumulator->getOutSlot());

        _outAggAccessors.emplace_back();
        _outAccessors[accumulator->getOutSlot()] = &_outAggAccessors.back();

        ctx.root = this;
        accumulator->prepare(ctx);
    }

    _compiled = true;
}

value::SlotAccessor* StreamingAggStage::getAccessor(CompileCtx& ctx, value::SlotId slot) {
    if (_compiled) {
        if (auto it = _outAccessors.find(slot); it != _outAccessors.end()) {
            return it->second;
        }
    } else {
        return _children[0]->getAccessor(ctx, slot);
    }
    return ctx.getAccessor(slot);
}

void StreamingAggStage::open(bool reOpen) {
    auto optTimer(getOptTimer(_opCtx));
    ++_commonStats.opens;

    _inGroupKey.resize(_keySlots.size());
    _inClusterKey.resize(_keySlots.size());
    _clusterKey.resize(_keySlots.size());
    _curGroup = _emitGroup = _emitEnd = GroupVector::iterator{};
    for (auto& accessor : _outAggAccessors) {
        accessor.reset();
    }
    if (_collatorAccessor) {
        auto [tag, collatorVal] = _collatorAccessor->getViewOfValue();
        uassert(
            11200202, "collatorSlot must be of collator type", tag == value::TypeTags::collator);
        _keyEq = value::MaterializedRowEq(value::getCollatorView(collatorVal));
    } else {
        _keyEq = value::MaterializedRowEq();
    }
    _groups.erase(_groups.begin(), _groups.end());

    _children[0]->open(reOpen);

    if (_children[0]->getNext() == PlanState::ADVANCED) {
        readInGroupKey();
        _curGroup = _groups.findOrInsert(_inGroupKey, _keyEq).first;
        if (!_noClustering) {
            readInClusterKey();
            storeClusterKey();
        }
        accumulate();
        _isEOF = false;
    } else {
        _isEOF = true;
    }
}

void StreamingAggStage::readInGroupKey() {
    for (size_t i = 0; i < _inKeyAccessors.size(); ++i) {
        auto keyView = _inKeyAccessors[i]->getViewOfValue();
        tassert(
            13857200, "Streaming group keys must never be arrays", !value::isArray(keyView.tag));
        _inGroupKey.reset(i, keyView);
    }
}

void StreamingAggStage::readInClusterKey() {
    for (size_t i = 0; i < _clusteredInKeyAccessors.size(); ++i) {
        _inClusterKey.reset(i, _clusteredInKeyAccessors[i]->getViewOfValue());
    }
}

void StreamingAggStage::storeClusterKey() {
    swap(_clusterKey, _inClusterKey);
    _clusterKey.makeOwned();
}

void StreamingAggStage::endCluster() {
    tassert(13625709,
            "All rows from previous cluster must be emitted before emitting next cluster",
            !isEmitting());

    _emitGroup = _groups.begin();

    // If the next cluster was read, only emit the range up to the new cluster.
    _emitEnd = _isEOF ? _groups.end() : _curGroup;

    tassert(13625710,
            "The next cluster's first group must follow the finished cluster's groups",
            _isEOF || _curGroup == std::prev(_groups.end()));

    tassert(13625702, "A finished cluster must produce at least one group.", isEmitting());

    finalizeEmitGroup();
}

bool StreamingAggStage::prepareGroup() {
    readInGroupKey();
    if (_keyEq(_curGroup->first, _inGroupKey)) {
        // Same group as the previous row
        return false;
    }

    // Change to another group, which may have already been seen in the current cluster.
    auto [group, inserted] = _groups.findOrInsert(_inGroupKey, _keyEq);
    _curGroup = group;
    if (!inserted) {
        // Previously seen group
        return false;
    }
    tassert(
        13625704, "Too many groups seen in a single cluster", _groups.size() <= kMaxParallelGroups);

    if (_noClustering) {
        // Every new group is a new cluster
        return true;
    }

    readInClusterKey();
    if (!_keyEq(_clusterKey, _inClusterKey)) {
        storeClusterKey();
        return true;
    }
    return false;
}

void StreamingAggStage::accumulate() {
    tassert(13625708, "Current group must reference an allocated value", _curGroup < _groups.end());
    for (const auto& accumulator : _accumulatorList) {
        accumulator->accumulate(*_bytecode, _curGroup->second, _opCtx);
    }
}

bool StreamingAggStage::emitNext() {
    if (!isEmitting()) {
        return false;
    }
    // Emit rows as long as there are values in [_emitGroup, _emitEnd)
    if (++_emitGroup == _emitEnd) {
        finishEmitting();
        return false;
    }
    finalizeEmitGroup();
    return true;
}

void StreamingAggStage::finalizeEmitGroup() {
    tassert(13865606, "Tried to finalize an invalid group.", _emitGroup != _emitEnd);
    for (size_t i = 0; i < _accumulatorList.size(); ++i) {
        _accumulatorList[i]->finalize(_emitGroup->second, _outAggAccessors[i]);
        _outAggAccessors[i].makeOwned();
    }
}

void StreamingAggStage::finishEmitting() {
    // Erase the emitted groups. If not at EOF, this moves the next cluster's first group to the
    // start of the vector.
    _groups.erase(_groups.begin(), _emitEnd);
    _curGroup = _groups.begin();
    _emitGroup = _emitEnd = GroupVector::iterator{};
}

PlanState StreamingAggStage::getNext() {
    auto optTimer(getOptTimer(_opCtx));
    checkForInterruptAndYield(_opCtx);

    // Emit all groups of a finished cluster before accumulating new values.
    if (emitNext()) {
        return trackPlanState(PlanState::ADVANCED);
    }

    if (MONGO_unlikely(_isEOF)) {
        return trackPlanState(PlanState::IS_EOF);
    }

    // Continue reading the current cluster until we either cross a cluster boundary or hit EOF.
    while (_children[0]->getNext() == PlanState::ADVANCED) {
        bool newCluster = prepareGroup();
        accumulate();
        if (newCluster) {
            endCluster();
            return trackPlanState(PlanState::ADVANCED);
        }
    }

    _isEOF = true;
    endCluster();
    return trackPlanState(PlanState::ADVANCED);
}

void StreamingAggStage::close() {
    auto optTimer(getOptTimer(_opCtx));
    trackClose();

    _isEOF = true;
    _clusterKey = value::MaterializedRow{};
    _inClusterKey = value::MaterializedRow{};
    _inGroupKey = value::MaterializedRow{};
    _groups.clear();
    _curGroup = _emitGroup = _emitEnd = GroupVector::iterator{};
    for (auto& accessor : _outAggAccessors) {
        accessor.reset();
    }

    _children[0]->close();
}

std::unique_ptr<PlanStageStats> StreamingAggStage::getStats(bool includeDebugInfo) const {
    auto ret = std::make_unique<PlanStageStats>(_commonStats);

    if (includeDebugInfo) {
        BSONObjBuilder bob;
        bob.append("keySlots", _keySlots.begin(), _keySlots.end());
        bob.append("keyOutSlots", _keyOutSlots.begin(), _keyOutSlots.end());
        bob.append("clusterKeySlots", _clusterKeySlots.begin(), _clusterKeySlots.end());
        if (_collatorSlot) {
            bob.appendNumber("collatorSlot", static_cast<long long>(*_collatorSlot));
        }
        ret->debugInfo = bob.obj();
    }

    ret->children.emplace_back(_children[0]->getStats(includeDebugInfo));
    return ret;
}

const SpecificStats* StreamingAggStage::getSpecificStats() const {
    return nullptr;
}

void StreamingAggStage::doDebugPrint(std::vector<DebugPrinter::Block>& ret,
                                     DebugPrintInfo& debugPrintInfo) const {
    ret.emplace_back(DebugPrinter::Block("[`"));
    for (size_t idx = 0; idx < _keySlots.size(); idx++) {
        if (idx) {
            ret.emplace_back(DebugPrinter::Block("`,"));
        }
        DebugPrinter::addIdentifier(ret, _keySlots[idx]);
    }
    ret.emplace_back(DebugPrinter::Block("`]"));

    ret.emplace_back(DebugPrinter::Block("[`"));
    for (size_t idx = 0; idx < _keySlots.size(); idx++) {
        if (idx) {
            ret.emplace_back(DebugPrinter::Block("`,"));
        }
        DebugPrinter::addIdentifier(ret, _keyOutSlots[idx]);
        ret.emplace_back("=");
        DebugPrinter::addIdentifier(ret, _keySlots[idx]);
    }
    ret.emplace_back(DebugPrinter::Block("`]"));

    ret.emplace_back(DebugPrinter::Block("clustered [`"));
    for (size_t idx = 0; idx < _clusterKeySlots.size(); idx++) {
        if (idx) {
            ret.emplace_back(DebugPrinter::Block("`,"));
        }
        DebugPrinter::addIdentifier(ret, _clusterKeySlots[idx]);
    }
    ret.emplace_back(DebugPrinter::Block("`]"));

    ret.emplace_back(DebugPrinter::Block("[`"));
    for (size_t idx = 0; idx < _accumulatorList.size(); idx++) {
        if (idx) {
            ret.emplace_back(DebugPrinter::Block("`,"));
        }

        const auto& accumulator = _accumulatorList[idx];
        DebugPrinter::addIdentifier(ret, accumulator->getOutSlot());
        ret.emplace_back(DebugPrinter::Block("="));
        DebugPrinter::addBlocks(ret, accumulator->debugPrint());
    }
    ret.emplace_back("`]");

    if (_collatorSlot) {
        ret.emplace_back(DebugPrinter::Block("collator"));
        DebugPrinter::addIdentifier(ret, *_collatorSlot);
    }

    DebugPrinter::addNewLine(ret);
    DebugPrinter::addBlocks(ret, _children[0]->debugPrint(debugPrintInfo));
}

size_t StreamingAggStage::estimateCompileTimeSize() const {
    size_t size = sizeof(*this);
    size += size_estimator::estimate(_children);
    size += size_estimator::estimate(_keySlots);
    size += size_estimator::estimate(_keyOutSlots);
    size += size_estimator::estimate(_clusterKeySlots);
    size += size_estimator::estimate(_accumulatorList);
    size += _groups.layout().heapSize();
    return size;
}
}  // namespace mongo::sbe
