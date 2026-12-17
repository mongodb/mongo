// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/sbe/stages/virtual_scan.h"

#include "mongo/db/exec/sbe/expressions/compile_ctx.h"
#include "mongo/db/exec/sbe/values/value_printer.h"

namespace mongo {

MONGO_FAIL_POINT_DEFINE(hangVirtualScan);

namespace sbe {
using namespace std::literals::string_view_literals;
VirtualScanStage::VirtualScanStage(PlanNodeId planNodeId,
                                   value::SlotId out,
                                   value::TagValueMaybeOwned arr,
                                   PlanYieldPolicySBE* yieldPolicy,
                                   bool participateInTrialRunTracking)
    : PlanStage("virtualscan"sv, yieldPolicy, planNodeId, participateInTrialRunTracking),
      _outField(out),
      _arr(std::move(arr)) {
    tassert(11094700, "expect arr parameter to be an array", value::isArray(_arr.tag()));
}

std::unique_ptr<PlanStage> VirtualScanStage::clone() const {
    return std::make_unique<VirtualScanStage>(_commonStats.nodeId,
                                              _outField,
                                              _arr.getOwnedCopy(),
                                              _yieldPolicy,
                                              participateInTrialRunTracking());
}

std::vector<std::unique_ptr<PlanStage>> VirtualScanStage::cloneForParallelExecution(
    CompileCtx& ctx, size_t dop) const {
    if (dop < 2) {
        return {};
    }
    size_t count = 0;
    for (value::ArrayEnumerator counter(_arr.tag(), _arr.value()); !counter.atEnd();
         counter.advance()) {
        ++count;
    }

    if (count < dop) {
        return {};
    }

    // Split the array as evenly as possible: the first 'count % dop' chunks get one extra
    // element.
    const size_t baseChunkSize = count / dop;
    const size_t numLargerChunks = count % dop;

    std::vector<std::unique_ptr<PlanStage>> result;
    result.reserve(dop);

    value::ArrayEnumerator enumerator(_arr.tag(), _arr.value());
    for (size_t i = 0; i < dop; ++i) {
        const size_t chunkSize = baseChunkSize + (i < numLargerChunks ? 1 : 0);

        value::TagValueOwned chunk = value::TagValueOwned::fromRaw(value::makeNewArray());
        auto* chunkArray = value::getArrayView(chunk.value());
        chunkArray->reserve(chunkSize);

        for (size_t j = 0; j < chunkSize; ++j) {
            auto view = enumerator.getViewOfValue();
            chunkArray->push_back_raw(value::copyValue(view.tag, view.value));
            enumerator.advance();
        }

        result.emplace_back(std::make_unique<VirtualScanStage>(_commonStats.nodeId,
                                                               _outField,
                                                               std::move(chunk),
                                                               _yieldPolicy,
                                                               participateInTrialRunTracking()));
    }

    return result;
}

void VirtualScanStage::prepare(CompileCtx& ctx) {
    _outFieldOutputAccessor = std::make_unique<value::ViewOfValueAccessor>();
}

value::SlotAccessor* VirtualScanStage::getAccessor(sbe::CompileCtx& ctx, sbe::value::SlotId slot) {
    if (_outField == slot) {
        return _outFieldOutputAccessor.get();
    }
    return ctx.getAccessor(slot);
}

void VirtualScanStage::open(bool reOpen) {
    auto optTimer(getOptTimer(_opCtx));

    _values.clear();

    value::ArrayEnumerator enumerator(_arr.tag(), _arr.value());
    while (!enumerator.atEnd()) {
        auto view = enumerator.getViewOfValue();
        _values.emplace_back(value::TagValueOwned::fromRaw(value::copyValue(view.tag, view.value)));
        enumerator.advance();
    }
    _releaseIndex = 0;
    _index = 0;

    _commonStats.opens++;
}

PlanState VirtualScanStage::getNext() {
    auto optTimer(getOptTimer(_opCtx));

    if (MONGO_unlikely(hangVirtualScan.shouldFail())) {
        hangVirtualScan.pauseWhileSet(_opCtx);
    }

    checkForInterruptAndYield(_opCtx);

    if (_index >= _values.size()) {
        return trackPlanState(PlanState::IS_EOF);
    }

    _outFieldOutputAccessor->reset(_values[_index].tag(), _values[_index].value());
    _index++;

    // Depends on whether the last call was to getNext() or open()/doSaveState().
    tassert(11093511,
            "Unexpected value of releaseIndex",
            _releaseIndex == _index - 1 || _releaseIndex == _index - 2);

    // We don't want to release at _index-1, since this is the data we're in the process of
    // returning, but data at any prior index is allowed to be freed.
    if (_releaseIndex == _index - 2) {
        auto released = std::move(_values.at(_releaseIndex));
        _releaseIndex++;
    }

    return trackPlanState(PlanState::ADVANCED);
}

void VirtualScanStage::close() {
    auto optTimer(getOptTimer(_opCtx));

    trackClose();
}

std::unique_ptr<PlanStageStats> VirtualScanStage::getStats(bool includeDebugInfo) const {
    auto ret = std::make_unique<PlanStageStats>(_commonStats);
    return ret;
}

const SpecificStats* VirtualScanStage::getSpecificStats() const {
    return nullptr;
}

void VirtualScanStage::doDebugPrint(std::vector<DebugPrinter::Block>& ret,
                                    DebugPrintInfo& debugPrintInfo) const {
    auto debugPrintValue = [](value::TypeTags tag, value::Value val) {
        std::stringstream ss;
        value::ValuePrinters::make(
            ss, PrintOptions().useTagForAmbiguousValues(true).normalizeOutput(true))
            .writeValueToStream(tag, val);

        std::vector<DebugPrinter::Block> blocks;
        blocks.emplace_back(ss.str());
        return blocks;
    };

    DebugPrinter::addIdentifier(ret, _outField);

    ret.emplace_back("{`");
    DebugPrinter::addBlocks(ret, debugPrintValue(_arr.tag(), _arr.value()));
    ret.emplace_back("`}");
}

size_t VirtualScanStage::estimateCompileTimeSize() const {
    return sizeof(*this);
}

void VirtualScanStage::doSaveState() {
    for (; _releaseIndex < _index; ++_releaseIndex) {
        auto released = std::move(_values.at(_releaseIndex));
    }
}
}  // namespace sbe
}  // namespace mongo
