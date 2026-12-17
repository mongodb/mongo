// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/exec/sbe/expressions/compile_ctx.h"
#include "mongo/db/exec/sbe/expressions/expression.h"
#include "mongo/db/exec/sbe/stages/compact_hash_agg_state.h"
#include "mongo/db/exec/sbe/util/debug_print.h"
#include "mongo/db/exec/sbe/values/double_double_sum_state.h"
#include "mongo/db/exec/sbe/values/slot.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/exec/sbe/vm/code_fragment.h"
#include "mongo/db/exec/sbe/vm/vm.h"
#include "mongo/util/interruptible.h"
#include "mongo/util/modules.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include <boost/optional.hpp>

namespace mongo::sbe {

/**
 * Base class for compact SBE $group accumulators. The accumulator implementations that predate this
 * used SBE values as intermediate accumulator state. There is some overhead in that approach. The
 * accumulator implementations here use a more compact form, which saves on memory allocations
 * during query execution.
 */
class AggAccumulator {
public:
    AggAccumulator(value::SlotId outSlot, std::unique_ptr<EExpression> inputExpr)
        : _outSlot(outSlot), _inputExpr(std::move(inputExpr)) {}

    virtual ~AggAccumulator() = default;

    virtual std::unique_ptr<AggAccumulator> clone() const = 0;

    value::SlotId getOutSlot() const {
        return _outSlot;
    }

    virtual void prepare(CompileCtx& ctx);

    virtual void addState(CompactStateLayout& layout) = 0;

    virtual void accumulate(vm::ByteCode& bytecode,
                            std::byte* buffer,
                            Interruptible* interruptible) const = 0;

    virtual void finalize(std::byte* buffer, value::OwnedValueAccessor& result) const = 0;

    /**
     * Serializes the current state into an owning intermediate value for spilling. The result is
     * independent of the accumulator and its state buffer.
     */
    virtual value::TagValueOwned serializePartial(const std::byte* buffer) const = 0;

    /**
     * Merges a value produced by serializePartial into the current state without consuming it.
     * For order-sensitive accumulators (ex. $first and $topN), partial results must be merged in
     * the same order that they arrived in.
     */
    virtual void mergePartial(std::byte* buffer, value::TagValueView partial) const = 0;

    virtual size_t heapMemUsage(const std::byte* buffer) const = 0;

    virtual size_t estimateSize() const = 0;

    std::vector<DebugPrinter::Block> debugPrint() const;

protected:
    value::TagValueMaybeOwned runInput(vm::ByteCode& bytecode, Interruptible* interruptible) const;

    size_t estimateSizeWithInput(size_t objectSize) const;

    virtual std::string getDebugName() const = 0;

    value::SlotId _outSlot;
    std::unique_ptr<EExpression> _inputExpr;

private:
    std::unique_ptr<vm::CodeFragment> _inputCode;
};

/** Builds a group state layout and binds each accumulator to its state within that layout. */
CompactStateLayout buildLayout(const std::vector<std::unique_ptr<AggAccumulator>>& accumulators);

/**
 * Base class for CRTP pattern. 'State' is the per-group state this accumulator constructs in each
 * group's buffer.
 */
template <class State>
class TypedAggAccumulator : public AggAccumulator {
public:
    using AggAccumulator::AggAccumulator;

    void addState(CompactStateLayout& layout) final {
        _position = layout.add<State>();
    }

    void accumulate(vm::ByteCode& bytecode,
                    std::byte* buffer,
                    Interruptible* interruptible) const final {
        accumulateState(bytecode, _position(buffer), interruptible);
    }

    void finalize(std::byte* buffer, value::OwnedValueAccessor& result) const final {
        result.reset(finalizeState(_position(buffer)));
    }

    value::TagValueOwned serializePartial(const std::byte* buffer) const final {
        return serializePartialState(_position(buffer));
    }

    void mergePartial(std::byte* buffer, value::TagValueView partial) const final {
        mergePartialState(_position(buffer), partial);
    }

    size_t heapMemUsage(const std::byte* buffer) const final {
        return stateHeapMemUsage(_position(buffer));
    }

protected:
    virtual void accumulateState(vm::ByteCode& bytecode,
                                 State& state,
                                 Interruptible* interruptible) const = 0;
    virtual value::TagValueMaybeOwned finalizeState(State& state) const = 0;
    virtual value::TagValueOwned serializePartialState(const State& state) const = 0;
    virtual void mergePartialState(State& state, value::TagValueView partial) const = 0;
    virtual size_t stateHeapMemUsage(const State& state) const = 0;

private:
    CompactStatePosition<State> _position;
};

class CompactSumHashAggAccumulatorBase : public TypedAggAccumulator<value::DoubleDoubleSumState> {
public:
    using TypedAggAccumulator::TypedAggAccumulator;

