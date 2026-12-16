// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/sbe/stages/agg_accumulator.h"

#include "mongo/db/exec/sbe/size_estimator.h"
#include "mongo/db/exec/sbe/values/value_size.h"
#include "mongo/util/assert_util.h"

#include <cstdint>
#include <memory>
#include <type_traits>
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

void CompactMinHashAggAccumulator::prepare(CompileCtx& ctx) {
    AggAccumulator::prepare(ctx);
    _collatorAccessor = _collatorSlot ? ctx.getAccessor(*_collatorSlot) : nullptr;
}

void CompactMinHashAggAccumulator::accumulateState(vm::ByteCode& bytecode,
                                                   CompactMinState& state,
                                                   Interruptible* interruptible) const {
    updateMin(state, runInput(bytecode, interruptible));
}

void CompactMinHashAggAccumulator::updateMin(CompactMinState& state,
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
        if (tag == value::TypeTags::NumberInt32 && value::bitcastTo<int32_t>(val) < 0) {
            return;
        }
    }
    // Match the VM's $min: when the values compare equal, keep the newer input.
    state.value = input.moveToOwned();
}

value::TagValueMaybeOwned CompactMinHashAggAccumulator::finalizeState(
    CompactMinState& state) const {
    if (state.value.tag() == value::TypeTags::Nothing) {
        return value::TagValueMaybeOwned{value::TagValueView::null()};
    }
    return value::TagValueMaybeOwned{std::move(state.value)};
}

value::TagValueOwned CompactMinHashAggAccumulator::serializePartialState(
    const CompactMinState& state) const {
    return state.value.copy();
}

void CompactMinHashAggAccumulator::mergePartialState(CompactMinState& state,
                                                     value::TagValueView partial) const {
    updateMin(state, value::TagValueMaybeOwned{partial});
}

size_t CompactMinHashAggAccumulator::stateHeapMemUsage(const CompactMinState& state) const {
    constexpr size_t kInlineSize = sizeof(value::TypeTags) + sizeof(value::Value);
    return value::getApproximateSize(state.value.tag(), state.value.value()) - kInlineSize;
}

void CompactPushHashAggAccumulator::accumulateState(vm::ByteCode& bytecode,
                                                    CompactPushState& state,
                                                    Interruptible* interruptible) const {
    auto input = runInput(bytecode, interruptible);
    vm::ByteCode::addToArrayCapped(state.values, state.valuesSize, std::move(input), _sizeCap);
}

value::TagValueMaybeOwned CompactPushHashAggAccumulator::finalizeState(
    CompactPushState& state) const {
    auto values = std::make_unique<value::Array>(std::move(state.values));
    state.valuesSize = 0;
    return value::TagValueOwned::fromRaw(value::TypeTags::Array,
                                         value::bitcastFrom<value::Array*>(values.release()));
}

size_t CompactPushHashAggAccumulator::stateHeapMemUsage(const CompactPushState& state) const {
    const auto& values = state.values.values();
    using Element = std::remove_cvref_t<decltype(values)>::value_type;
    static_assert(std::is_same_v<Element, std::pair<value::TypeTags, value::Value>>);
    constexpr size_t kInlineSize = sizeof(value::TypeTags) + sizeof(value::Value);
    return
        /* The vector's whole buffer, including unused capacity. */
        values.capacity() * sizeof(Element) +
        /* The approximate size of every element added so far, including the inline (tag, value)
           pair of each one. */
        state.valuesSize -
        /* Remove the inline (tag, value) pairs, which are already in the buffer counted above, so
           that only the out-of-line payload of each element is left. */
        values.size() * kInlineSize;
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
