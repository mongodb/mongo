// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/sbe/stages/agg_accumulator.h"

#include "mongo/db/exec/sbe/size_estimator.h"
#include "mongo/db/exec/sbe/values/value_size.h"
#include "mongo/util/assert_util.h"

#include <cstdint>
#include <memory>
#include <utility>

namespace mongo::sbe {
namespace {

value::TagValueView countResult(uint64_t count) {
    if (std::in_range<int32_t>(count)) {
        return value::TagValueView::numberInt32(static_cast<int32_t>(count));
    }
    if (std::in_range<int64_t>(count)) {
        return value::TagValueView::numberInt64(static_cast<int64_t>(count));
    }
    return value::TagValueView::numberDouble(static_cast<double>(count));
}

value::TagValueOwned moveArrayToValue(value::Array&& array) {
    auto values = std::make_unique<value::Array>(std::move(array));
    return value::TagValueOwned::fromRaw(value::TypeTags::Array,
                                         value::bitcastFrom<value::Array*>(values.release()));
}

size_t arrayHeapMemUsage(const value::Array& array, size_t valuesSize) {
    const auto& values = array.values();
    const auto bufferBytes = values.capacity() * sizeof(std::pair<value::TypeTags, value::Value>);
    const auto inlineValueBytes = values.size() * (sizeof(value::TypeTags) + sizeof(value::Value));
    const auto payloadBytes = valuesSize - inlineValueBytes;
    return bufferBytes + payloadBytes;
}

}  // namespace

CompactStateLayout buildLayout(const std::vector<std::unique_ptr<AggAccumulator>>& accumulators) {
    CompactStateLayout layout;
    for (auto&& accumulator : accumulators) {
        accumulator->addState(layout);
    }
    return layout;
}

void AggAccumulator::prepare(CompileCtx& ctx) {
    if (_inputExpr) {
        _inputCode = _inputExpr->compile(ctx);
    }
}

value::TagValueMaybeOwned AggAccumulator::runInput(vm::ByteCode& bytecode,
                                                   Interruptible* interruptible) const {
    return bytecode.run(_inputCode.get(), interruptible);
}

size_t AggAccumulator::estimateSizeWithInput(size_t objectSize) const {
    return objectSize + size_estimator::estimate(_inputExpr);
}

std::vector<DebugPrinter::Block> AggAccumulator::debugPrint() const {
    std::vector<DebugPrinter::Block> blocks;
    DebugPrinter::addKeyword(blocks, getDebugName());
    blocks.emplace_back("`(`");
    if (_inputExpr) {
        DebugPrinter::addBlocks(blocks, _inputExpr->debugPrint());
    }
    blocks.emplace_back("`)");
    return blocks;
}

void CompactSumHashAggAccumulatorBase::accumulateState(vm::ByteCode& bytecode,
                                                       value::DoubleDoubleSumState& state,
                                                       Interruptible* interruptible) const {
    auto input = runInput(bytecode, interruptible);
    state.add(input.tag(), input.value());
}

value::TagValueMaybeOwned CompactSumHashAggAccumulatorTerminal::finalizeState(
    value::DoubleDoubleSumState& state) const {
    return state.finalize();
}

value::TagValueOwned CompactSumHashAggAccumulatorBase::serializePartialState(
    const value::DoubleDoubleSumState& state) const {
    auto partial =
        value::TagValueOwned::fromRaw(vm::ByteCode::genericInitializeDoubleDoubleSumState());
    state.write(*value::getArrayViewChecked(partial));
    return partial;
}

void CompactSumHashAggAccumulatorBase::mergePartialState(value::DoubleDoubleSumState& state,
                                                         value::TagValueView partial) const {
    auto stateArray = serializePartialState(state);
    vm::ByteCode::aggMergeDoubleDoubleSumsImpl(
        value::getArrayViewChecked(stateArray), partial.tag, partial.value);
    state = value::DoubleDoubleSumState::read(*value::getArrayViewChecked(stateArray));
}

value::TagValueMaybeOwned CompactSumHashAggAccumulatorPartial::finalizeState(
    value::DoubleDoubleSumState& state) const {
    auto sumArray = serializePartialState(state);
    return vm::ByteCode::builtinDoubleDoublePartialSumFinalizeImpl(sumArray.tag(),
                                                                   sumArray.value());
}

value::TagValueOwned CompactCountHashAggAccumulatorBase::serializePartialState(
    const uint64_t& count) const {
    // This internal partial preserves all uint64_t bits, rather than the finalized numeric
    // representation, which becomes a potentially rounded double above INT64_MAX.
    return value::TagValueOwned::numberInt64(value::bitcastTo<int64_t>(count));
}

void CompactCountHashAggAccumulatorBase::mergePartialState(uint64_t& count,
                                                           value::TagValueView partial) const {
    tassert(14181500,
            "Expected partial result for compact count to be an int64 bit pattern",
            partial.tag == value::TypeTags::NumberInt64);
    count += value::bitcastTo<uint64_t>(partial.value);
}

value::TagValueMaybeOwned CompactCountHashAggAccumulatorTerminal::finalizeState(
    uint64_t& count) const {
    return value::TagValueMaybeOwned{countResult(count)};
}

value::TagValueMaybeOwned CompactCountHashAggAccumulatorPartial::finalizeState(
    uint64_t& count) const {
    auto [tag, val] = countResult(count);
    return vm::ByteCode::builtinDoubleDoublePartialSumFinalizeImpl(tag, val);
}

void CompactFirstHashAggAccumulator::accumulateState(vm::ByteCode& bytecode,
                                                     CompactFirstState& state,
                                                     Interruptible* interruptible) const {
    if (state.value.tag() != value::TypeTags::Nothing) {
        return;
    }
    auto input = runInput(bytecode, interruptible);
    if (input.tag() == value::TypeTags::Nothing) {
        state.value = value::TagValueOwned::null();
        return;
    }
    state.value = input.moveToOwned();
}

value::TagValueMaybeOwned CompactFirstHashAggAccumulator::finalizeState(
    CompactFirstState& state) const {
    return value::TagValueMaybeOwned{std::move(state.value)};
}

value::TagValueOwned CompactFirstHashAggAccumulator::serializePartialState(
    const CompactFirstState& state) const {
    return state.value.copy();
}

void CompactFirstHashAggAccumulator::mergePartialState(CompactFirstState& state,
                                                       value::TagValueView partial) const {
    if (state.value.tag() == value::TypeTags::Nothing) {
        state.value = partial.copy();
    }
}

size_t CompactFirstHashAggAccumulator::stateHeapMemUsage(const CompactFirstState& state) const {
    constexpr size_t kInlineSize = sizeof(value::TypeTags) + sizeof(value::Value);
    // The inline (tag, value) pair is already part of the group's buffer. Remove to only count
    // the out of line payload.
    return value::getApproximateSize(state.value.tag(), state.value.value()) - kInlineSize;
}

void CompactLastHashAggAccumulator::accumulateState(vm::ByteCode& bytecode,
                                                    CompactLastState& state,
                                                    Interruptible* interruptible) const {
    auto input = runInput(bytecode, interruptible);
    if (input.tag() == value::TypeTags::Nothing) {
        state.value = value::TagValueOwned::null();
        return;
    }
    state.value = input.moveToOwned();
}

value::TagValueMaybeOwned CompactLastHashAggAccumulator::finalizeState(
    CompactLastState& state) const {
    return value::TagValueMaybeOwned{std::move(state.value)};
}

value::TagValueOwned CompactLastHashAggAccumulator::serializePartialState(
    const CompactLastState& state) const {
    return state.value.copy();
}

void CompactLastHashAggAccumulator::mergePartialState(CompactLastState& state,
                                                      value::TagValueView partial) const {
    if (partial.tag != value::TypeTags::Nothing) {
        state.value = partial.copy();
    }
}

size_t CompactLastHashAggAccumulator::stateHeapMemUsage(const CompactLastState& state) const {
    constexpr size_t kInlineSize = sizeof(value::TypeTags) + sizeof(value::Value);
    // The inline (tag, value) pair is already part of the group's buffer. Remove to only count
    // the out of line payload.
    return value::getApproximateSize(state.value.tag(), state.value.value()) - kInlineSize;
}

template <CompactMinMaxSense Sense>
void CompactMinMaxHashAggAccumulator<Sense>::prepare(CompileCtx& ctx) {
    AggAccumulator::prepare(ctx);
    _collatorAccessor = _collatorSlot ? ctx.getAccessor(*_collatorSlot) : nullptr;
}

template <CompactMinMaxSense Sense>
void CompactMinMaxHashAggAccumulator<Sense>::accumulateState(vm::ByteCode& bytecode,
                                                             CompactMinMaxState& state,
                                                             Interruptible* interruptible) const {
    updateState(state, runInput(bytecode, interruptible));
}

template <CompactMinMaxSense Sense>
void CompactMinMaxHashAggAccumulator<Sense>::updateState(CompactMinMaxState& state,
                                                         value::TagValueMaybeOwned input) const {
    if (value::isNullish(input.tag())) {
        return;
    }

    const CollatorInterface* collator = nullptr;
    if (_collatorAccessor) {
        auto [tag, val] = _collatorAccessor->getViewOfValue();
        if (tag != value::TypeTags::collator) {
            return;
        }
        collator = value::getCollatorView(val);
    }

    if (state.value.tag() != value::TypeTags::Nothing) {
        auto [tag, val] = value::compareValue(
            state.value.tag(), state.value.value(), input.tag(), input.value(), collator);
        if (tag == value::TypeTags::NumberInt32) {
            const auto cmp = value::bitcastTo<int32_t>(val);
            if (Sense == CompactMinMaxSense::kMin ? cmp < 0 : cmp > 0) {
                return;
            }
        }
    }
    state.value = input.moveToOwned();
}

template <CompactMinMaxSense Sense>
value::TagValueMaybeOwned CompactMinMaxHashAggAccumulator<Sense>::finalizeState(
    CompactMinMaxState& state) const {
    if (state.value.tag() == value::TypeTags::Nothing) {
        return value::TagValueMaybeOwned{value::TagValueView::null()};
    }
    return value::TagValueMaybeOwned{std::move(state.value)};
}

template <CompactMinMaxSense Sense>
value::TagValueOwned CompactMinMaxHashAggAccumulator<Sense>::serializePartialState(
    const CompactMinMaxState& state) const {
    return state.value.copy();
}

template <CompactMinMaxSense Sense>
void CompactMinMaxHashAggAccumulator<Sense>::mergePartialState(CompactMinMaxState& state,
                                                               value::TagValueView partial) const {
    updateState(state, value::TagValueMaybeOwned{partial});
}

template <CompactMinMaxSense Sense>
size_t CompactMinMaxHashAggAccumulator<Sense>::stateHeapMemUsage(
    const CompactMinMaxState& state) const {
    constexpr size_t kInlineSize = sizeof(value::TypeTags) + sizeof(value::Value);
    return value::getApproximateSize(state.value.tag(), state.value.value()) - kInlineSize;
}

template class CompactMinMaxHashAggAccumulator<CompactMinMaxSense::kMin>;
template class CompactMinMaxHashAggAccumulator<CompactMinMaxSense::kMax>;

void CompactPushHashAggAccumulator::accumulateState(vm::ByteCode& bytecode,
                                                    CompactPushState& state,
                                                    Interruptible* interruptible) const {
    auto input = runInput(bytecode, interruptible);
    vm::ByteCode::addToArrayCapped(state.values, state.valuesSize, std::move(input), _sizeCap);
}

value::TagValueMaybeOwned CompactPushHashAggAccumulator::finalizeState(
    CompactPushState& state) const {
    auto result = moveArrayToValue(std::move(state.values));
    state.valuesSize = 0;
    return result;
}

size_t CompactPushHashAggAccumulator::stateHeapMemUsage(const CompactPushState& state) const {
    return arrayHeapMemUsage(state.values, state.valuesSize);
}

value::TagValueOwned CompactPushHashAggAccumulator::serializePartialState(
    const CompactPushState& state) const {
    return value::TagValueOwned::fromRaw(value::makeCopyArray(state.values));
}

void CompactPushHashAggAccumulator::mergePartialState(CompactPushState& state,
                                                      value::TagValueView partial) const {
    tassert(14181501,
            "Expected partial result for compact push to be an array.",
            partial.tag == value::TypeTags::Array);
    for (const auto& [tag, val] : value::getArrayView(partial.value)->values()) {
        // Use the same logic as accumulation to compute the size, so the size cap applies to the
        // complete result, not each merged segment independently.
        vm::ByteCode::addToArrayCapped(state.values,
                                       state.valuesSize,
                                       value::TagValueMaybeOwned{value::TagValueView{tag, val}},
                                       _sizeCap);
    }
}

}  // namespace mongo::sbe