    size_t estimateSize() const final {
        return estimateSizeWithInput(sizeof(*this));
    }

protected:
    void accumulateState(vm::ByteCode& bytecode,
                         value::DoubleDoubleSumState& state,
                         Interruptible* interruptible) const final;

    value::TagValueOwned serializePartialState(
        const value::DoubleDoubleSumState& state) const final;

    void mergePartialState(value::DoubleDoubleSumState& state,
                           value::TagValueView partial) const final;

    size_t stateHeapMemUsage(const value::DoubleDoubleSumState& state) const final {
        return 0;
    }
};

class CompactSumHashAggAccumulatorTerminal final : public CompactSumHashAggAccumulatorBase {
public:
    using CompactSumHashAggAccumulatorBase::CompactSumHashAggAccumulatorBase;

    std::unique_ptr<AggAccumulator> clone() const final {
        return std::make_unique<CompactSumHashAggAccumulatorTerminal>(_outSlot,
                                                                      _inputExpr->clone());
    }

protected:
    value::TagValueMaybeOwned finalizeState(value::DoubleDoubleSumState& state) const final;

    std::string getDebugName() const final {
        return "_compactSum";
    }
};

class CompactSumHashAggAccumulatorPartial final : public CompactSumHashAggAccumulatorBase {
public:
    using CompactSumHashAggAccumulatorBase::CompactSumHashAggAccumulatorBase;

    std::unique_ptr<AggAccumulator> clone() const final {
        return std::make_unique<CompactSumHashAggAccumulatorPartial>(_outSlot, _inputExpr->clone());
    }

protected:
    value::TagValueMaybeOwned finalizeState(value::DoubleDoubleSumState& state) const final;

    std::string getDebugName() const final {
        return "_compactPartialSum";
    }
};

class CompactCountHashAggAccumulatorBase : public TypedAggAccumulator<uint64_t> {
public:
    explicit CompactCountHashAggAccumulatorBase(value::SlotId outSlot)
        : TypedAggAccumulator(outSlot, nullptr) {}

    size_t estimateSize() const final {
        return sizeof(*this);
    }

protected:
    void accumulateState(vm::ByteCode&, uint64_t& count, Interruptible*) const final {
        ++count;
    }

    value::TagValueOwned serializePartialState(const uint64_t& count) const final;
    void mergePartialState(uint64_t& count, value::TagValueView partial) const final;

    size_t stateHeapMemUsage(const uint64_t&) const final {
        return 0;
    }
};

class CompactCountHashAggAccumulatorTerminal final : public CompactCountHashAggAccumulatorBase {
public:
    using CompactCountHashAggAccumulatorBase::CompactCountHashAggAccumulatorBase;

    std::unique_ptr<AggAccumulator> clone() const final {
        return std::make_unique<CompactCountHashAggAccumulatorTerminal>(_outSlot);
    }

protected:
    value::TagValueMaybeOwned finalizeState(uint64_t& count) const final;

    std::string getDebugName() const final {
        return "_compactCount";
    }
};

class CompactCountHashAggAccumulatorPartial final : public CompactCountHashAggAccumulatorBase {
public:
    using CompactCountHashAggAccumulatorBase::CompactCountHashAggAccumulatorBase;

    std::unique_ptr<AggAccumulator> clone() const final {
        return std::make_unique<CompactCountHashAggAccumulatorPartial>(_outSlot);
    }

protected:
    value::TagValueMaybeOwned finalizeState(uint64_t& count) const final;

    std::string getDebugName() const final {
        return "_compactPartialCount";
    }
};

struct CompactPushState {
    value::Array values;
    int64_t valuesSize = 0;
};

class CompactPushHashAggAccumulator final : public TypedAggAccumulator<CompactPushState> {
public:
    CompactPushHashAggAccumulator(value::SlotId outSlot,
                                  std::unique_ptr<EExpression> inputExpr,
                                  int32_t sizeCap)
        : TypedAggAccumulator(outSlot, std::move(inputExpr)), _sizeCap(sizeCap) {}

    std::unique_ptr<AggAccumulator> clone() const final {
        return std::make_unique<CompactPushHashAggAccumulator>(
            _outSlot, _inputExpr->clone(), _sizeCap);
    }

    size_t estimateSize() const final {
        return estimateSizeWithInput(sizeof(*this));
    }

protected:
    void accumulateState(vm::ByteCode& bytecode,
                         CompactPushState& state,
                         Interruptible* interruptible) const final;

    value::TagValueMaybeOwned finalizeState(CompactPushState& state) const final;

    value::TagValueOwned serializePartialState(const CompactPushState& state) const final;
    void mergePartialState(CompactPushState& state, value::TagValueView partial) const final;

    size_t stateHeapMemUsage(const CompactPushState& state) const final;

    std::string getDebugName() const final {
        return "_compactPush";
    }

private:
    int32_t _sizeCap;
};

struct CompactFirstState {
    value::TagValueOwned value = value::TagValueOwned::nothing();
};

class CompactFirstHashAggAccumulator final : public TypedAggAccumulator<CompactFirstState> {
public:
    using TypedAggAccumulator::TypedAggAccumulator;

    std::unique_ptr<AggAccumulator> clone() const final {
        return std::make_unique<CompactFirstHashAggAccumulator>(_outSlot, _inputExpr->clone());
    }

    size_t estimateSize() const final {
        return estimateSizeWithInput(sizeof(*this));
    }

protected:
    void accumulateState(vm::ByteCode& bytecode,
                         CompactFirstState& state,
                         Interruptible* interruptible) const final;

    value::TagValueMaybeOwned finalizeState(CompactFirstState& state) const final;

    value::TagValueOwned serializePartialState(const CompactFirstState& state) const final;
    void mergePartialState(CompactFirstState& state, value::TagValueView partial) const final;

    size_t stateHeapMemUsage(const CompactFirstState& state) const final;

    std::string getDebugName() const final {
        return "_compactFirst";
    }
};

struct CompactLastState {
    value::TagValueOwned value = value::TagValueOwned::nothing();
};

class CompactLastHashAggAccumulator final : public TypedAggAccumulator<CompactLastState> {
public:
    using TypedAggAccumulator::TypedAggAccumulator;

    std::unique_ptr<AggAccumulator> clone() const final {
        return std::make_unique<CompactLastHashAggAccumulator>(_outSlot, _inputExpr->clone());
    }

    size_t estimateSize() const final {
        return estimateSizeWithInput(sizeof(*this));
    }

protected:
    void accumulateState(vm::ByteCode& bytecode,
                         CompactLastState& state,
                         Interruptible* interruptible) const final;

    value::TagValueMaybeOwned finalizeState(CompactLastState& state) const final;

    value::TagValueOwned serializePartialState(const CompactLastState& state) const final;
    void mergePartialState(CompactLastState& state, value::TagValueView partial) const final;

    size_t stateHeapMemUsage(const CompactLastState& state) const final;

    std::string getDebugName() const final {
        return "_compactLast";
    }
};

enum class CompactMinMaxSense { kMin, kMax };

struct CompactMinMaxState {
    value::TagValueOwned value = value::TagValueOwned::nothing();
};

template <CompactMinMaxSense Sense>
class CompactMinMaxHashAggAccumulator final : public TypedAggAccumulator<CompactMinMaxState> {
public:
    CompactMinMaxHashAggAccumulator(value::SlotId outSlot,
                                    std::unique_ptr<EExpression> inputExpr,
                                    boost::optional<value::SlotId> collatorSlot = boost::none)
        : TypedAggAccumulator(outSlot, std::move(inputExpr)), _collatorSlot(collatorSlot) {}

    std::unique_ptr<AggAccumulator> clone() const final {
        return std::make_unique<CompactMinMaxHashAggAccumulator>(
            _outSlot, _inputExpr->clone(), _collatorSlot);
    }

    void prepare(CompileCtx& ctx) final;

    size_t estimateSize() const final {
        return estimateSizeWithInput(sizeof(*this));
    }

protected:
    void accumulateState(vm::ByteCode& bytecode,
                         CompactMinMaxState& state,
                         Interruptible* interruptible) const final;

    value::TagValueMaybeOwned finalizeState(CompactMinMaxState& state) const final;

    value::TagValueOwned serializePartialState(const CompactMinMaxState& state) const final;
    void mergePartialState(CompactMinMaxState& state, value::TagValueView partial) const final;

    size_t stateHeapMemUsage(const CompactMinMaxState& state) const final;

    std::string getDebugName() const final {
        return Sense == CompactMinMaxSense::kMin ? "_compactMin" : "_compactMax";
    }

private:
    void updateState(CompactMinMaxState& state, value::TagValueMaybeOwned input) const;

    boost::optional<value::SlotId> _collatorSlot;
    value::SlotAccessor* _collatorAccessor = nullptr;
};

using CompactMinHashAggAccumulator = CompactMinMaxHashAggAccumulator<CompactMinMaxSense::kMin>;
using CompactMaxHashAggAccumulator = CompactMinMaxHashAggAccumulator<CompactMinMaxSense::kMax>;

namespace size_estimator {
inline size_t estimate(const std::unique_ptr<AggAccumulator>& accumulator) {
    return accumulator->estimateSize();
}
}  // namespace size_estimator
}  // namespace mongo::sbe
