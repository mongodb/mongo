// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/exec/sbe/expressions/compile_ctx.h"
#include "mongo/db/exec/sbe/expressions/expression.h"
#include "mongo/db/exec/sbe/expressions/runtime_environment.h"
#include "mongo/db/exec/sbe/expressions/sbe_fn_names.h"
#include "mongo/db/exec/sbe/expressions/sbe_test_interruptible.h"
#include "mongo/db/exec/sbe/sbe_plan_stage_test.h"
#include "mongo/db/exec/sbe/size_estimator.h"
#include "mongo/db/exec/sbe/stages/agg_accumulator.h"
#include "mongo/db/exec/sbe/stages/compact_hash_agg_state.h"
#include "mongo/db/exec/sbe/values/bson.h"
#include "mongo/db/exec/sbe/values/value_size.h"
#include "mongo/db/exec/sbe/vm/code_fragment.h"
#include "mongo/db/exec/sbe/vm/vm.h"
#include "mongo/db/query/collation/collator_interface_mock.h"
#include "mongo/platform/decimal128.h"
#include "mongo/unittest/unittest.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace mongo::sbe {

namespace value {
// Formats a sequence as "[a, b, c]" for failure messages.
static std::ostream& operator<<(std::ostream& os, const std::vector<TagValueOwned>& inputs) {
    os << "[";
    for (size_t i = 0; i < inputs.size(); ++i) {
        os << (i ? ", " : "") << inputs[i].view();
    }
    return os << "]";
}
}  // namespace value

namespace {

using value::TagValueOwned;
using value::TagValueView;
using Sequence = std::vector<TagValueOwned>;

TagValueOwned decimal(const std::string& literal) {
    return TagValueOwned::fromRaw(value::makeCopyDecimal(Decimal128{literal}));
}

Sequence sequence(std::initializer_list<TagValueView> views) {
    Sequence values;
    for (auto view : views) {
        values.push_back(view.copy());
    }
    return values;
}

TagValueOwned array(std::initializer_list<TagValueView> views) {
    auto result = TagValueOwned::fromRaw(value::makeNewArray());
    for (auto view : views) {
        value::getArrayViewChecked(result)->push_back(view.copy());
    }
    return result;
}

Sequence edgeValues() {
    using DoubleLimits = std::numeric_limits<double>;
    auto values = sequence({TagValueView::numberInt32(1),
                            TagValueView::numberInt32(-1),
                            TagValueView::numberInt32(std::numeric_limits<int32_t>::max()),
                            TagValueView::numberInt64(int64_t{1} << 53),
                            TagValueView::numberInt64(std::numeric_limits<int64_t>::max()),
                            TagValueView::numberInt64(std::numeric_limits<int64_t>::min()),
                            TagValueView::numberDouble(-0.0),
                            TagValueView::numberDouble(0.1),
                            TagValueView::numberDouble(DoubleLimits::max()),
                            TagValueView::numberDouble(DoubleLimits::denorm_min()),
                            TagValueView::numberDouble(DoubleLimits::infinity()),
                            TagValueView::numberDouble(-DoubleLimits::infinity()),
                            TagValueView::numberDouble(DoubleLimits::quiet_NaN()),
                            TagValueView::null(),
                            TagValueView::nothing()});
    for (auto literal : {"1.5", "-0", "1E+6000", "Infinity", "NaN"}) {
        values.push_back(decimal(literal));
    }
    values.push_back(TagValueOwned::fromRaw(value::makeNewString("not a number")));
    values.push_back(array({TagValueView::numberInt32(1), values.back().view()}));
    return values;
}

TagValueOwned bigString() {
    return TagValueOwned::fromRaw(value::makeNewString(std::string(1000, 'x')));
}

std::vector<Sequence> sequences() {
    std::vector<Sequence> result(1);
    auto edges = edgeValues();
    // Each edge value, each permutation of 2 edge values, and each permutation of 3 edge values
    // (repeats allowed but order ignored).
    for (size_t i = 0; i < edges.size(); ++i) {
        result.push_back(sequence({edges[i].view()}));
        for (size_t j = 0; j < edges.size(); ++j) {
            result.push_back(sequence({edges[i].view(), edges[j].view()}));
        }
        for (size_t j = i; j < edges.size(); ++j) {
            for (size_t k = j; k < edges.size(); ++k) {
                result.push_back(sequence({edges[i].view(), edges[j].view(), edges[k].view()}));
            }
        }
    }
    result.push_back(sequence({TagValueView::numberDouble(std::numeric_limits<double>::max()),
                               TagValueView::numberDouble(-std::ldexp(1.0, 969)),
                               TagValueView::numberDouble(-std::ldexp(1.0, 969)),
                               TagValueView::numberDouble(std::ldexp(1.0, 970)),
                               TagValueView::numberDouble(-std::numeric_limits<double>::infinity()),
                               TagValueView::numberDouble(1)}));
    result.emplace_back();
    for (int i = 0; i < 10; ++i) {
        result.back().push_back(TagValueOwned::numberDouble(0.1));
    }

    // Values that compare equal but differ in type, so which one a merge keeps is visible.
    auto ties = sequence({TagValueView::numberInt32(1),
                          TagValueView::numberInt64(1),
                          TagValueView::numberDouble(1.0),
                          decimal("1").view(),
                          TagValueView::numberInt32(0),
                          TagValueView::numberDouble(0.0),
                          TagValueView::numberDouble(-0.0)});
    for (const auto& first : ties) {
        for (const auto& second : ties) {
            result.push_back(sequence({first.view(), second.view()}));
        }
    }

    auto heapValues = sequence(
        {bigString().view(), array({TagValueView::numberInt32(1), TagValueView::null()}).view()});
    for (const auto& first : heapValues) {
        for (const auto& second : heapValues) {
            result.push_back(sequence({first.view(), second.view()}));
        }
    }
    result.push_back(sequence({TagValueView::numberInt64(std::numeric_limits<int64_t>::max()),
                               TagValueView::numberInt64(1),
                               TagValueView::numberInt64(-1)}));
    return result;
}

// Compare representations, not just values, to verify that compact accumulation
// exactly matches the VM. Recurse into arrays to apply the same strict checks to
// partial-sum elements, and compare Decimal128 encodings rather than numeric values.
bool identical(TagValueView lhs, TagValueView rhs) {
    if (lhs.tag != rhs.tag) {
        return false;
    }
    switch (lhs.tag) {
        case value::TypeTags::Array:
            return std::ranges::equal(value::getArrayView(lhs.value)->values(),
                                      value::getArrayView(rhs.value)->values(),
                                      [](auto left, auto right) {
                                          return identical({left.first, left.second},
                                                           {right.first, right.second});
                                      });
        case value::TypeTags::NumberDouble: {
            if (std::isnan(value::bitcastTo<double>(lhs.value)) &&
                std::isnan(value::bitcastTo<double>(rhs.value))) {
                return true;
            }
            return lhs.value == rhs.value;
        }
        case value::TypeTags::NumberDecimal:
            return value::bitcastTo<Decimal128>(lhs.value).isBinaryEqual(
                value::bitcastTo<Decimal128>(rhs.value));
        default:
            if (value::isShallowType(lhs.tag)) {
                return lhs.value == rhs.value;
            }
            auto [tag, val] = value::compareValue(lhs.tag, lhs.value, rhs.tag, rhs.value);
            return tag == value::TypeTags::NumberInt32 && value::bitcastTo<int32_t>(val) == 0;
    }
}

MATCHER_P(IdenticalTo, expected, "") {
    return identical(arg, expected);
}

BSONObj toBson(TagValueView view) {
    BSONObjBuilder builder;
    bson::appendValueToBsonObj(builder, "", view.tag, view.value);
    return builder.obj();
}

class AggAccumulatorTest : public unittest::Test {
protected:
    TagValueOwned vmSum(const Sequence& inputs, bool partial) {
        auto state = TagValueOwned::fromRaw(vm::ByteCode::genericInitializeDoubleDoubleSumState());
        auto* array = value::getArrayViewChecked(state);
        for (const auto& input : inputs) {
            vm::ByteCode::aggDoubleDoubleSumImpl(array, input.tag(), input.value());
        }
        return (partial ? vm::ByteCode::builtinDoubleDoublePartialSumFinalizeImpl(state.tag(),
                                                                                  state.value())
                        : vm::ByteCode::aggDoubleDoubleSumFinalizeImpl(array))
            .moveToOwned();
    }

    size_t inputSize() const {
        std::unique_ptr<EExpression> input = makeVariable(_inSlot);
        return size_estimator::estimate(input);
    }

    template <class Accumulator>
    Accumulator sumAccumulator() {
        return {_outSlot, makeVariable(_inSlot)};
    }

    template <class Accumulator>
    Accumulator countAccumulator() {
        return Accumulator{_outSlot};
    }

    TagValueOwned compactSum(const Sequence& inputs, bool partial) {
        if (partial) {
            auto accumulator = sumAccumulator<CompactSumHashAggAccumulatorPartial>();
            return run(accumulator, inputs);
        }
        auto accumulator = sumAccumulator<CompactSumHashAggAccumulatorTerminal>();
        return run(accumulator, inputs);
    }

    TagValueOwned vmPush(const Sequence& inputs, int32_t sizeCap = kNoCap) {
        auto state = TagValueOwned::nothing();
        for (const auto& input : inputs) {
            state = vm::ByteCode::builtinAddToArrayCappedImpl(
                        std::move(state), input.view().copy(), sizeCap)
                        .moveToOwned();
        }
        return value::getArrayViewChecked(state)
            ->getAt(static_cast<size_t>(vm::AggArrayWithSize::kValues))
            .copy();
    }

    CompactPushHashAggAccumulator pushAccumulator(int32_t sizeCap = kNoCap) {
        return {_outSlot, makeVariable(_inSlot), sizeCap};
    }

    TagValueOwned compactPush(const Sequence& inputs, int32_t sizeCap = kNoCap) {
        auto accumulator = pushAccumulator(sizeCap);
        return run(accumulator, inputs);
    }

    template <class Accumulator>
    Accumulator inputAccumulator() {
        return {_outSlot, makeVariable(_inSlot)};
    }

    // Tests if an accumulator evaluated its input expression. An input expression that fails
    // when it is evaluated on a string, and otherwise returns the input.
    CompactFirstHashAggAccumulator failOnStringFirstAccumulator() {
        auto isString = makeE<EFunction>(EFn::kIsString, makeEs(makeVariable(_inSlot)));
        return {_outSlot,
                makeE<EIf>(std::move(isString),
                           makeE<EFail>(ErrorCodes::InternalError, "input was evaluated"),
                           makeVariable(_inSlot))};
    }

    static TagValueOwned vmEdge(const Sequence& inputs, bool last) {
        if (inputs.empty()) {
            return TagValueOwned::nothing();
        }
        const auto& edge = last ? inputs.back() : inputs.front();
        if (edge.tag() == value::TypeTags::Nothing) {
            return TagValueOwned::null();
        }
        return edge.view().copy();
    }

    static TagValueOwned vmFirst(const Sequence& inputs) {
        return vmEdge(inputs, false);
    }

    static TagValueOwned vmLast(const Sequence& inputs) {
        return vmEdge(inputs, true);
    }

    template <CompactMinMaxSense Sense>
    static TagValueOwned vmMinMax(const Sequence& inputs) {
        value::OwnedValueAccessor state;
        value::OwnedValueAccessor field;
        vm::CodeFragment fragment;
        fragment.appendAccessVal(&state);
        fragment.appendAccessVal(&field);
        if constexpr (Sense == CompactMinMaxSense::kMin) {
            fragment.appendMin();
        } else {
            fragment.appendMax();
        }
        vm::ByteCode bytecode;
        for (const auto& input : inputs) {
            field.reset(value::isNullish(input.tag()) ? TagValueView::nothing() : input.view());
            state.reset(bytecode.run(&fragment));
        }
        auto result = state.copyOrMoveValue();
        return result.tag() == value::TypeTags::Nothing ? TagValueOwned::null() : std::move(result);
    }

    template <class Accumulator>
    Accumulator collatedAccumulator(CollatorInterface& collator) {
        _ctx.getRuntimeEnvAccessor(_collatorSlot)
            ->reset(TagValueView{value::TypeTags::collator,
                                 value::bitcastFrom<CollatorInterface*>(&collator)});
        return {_outSlot, makeVariable(_inSlot), _collatorSlot};
    }

    // For each sequence in sequences(), compares the accumulator's output to expectedFn(sequence).
    template <class MakeAccumulator, class ExpectedFn>
    void checkMatchesExpected(MakeAccumulator makeAccumulator,
                              ExpectedFn expectedFn,
                              bool skipEmpty = false) {
        for (const auto& inputs : sequences()) {
            if (skipEmpty && inputs.empty()) {
                continue;
            }
            auto accumulator = makeAccumulator();
            auto expected = expectedFn(inputs);
            auto actual = run(accumulator, inputs);
            ASSERT_THAT(actual.view(), IdenticalTo(expected.view())) << "inputs: " << inputs;
        }
    }

    template <class Accumulator>
    void checkMatchesExpected(TagValueOwned (*expectedFn)(const Sequence&)) {
        return checkMatchesExpected([&] { return inputAccumulator<Accumulator>(); }, expectedFn);
    }

    template <class Accumulator>
    void checkOwnsItsValue(TagValueOwned (*expectedFn)(const Sequence&)) {
        for (const auto& inputs : sequences()) {
            if (inputs.empty()) {
                continue;
            }
            auto accumulator = inputAccumulator<Accumulator>();
            auto actual = withState(accumulator, [&](std::byte* buffer) {
                accumulate(accumulator, buffer, inputs);
                resetInput(TagValueView::nothing());
                value::OwnedValueAccessor result;
                accumulator.finalize(buffer, result);
                return result.copyOrMoveValue();
            });
            auto expected = expectedFn(inputs);
            ASSERT_THAT(actual.view(), IdenticalTo(expected.view())) << "inputs: " << inputs;
        }
    }

    // Checks heap memory usage after accumulating a stack value (no heap usage expected) and a
    // value on the heap (heap usage expected unless the accumulator has a fixed-size state).
    // Checks that the accumulator doesn't hold any heap memory after finalizing.
    template <class Accumulator>
    void checkHeapMemUsage(Accumulator& accumulator, bool fixedSize = false) {
        // fixed-size value shouldn't add any heap usage
        withState(accumulator, [&](std::byte* buffer) {
            ASSERT_EQ(0u, accumulator.heapMemUsage(buffer));

            accumulate(accumulator, buffer, sequence({TagValueView::numberInt32(1)}));
            ASSERT_EQ(0u, accumulator.heapMemUsage(buffer));
        });
        withState(accumulator, [&](std::byte* buffer) {
            Sequence strings;
            strings.push_back(bigString());
            size_t payload = value::getApproximateSize(strings[0].tag(), strings[0].value()) -
                (sizeof(value::TypeTags) + sizeof(value::Value));
            accumulate(accumulator, buffer, strings);
            if (fixedSize) {
                ASSERT_EQ(0u, accumulator.heapMemUsage(buffer));
            } else {
                ASSERT_EQ(payload, accumulator.heapMemUsage(buffer));
                ASSERT_GT(payload, 0u);
            }

            // all accumulators should have no heap usage after finalizing
            value::OwnedValueAccessor result;
            accumulator.finalize(buffer, result);
            ASSERT_EQ(0u, accumulator.heapMemUsage(buffer));
        });
    }

    template <class Accumulator>
    void checkHeapMemUsage() {
        auto accumulator = inputAccumulator<Accumulator>();
        checkHeapMemUsage(accumulator);
    }

    void resetInput(TagValueView view) {
        _ctx.getRuntimeEnvAccessor(_inSlot)->reset(view);
    }

    static CompactStateLayout layoutOf(AggAccumulator& accumulator) {
        CompactStateLayout layout;
        accumulator.addState(layout);
        return layout;
    }

    template <class Body>
    auto withState(AggAccumulator& accumulator, Body body) {
        accumulator.prepare(_ctx);
        auto layout = layoutOf(accumulator);
        CompactStateTable table{std::move(layout)};
        return body(insertGroup(table));
    }

    static std::byte* insertGroup(CompactStateTable& table) {
        return table.findOrInsert(value::MaterializedRow{})->second;
    }

    void accumulate(const AggAccumulator& accumulator, std::byte* buffer, const Sequence& inputs) {
        vm::ByteCode bytecode;
        for (const auto& input : inputs) {
            _ctx.getRuntimeEnvAccessor(_inSlot)->reset(input.view());
            accumulator.accumulate(bytecode, buffer, Interruptible::notInterruptible());
        }
    }

    std::pair<TagValueOwned, TagValueOwned> sumInputsAndConstantInOneBuffer(const Sequence& inputs,
                                                                            int32_t constant) {
        CompactSumHashAggAccumulatorTerminal first{_outSlot, makeVariable(_inSlot)};
        CompactSumHashAggAccumulatorTerminal second{_outSlot, makeInt32Constant(constant)};
        first.prepare(_ctx);
        second.prepare(_ctx);
        CompactStateLayout layout;
        first.addState(layout);
        second.addState(layout);
        CompactStateTable table{std::move(layout)};
        std::byte* buffer = insertGroup(table);
        vm::ByteCode bytecode;
        for (const auto& input : inputs) {
            _ctx.getRuntimeEnvAccessor(_inSlot)->reset(input.view());
            first.accumulate(bytecode, buffer, Interruptible::notInterruptible());
            second.accumulate(bytecode, buffer, Interruptible::notInterruptible());
        }
        value::OwnedValueAccessor firstResult;
        value::OwnedValueAccessor secondResult;
        first.finalize(buffer, firstResult);
        second.finalize(buffer, secondResult);
        return {firstResult.copyOrMoveValue(), secondResult.copyOrMoveValue()};
    }

    static constexpr int32_t kNoCap = std::numeric_limits<int32_t>::max();

    TagValueOwned run(AggAccumulator& accumulator, const Sequence& inputs) {
        return withState(accumulator, [&](std::byte* buffer) {
            accumulate(accumulator, buffer, inputs);
            value::OwnedValueAccessor result;
            accumulator.finalize(buffer, result);
            return result.copyOrMoveValue();
        });
    }

    TagValueOwned mergeAndFinalize(AggAccumulator& accumulator,
                                   const std::vector<TagValueOwned>& partials) {
        return withState(accumulator, [&](std::byte* buffer) {
            for (const auto& partial : partials) {
                accumulator.mergePartial(buffer, partial.view());
            }
            value::OwnedValueAccessor result;
            accumulator.finalize(buffer, result);
            return result.copyOrMoveValue();
        });
    }

    TagValueOwned mergeAndFinalize(AggAccumulator& accumulator, const TagValueOwned& partial) {
        std::vector<TagValueOwned> partials;
        partials.push_back(partial.copy());
        return mergeAndFinalize(accumulator, partials);
    }

    TagValueOwned getPartial(AggAccumulator& accumulator, const Sequence& inputs) {
        return withState(accumulator, [&](std::byte* buffer) {
            accumulate(accumulator, buffer, inputs);
            return accumulator.serializePartial(buffer);
        });
    }

    // For each sequence, accumulate all the values, serialize and merge once, compare results.
    // Also do some extra checks like serializing the partial twice and again after merging.
    void checkSinglePartialSerialization(const AggAccumulator& prototype) {
        for (const auto& inputs : sequences()) {
            auto accumulator = prototype.clone();
            auto expected = run(*accumulator, inputs);
            auto partial = getPartial(*accumulator, inputs);

            auto actual = mergeAndFinalize(*accumulator, partial);
            ASSERT_THAT(expected.view(), IdenticalTo(actual.view())) << "inputs: " << inputs;

            // Serializing again should return the same value
            withState(*accumulator, [&](std::byte* buffer) {
                accumulate(*accumulator, buffer, inputs);
                ASSERT_THAT(partial.view(),
                            IdenticalTo(accumulator->serializePartial(buffer).view()));
            });

            // Serializing after merging should also return the same value
            auto reserializedPartial = withState(*accumulator, [&](std::byte* buffer) {
                accumulator->mergePartial(buffer, partial.view());
                return accumulator->serializePartial(buffer);
            });
            auto refinalized = mergeAndFinalize(*accumulator, reserializedPartial);
            ASSERT_THAT(expected.view(), IdenticalTo(refinalized.view())) << "inputs: " << inputs;
        }
    }

    // For each sequence, accumulate all the values, serialize, then merge with the result of an
    // empty partial result.
    void checkMergeWithEmptyRange(const AggAccumulator& prototype) {
        for (const auto& inputs : sequences()) {
            auto accumulator = prototype.clone();
            auto expected = run(*accumulator, inputs);
            std::vector<TagValueOwned> partials;
            partials.push_back(getPartial(*accumulator, {}));      // empty
            partials.push_back(getPartial(*accumulator, inputs));  // result
            partials.push_back(getPartial(*accumulator, {}));      // empty again
            auto actual = mergeAndFinalize(*accumulator, partials);
            ASSERT_THAT(expected.view(), IdenticalTo(actual.view())) << "inputs: " << inputs;
        }
    }

    // For each sequence, accumulate and serialize each value separately, merge them all together,
    // and compare the result.
    void checkPerElementPartialSerialization(const AggAccumulator& prototype) {
        for (const auto& inputs : sequences()) {
            if (inputs.size() <= 1) {
                continue;  // equivalent to test that accumulates together
            }
            auto accumulator = prototype.clone();
            auto expected = run(*accumulator, inputs);
            std::vector<TagValueOwned> partials;
            for (const auto& input : inputs) {
                partials.push_back(getPartial(*accumulator, sequence({input.view()})));
            }
            auto actual = mergeAndFinalize(*accumulator, partials);
            ASSERT_THAT(expected.view(), IdenticalTo(actual.view())) << "inputs: " << inputs;
        }
    }

    // Split each sequence into two ranges, serialize each range, then merge together and finalize.
    void checkSplitPartialSerializationMatchesExpected(const AggAccumulator& prototype) {
        for (const auto& inputs : sequences()) {
            if (inputs.size() <= 2) {
                continue;  // equivalent to tests that accumulate whole range or individual elems
            }
            auto accumulator = prototype.clone();
            auto expected = run(*accumulator, inputs);

            size_t split = inputs.size() / 2;
            Sequence left;
            Sequence right;
            for (size_t i = 0; i < inputs.size(); ++i) {
                (i < split ? left : right).push_back(inputs[i].view().copy());
            }
            std::vector<TagValueOwned> partials;
            partials.push_back(getPartial(*accumulator, left));
            partials.push_back(getPartial(*accumulator, right));

            auto actual = mergeAndFinalize(*accumulator, partials);

            ASSERT_THAT(expected.view(), IdenticalTo(actual.view())) << "inputs: " << inputs;
        }
    }

    void checkMergedResult(const AggAccumulator& prototype,
                           std::initializer_list<std::initializer_list<TagValueView>> groups,
                           std::initializer_list<TagValueView> expected) {
        auto accumulator = prototype.clone();
        std::vector<TagValueOwned> partials;
        for (auto group : groups) {
            partials.push_back(getPartial(*accumulator, sequence(group)));
        }
        auto actual = mergeAndFinalize(*accumulator, partials);
        ASSERT_TRUE(std::ranges::any_of(expected, [&](auto result) {
            return identical(result, actual.view());
        })) << actual.view();
    }

    // Merging a partial accounts for the same heap memory as accumulating its inputs, and none is
    // left after finalizing.
    void checkHeapMemUsageAfterMerge(AggAccumulator& accumulator) {
        Sequence strings;
        strings.push_back(bigString());
        size_t expected = 0;
        auto partial = withState(accumulator, [&](std::byte* buffer) {
            accumulate(accumulator, buffer, strings);
            expected = accumulator.heapMemUsage(buffer);
            return accumulator.serializePartial(buffer);
        });
        ASSERT_GT(expected, 0u);
        withState(accumulator, [&](std::byte* buffer) {
            accumulator.mergePartial(buffer, partial.view());
            ASSERT_EQ(expected, accumulator.heapMemUsage(buffer));
            value::OwnedValueAccessor result;
            accumulator.finalize(buffer, result);
            ASSERT_EQ(0u, accumulator.heapMemUsage(buffer));
        });
    }

private:
    value::SlotIdGenerator _ids;
    std::unique_ptr<RuntimeEnvironment> _env = std::make_unique<RuntimeEnvironment>();
    value::SlotId _inSlot = _env->registerSlot(value::TypeTags::Nothing, 0, false, &_ids);
    value::SlotId _collatorSlot = _env->registerSlot(value::TypeTags::Nothing, 0, false, &_ids);
    value::SlotId _outSlot = _ids.generate();
    CompileCtx _ctx{std::move(_env)};
};

TEST_F(AggAccumulatorTest, Sum) {
    auto sum = sumAccumulator<CompactSumHashAggAccumulatorTerminal>();
    ASSERT_TRUE(layoutOf(sum).triviallyDestructible());
    ASSERT_BSONOBJ_EQ(BSON("" << 0), toBson(compactSum({}, false).view()));
    ASSERT_BSONOBJ_EQ(BSON("" << 5),
                      toBson(compactSum(sequence({TagValueView::numberInt32(2),
                                                  TagValueView::null(),
                                                  TagValueView::numberInt32(3)}),
                                        false)
                                 .view()));
    ASSERT_BSONOBJ_EQ(
        BSON("" << 5.5),
        toBson(compactSum(sequence({TagValueView::numberInt64(2), TagValueView::numberDouble(3.5)}),
                          false)
                   .view()));
    auto withDecimal = sequence({TagValueView::numberInt32(2)});
    withDecimal.push_back(decimal("1.5"));
    ASSERT_BSONOBJ_EQ(BSON("" << Decimal128("3.5")), toBson(compactSum(withDecimal, false).view()));
}

TEST_F(AggAccumulatorTest, SumEstimateSizeCountsTheConcreteAccumulator) {
    auto terminal = sumAccumulator<CompactSumHashAggAccumulatorTerminal>();
    ASSERT_EQ(sizeof(CompactSumHashAggAccumulatorTerminal) + inputSize(), terminal.estimateSize());
    auto partial = sumAccumulator<CompactSumHashAggAccumulatorPartial>();
    ASSERT_EQ(sizeof(CompactSumHashAggAccumulatorPartial) + inputSize(), partial.estimateSize());
}

TEST_F(AggAccumulatorTest, SumTerminalSinglePartialSerialization) {
    checkSinglePartialSerialization(sumAccumulator<CompactSumHashAggAccumulatorTerminal>());
}

TEST_F(AggAccumulatorTest, SumTerminalEmptyPartialSerialization) {
    checkMergeWithEmptyRange(sumAccumulator<CompactSumHashAggAccumulatorTerminal>());
}

TEST_F(AggAccumulatorTest, SumTerminalOneByOnePartialSerialization) {
    checkPerElementPartialSerialization(sumAccumulator<CompactSumHashAggAccumulatorTerminal>());
}

// For some inputs, $sum returns different results depending on how the inputs are grouped into
// partials and merged, because floating-point addition is not associative, and a sum of 64-bit
// integers can overflow in one order but not another. Merging can also split the same total between
// the sum and the addend of a partial in different ways. The helpers above expect merging to match
// accumulating all the inputs at once, so the tests below directly list the results that each
// grouping can produce.

auto i32 = [](int32_t v) {
    return TagValueView::numberInt32(v);
};
auto i64 = [](int64_t v) {
    return TagValueView::numberInt64(v);
};
auto dbl = [](double v) {
    return TagValueView::numberDouble(v);
};
auto sumArray = [](int32_t type, double sum, double addend) {
    return array({i32(type), dbl(sum), dbl(addend)});
};

TEST_F(AggAccumulatorTest, SumTerminalPartialSerialization) {
    auto terminal = sumAccumulator<CompactSumHashAggAccumulatorTerminal>();

    checkMergedResult(terminal, {{i32(1), i32(2)}, {i32(3)}}, {i32(6)});
    checkMergedResult(terminal, {{i32(INT32_MAX)}, {i32(1)}}, {i64(int64_t{INT32_MAX} + 1)});
    checkMergedResult(terminal, {{dbl(1.5)}, {dbl(2.25)}}, {dbl(3.75)});
    checkMergedResult(terminal, {{i32(2)}, {decimal("1.5").view()}}, {decimal("3.5").view()});
    checkMergedResult(terminal, {{TagValueView::null()}, {i32(4)}}, {i32(4)});

    auto max = dbl(std::numeric_limits<double>::max());
    auto inf = std::numeric_limits<double>::infinity();

    // Adding infinity of the opposite sign to an overflowed sum gives NaN, but infinity added to a
    // finite value stays infinite. (max + max) + -inf is NaN and max + (max + -inf) is -inf.
    checkMergedResult(terminal,
                      {{max}, {max, dbl(-inf)}},
                      {dbl(std::numeric_limits<double>::quiet_NaN()), dbl(-inf)});
}

TEST_F(AggAccumulatorTest, SumPartialPartialSerialization) {
    auto partial = sumAccumulator<CompactSumHashAggAccumulatorPartial>();

    checkMergedResult(partial, {{i32(1), i32(2)}, {i32(3)}}, {sumArray(16, 6, 0).view()});
    checkMergedResult(partial, {{i64(2)}, {dbl(3.5)}}, {sumArray(1, 5.5, 0).view()});

    auto max = dbl(std::numeric_limits<double>::max());
    auto inf = std::numeric_limits<double>::infinity();
    auto int64Max = static_cast<double>(INT64_MAX);

    // Two double max values overflow to an infinite sum. The addend is 0 or NaN depending on
    // whether the overflow happened while accumulating or while merging.
    checkMergedResult(partial,
                      {{max}, {max, max}},
                      {sumArray(1, inf, 0).view(),
                       sumArray(1, inf, std::numeric_limits<double>::quiet_NaN()).view()});
    // Adding -inf as well gives a NaN sum if the overflow happens first, and -inf otherwise.
    checkMergedResult(partial,
                      {{max}, {max, dbl(-inf)}},
                      {sumArray(1, std::numeric_limits<double>::quiet_NaN(), 0).view(),
                       sumArray(1, -inf, std::numeric_limits<double>::quiet_NaN()).view()});
    // The int64 values cancel to -2 but overflow if added in a different order, so the total is
    // split between the sum and the addend in different ways.
    checkMergedResult(partial,
                      {{i32(-1)}, {i64(INT64_MAX), i64(INT64_MIN)}},
                      {sumArray(18, -2, 0).view(), sumArray(18, 0, -2).view()});
    // The rounding error from adding a double to a large integer is kept in the addend, and the
    // addend differs in its low-order bits depending on the order of the additions.
    checkMergedResult(
        partial,
        {{i32(1)}, {i64(INT64_MAX), dbl(0.1)}},
        {sumArray(1, int64Max, 0.1).view(), sumArray(1, int64Max, 0.09999999999999998).view()});
}

TEST_F(AggAccumulatorTest, AccumulatorsSharingABufferKeepSeparateStates) {
    auto [inputSum, constantSum] =
        sumInputsAndConstantInOneBuffer(sequence({TagValueView::numberInt32(1),
                                                  TagValueView::numberInt32(2),
                                                  TagValueView::numberInt32(3)}),
                                        10);
    ASSERT_BSONOBJ_EQ(BSON("" << 6), toBson(inputSum.view()));
    ASSERT_BSONOBJ_EQ(BSON("" << 30), toBson(constantSum.view()));
}

TEST_F(AggAccumulatorTest, PartialSum) {
    ASSERT_BSONOBJ_EQ(BSON("" << BSON_ARRAY(16 << 0.0 << 0.0)),
                      toBson(compactSum({}, true).view()));
    ASSERT_BSONOBJ_EQ(
        BSON("" << BSON_ARRAY(1 << 5.5 << 0.0)),
        toBson(compactSum(sequence({TagValueView::numberInt64(2), TagValueView::numberDouble(3.5)}),
                          true)
                   .view()));
    auto withDecimal = sequence({TagValueView::numberInt32(2)});
    withDecimal.push_back(decimal("1.5"));
    ASSERT_BSONOBJ_EQ(BSON("" << BSON_ARRAY(16 << 2.0 << 0.0 << Decimal128("1.5"))),
                      toBson(compactSum(withDecimal, true).view()));
}

TEST_F(AggAccumulatorTest, SumTerminalMatchesVm) {
    checkMatchesExpected([&] { return sumAccumulator<CompactSumHashAggAccumulatorTerminal>(); },
                         [&](const Sequence& inputs) { return vmSum(inputs, false); });
}

TEST_F(AggAccumulatorTest, SumPartialMatchesVm) {
    checkMatchesExpected([&] { return sumAccumulator<CompactSumHashAggAccumulatorPartial>(); },
                         [&](const Sequence& inputs) { return vmSum(inputs, true); });
}

TEST_F(AggAccumulatorTest, SumTerminalHeapMemUsage) {
    auto terminal = sumAccumulator<CompactSumHashAggAccumulatorTerminal>();
    checkHeapMemUsage(terminal, true);
}

TEST_F(AggAccumulatorTest, SumPartialHeapMemUsage) {
    auto partial = sumAccumulator<CompactSumHashAggAccumulatorPartial>();
    checkHeapMemUsage(partial, true);
}

TEST_F(AggAccumulatorTest, SumInputCanBeInterrupted) {
    auto values = TagValueOwned::fromRaw(value::makeNewArray());
    auto* array = value::getArrayViewChecked(values);
    for (int i = 0; i < 2048; ++i) {
        array->push_back(TagValueOwned::numberInt32(0));
    }
    auto arrayExpr = makeE<EConstant>(values.tag(), values.value());
    values.releaseToRaw();
    auto isMember =
        makeE<EFunction>(EFn::kIsMember, makeEs(makeInt32Constant(1), std::move(arrayExpr)));
    CompactSumHashAggAccumulatorTerminal sum{
        0, makeE<EIf>(std::move(isMember), makeInt32Constant(0), makeInt32Constant(1))};

    withState(sum, [&](std::byte* buffer) {
        vm::ByteCode bytecode;
        CountingInterruptible interruptible{1};
        ASSERT_THROWS_CODE(
            sum.accumulate(bytecode, buffer, &interruptible), DBException, ErrorCodes::Interrupted);
        sum.accumulate(bytecode, buffer, &interruptible);
        value::OwnedValueAccessor result;
        sum.finalize(buffer, result);
        ASSERT_THAT(result.getViewOfValue(), IdenticalTo(TagValueView::numberInt32(1)));
    });
}

TEST_F(AggAccumulatorTest, Count) {
    auto terminal = countAccumulator<CompactCountHashAggAccumulatorTerminal>();
    auto partial = countAccumulator<CompactCountHashAggAccumulatorPartial>();
    ASSERT_EQ(layoutOf(terminal).size(), sizeof(uint64_t));
    ASSERT_THAT(run(terminal, {}).view(), IdenticalTo(TagValueView::numberInt32(0)));

    auto inputs =
        sequence({TagValueView::numberInt32(9), TagValueView::null(), TagValueView::nothing()});
    ASSERT_THAT(run(terminal, inputs).view(), IdenticalTo(TagValueView::numberInt32(3)));
    ASSERT_BSONOBJ_EQ(BSON("" << BSON_ARRAY(16 << 3.0 << 0.0)),
                      toBson(run(partial, inputs).view()));
}

TEST_F(AggAccumulatorTest, CountTerminalHeapMemUsage) {
    auto terminal = countAccumulator<CompactCountHashAggAccumulatorTerminal>();
    checkHeapMemUsage(terminal, true);
}

TEST_F(AggAccumulatorTest, CountPartialHeapMemUsage) {
    auto partial = countAccumulator<CompactCountHashAggAccumulatorPartial>();
    checkHeapMemUsage(partial, true);
}

TEST_F(AggAccumulatorTest, CountTerminalMatchesExpected) {
    checkMatchesExpected([&] { return countAccumulator<CompactCountHashAggAccumulatorTerminal>(); },
                         [](const Sequence& inputs) {
                             return TagValueOwned::numberInt32(static_cast<int32_t>(inputs.size()));
                         });
}

TEST_F(AggAccumulatorTest, CountPartialMatchesExpected) {
    checkMatchesExpected([&] { return countAccumulator<CompactCountHashAggAccumulatorPartial>(); },
                         [&](const Sequence& inputs) {
                             Sequence ones;
                             for (size_t i = 0; i < inputs.size(); ++i) {
                                 ones.push_back(TagValueOwned::numberInt32(1));
                             }
                             return vmSum(ones, true);
                         });
}

TEST_F(AggAccumulatorTest, CountPromotesResult) {
    auto terminal = countAccumulator<CompactCountHashAggAccumulatorTerminal>();
    auto partial = countAccumulator<CompactCountHashAggAccumulatorPartial>();
    const auto position = CompactStateLayout{}.add<uint64_t>();
    auto afterIncrement = [&](AggAccumulator& accumulator, uint64_t initialCount) {
        return withState(accumulator, [&](std::byte* buffer) {
            position(buffer) = initialCount;
            vm::ByteCode bytecode;
            accumulator.accumulate(bytecode, buffer, Interruptible::notInterruptible());
            value::OwnedValueAccessor result;
            accumulator.finalize(buffer, result);
            return result.copyOrMoveValue();
        });
    };

    constexpr int64_t maxInt = std::numeric_limits<int32_t>::max();
    ASSERT_THAT(afterIncrement(terminal, maxInt).view(),
                IdenticalTo(TagValueView::numberInt64(maxInt + 1)));
    ASSERT_BSONOBJ_EQ(BSON("" << BSON_ARRAY(18 << static_cast<double>(maxInt + 1) << 0.0)),
                      toBson(afterIncrement(partial, maxInt).view()));
    ASSERT_THAT(afterIncrement(terminal, std::numeric_limits<int64_t>::max()).view(),
                IdenticalTo(TagValueView::numberDouble(std::ldexp(1.0, 63))));
}

TEST_F(AggAccumulatorTest, CountPartialSerializeMergePreservesFullNativeState) {
    const auto position = CompactStateLayout{}.add<uint64_t>();
    auto accumulator = countAccumulator<CompactCountHashAggAccumulatorTerminal>();
    for (uint64_t count : {uint64_t{0},
                           uint64_t{1},
                           uint64_t{std::numeric_limits<int32_t>::max()} + 1,
                           (uint64_t{1} << 53) + 1,
                           uint64_t{std::numeric_limits<int64_t>::max()},
                           (uint64_t{1} << 63) + 1,
                           std::numeric_limits<uint64_t>::max()}) {
        // The finalized count is a rounded double above INT64_MAX, so check the native state too.
        auto partial = withState(accumulator, [&](std::byte* buffer) {
            position(buffer) = count;
            return accumulator.serializePartial(buffer);
        });
        withState(accumulator, [&](std::byte* buffer) {
            accumulator.mergePartial(buffer, partial.view());
            ASSERT_EQ(count, position(buffer));
        });
    }
}

TEST_F(AggAccumulatorTest, CountTerminalSinglePartialSerialization) {
    checkSinglePartialSerialization(countAccumulator<CompactCountHashAggAccumulatorTerminal>());
}

TEST_F(AggAccumulatorTest, CountTerminalEmptyPartialSerialization) {
    checkMergeWithEmptyRange(countAccumulator<CompactCountHashAggAccumulatorTerminal>());
}

TEST_F(AggAccumulatorTest, CountTerminalOneByOnePartialSerialization) {
    checkPerElementPartialSerialization(countAccumulator<CompactCountHashAggAccumulatorTerminal>());
}

TEST_F(AggAccumulatorTest, CountTerminalSplitPartialSerialization) {
    checkSplitPartialSerializationMatchesExpected(
        countAccumulator<CompactCountHashAggAccumulatorTerminal>());
}

TEST_F(AggAccumulatorTest, CountPartialSinglePartialSerialization) {
    checkSinglePartialSerialization(countAccumulator<CompactCountHashAggAccumulatorPartial>());
}

TEST_F(AggAccumulatorTest, CountPartialEmptyPartialSerialization) {
    checkMergeWithEmptyRange(countAccumulator<CompactCountHashAggAccumulatorPartial>());
}

TEST_F(AggAccumulatorTest, CountPartialOneByOnePartialSerialization) {
    checkPerElementPartialSerialization(countAccumulator<CompactCountHashAggAccumulatorPartial>());
}

TEST_F(AggAccumulatorTest, CountPartialSplitPartialSerialization) {
    checkSplitPartialSerializationMatchesExpected(
        countAccumulator<CompactCountHashAggAccumulatorPartial>());
}

TEST_F(AggAccumulatorTest, Push) {
    auto push = pushAccumulator();
    ASSERT_FALSE(layoutOf(push).triviallyDestructible());
    ASSERT_BSONOBJ_EQ(BSON("" << BSONArray()), toBson(compactPush({}).view()));
    ASSERT_BSONOBJ_EQ(BSON("" << BSONArray()),
                      toBson(compactPush(sequence({TagValueView::nothing()})).view()));
    auto inputs = sequence({TagValueView::numberInt32(1), TagValueView::nothing()});
    inputs.push_back(TagValueOwned::fromRaw(value::makeNewString("a long string")));
    inputs.push_back(array({TagValueView::numberDouble(2.5), TagValueView::null()}));
    ASSERT_BSONOBJ_EQ(BSON("" << BSON_ARRAY(1 << "a long string" << BSON_ARRAY(2.5 << BSONNULL))),
                      toBson(compactPush(inputs).view()));
}

TEST_F(AggAccumulatorTest, PushMatchesVm) {
    checkMatchesExpected([&] { return pushAccumulator(); },
                         [&](const Sequence& inputs) { return vmPush(inputs); },
                         /*skipEmpty=*/true);
}

TEST_F(AggAccumulatorTest, PushSizeCap) {
    auto inputs = sequence({TagValueView::numberInt32(1), TagValueView::numberInt32(2)});
    int32_t cap = 2 * value::getApproximateSize(value::TypeTags::NumberInt32, 0);
    ASSERT_THROWS_CODE(vmPush(inputs, cap), DBException, ErrorCodes::ExceededMemoryLimit);
    ASSERT_THROWS_CODE(compactPush(inputs, cap), DBException, ErrorCodes::ExceededMemoryLimit);
    ASSERT_BSONOBJ_EQ(BSON("" << BSON_ARRAY(1 << 2)), toBson(compactPush(inputs, cap + 1).view()));
}

TEST_F(AggAccumulatorTest, PushSinglePartialSerialization) {
    checkSinglePartialSerialization(pushAccumulator());
}

TEST_F(AggAccumulatorTest, PushEmptyPartialSerialization) {
    checkMergeWithEmptyRange(pushAccumulator());
}

TEST_F(AggAccumulatorTest, PushOneByOnePartialSerialization) {
    checkPerElementPartialSerialization(pushAccumulator());
}

TEST_F(AggAccumulatorTest, PushSplitPartialSerialization) {
    checkSplitPartialSerializationMatchesExpected(pushAccumulator());
}

TEST_F(AggAccumulatorTest, PushPartialSerializeMergeEnforcesCombinedCap) {
    const int32_t cap = 2 * value::getApproximateSize(value::TypeTags::NumberInt32, 0);
    auto accumulator = pushAccumulator(cap);
    auto first = getPartial(accumulator, sequence({TagValueView::numberInt32(1)}));
    auto second = getPartial(accumulator, sequence({TagValueView::numberInt32(2)}));
    withState(accumulator, [&](std::byte* buffer) {
        accumulator.mergePartial(buffer, first.view());
        ASSERT_THROWS_CODE(accumulator.mergePartial(buffer, second.view()),
                           DBException,
                           ErrorCodes::ExceededMemoryLimit);
    });
}

TEST_F(AggAccumulatorTest, PushHeapMemUsage) {
    auto accumulator = pushAccumulator();
    withState(accumulator, [&](std::byte* buffer) {
        CompactStateLayout single;
        const auto& values = single.add<CompactPushState>()(buffer).values;
        auto slots = [&] {
            return values.values().capacity() * sizeof(std::pair<value::TypeTags, value::Value>);
        };
        ASSERT_EQ(0u, accumulator.heapMemUsage(buffer));

        accumulate(accumulator,
                   buffer,
                   sequence({TagValueView::numberInt32(1),
                             TagValueView::nothing(),
                             TagValueView::numberDouble(2.5)}));
        ASSERT_EQ(2u, values.size());
        ASSERT_EQ(slots(), accumulator.heapMemUsage(buffer));

        Sequence strings;
        strings.push_back(TagValueOwned::fromRaw(value::makeNewString(std::string(1000, 'x'))));
        size_t payload = value::getApproximateSize(strings[0].tag(), strings[0].value()) -
            (sizeof(value::TypeTags) + sizeof(value::Value));
        accumulate(accumulator, buffer, strings);
        ASSERT_EQ(slots() + payload, accumulator.heapMemUsage(buffer));
    });
}

TEST_F(AggAccumulatorTest, PushHeapMemUsageAfterMerge) {
    auto accumulator = pushAccumulator();
    checkHeapMemUsageAfterMerge(accumulator);
}

TEST_F(AggAccumulatorTest, PushHeapMemUsageIsZeroAfterFinalize) {
    auto accumulator = pushAccumulator();
    withState(accumulator, [&](std::byte* buffer) {
        accumulate(accumulator, buffer, sequence({TagValueView::numberInt32(1)}));
        value::OwnedValueAccessor result;
        accumulator.finalize(buffer, result);
        ASSERT_EQ(0u, accumulator.heapMemUsage(buffer));
    });
}

TEST_F(AggAccumulatorTest, PushEstimateSizeCountsTheConcreteAccumulator) {
    auto push = pushAccumulator();
    ASSERT_EQ(sizeof(CompactPushHashAggAccumulator) + inputSize(), push.estimateSize());
}

TEST_F(AggAccumulatorTest, FirstMatchesExpected) {
    checkMatchesExpected<CompactFirstHashAggAccumulator>(vmFirst);
}

TEST_F(AggAccumulatorTest, FirstOwnsItsValue) {
    checkOwnsItsValue<CompactFirstHashAggAccumulator>(vmFirst);
}

TEST_F(AggAccumulatorTest, FirstDoesNotEvaluateInputOnceSet) {
    auto stringInput = [](std::string s) {
        return TagValueOwned::fromRaw(value::makeNewString(s));
    };

    auto control = failOnStringFirstAccumulator();
    Sequence onlyString;
    onlyString.push_back(stringInput("boom"));
    ASSERT_THROWS_CODE(run(control, onlyString), DBException, ErrorCodes::InternalError);

    // Verify later inputs are not evaluated once the first input sets the state.
    auto accumulator = failOnStringFirstAccumulator();
    Sequence inputs = sequence({TagValueView::numberInt32(1)});
    inputs.push_back(stringInput("boom"));
    inputs.push_back(stringInput("boom again"));
    ASSERT_BSONOBJ_EQ(BSON("" << 1), toBson(run(accumulator, inputs).view()));

    // A missing first input sets the state to null, so evaluation stops.
    auto missingFirst = failOnStringFirstAccumulator();
    inputs = sequence({TagValueView::nothing()});
    inputs.push_back(stringInput("boom"));
    ASSERT_BSONOBJ_EQ(BSON("" << BSONNULL), toBson(run(missingFirst, inputs).view()));
}

TEST_F(AggAccumulatorTest, FirstHeapMemUsage) {
    checkHeapMemUsage<CompactFirstHashAggAccumulator>();
}

TEST_F(AggAccumulatorTest, FirstHeapMemUsageUnchangedByLaterInputs) {
    auto accumulator = inputAccumulator<CompactFirstHashAggAccumulator>();
    withState(accumulator, [&](std::byte* buffer) {
        Sequence strings;
        strings.push_back(bigString());
        accumulate(accumulator, buffer, strings);
        size_t held = accumulator.heapMemUsage(buffer);
        ASSERT_GT(held, 0u);

        accumulate(accumulator, buffer, sequence({TagValueView::numberInt32(2)}));
        ASSERT_EQ(held, accumulator.heapMemUsage(buffer));

        strings.push_back(TagValueOwned::fromRaw(value::makeNewString(std::string(2000, 'x'))));
        accumulate(accumulator, buffer, strings);
        ASSERT_EQ(held, accumulator.heapMemUsage(buffer));
    });
}

TEST_F(AggAccumulatorTest, FirstHeapMemUsageAfterMerge) {
    auto accumulator = inputAccumulator<CompactFirstHashAggAccumulator>();
    checkHeapMemUsageAfterMerge(accumulator);
}

TEST_F(AggAccumulatorTest, FirstSinglePartialSerialization) {
    checkSinglePartialSerialization(inputAccumulator<CompactFirstHashAggAccumulator>());
}

TEST_F(AggAccumulatorTest, FirstEmptyPartialSerialization) {
    checkMergeWithEmptyRange(inputAccumulator<CompactFirstHashAggAccumulator>());
}

TEST_F(AggAccumulatorTest, FirstOneByOnePartialSerialization) {
    checkPerElementPartialSerialization(inputAccumulator<CompactFirstHashAggAccumulator>());
}

TEST_F(AggAccumulatorTest, FirstSplitPartialSerialization) {
    checkSplitPartialSerializationMatchesExpected(
        inputAccumulator<CompactFirstHashAggAccumulator>());
}

TEST_F(AggAccumulatorTest, LastMatchesExpected) {
    checkMatchesExpected<CompactLastHashAggAccumulator>(vmLast);
}

TEST_F(AggAccumulatorTest, LastOwnsItsValue) {
    checkOwnsItsValue<CompactLastHashAggAccumulator>(vmLast);
}

TEST_F(AggAccumulatorTest, LastHeapMemUsage) {
    checkHeapMemUsage<CompactLastHashAggAccumulator>();
}

TEST_F(AggAccumulatorTest, LastHeapMemUsageIsZeroAfterOverwrite) {
    auto accumulator = inputAccumulator<CompactLastHashAggAccumulator>();
    withState(accumulator, [&](std::byte* buffer) {
        Sequence strings;
        strings.push_back(bigString());
        accumulate(accumulator, buffer, strings);
        ASSERT_GT(accumulator.heapMemUsage(buffer), 0u);

        accumulate(accumulator, buffer, sequence({TagValueView::numberInt32(2)}));
        ASSERT_EQ(0u, accumulator.heapMemUsage(buffer));
    });
}

TEST_F(AggAccumulatorTest, LastHeapMemUsageAfterMerge) {
    auto accumulator = inputAccumulator<CompactLastHashAggAccumulator>();
    checkHeapMemUsageAfterMerge(accumulator);
}

TEST_F(AggAccumulatorTest, LastSinglePartialSerialization) {
    checkSinglePartialSerialization(inputAccumulator<CompactLastHashAggAccumulator>());
}

TEST_F(AggAccumulatorTest, LastEmptyPartialSerialization) {
    checkMergeWithEmptyRange(inputAccumulator<CompactLastHashAggAccumulator>());
}

TEST_F(AggAccumulatorTest, LastOneByOnePartialSerialization) {
    checkPerElementPartialSerialization(inputAccumulator<CompactLastHashAggAccumulator>());
}

TEST_F(AggAccumulatorTest, LastSplitPartialSerialization) {
    checkSplitPartialSerializationMatchesExpected(
        inputAccumulator<CompactLastHashAggAccumulator>());
}

TEST_F(AggAccumulatorTest, MinMatchesVm) {
    checkMatchesExpected<CompactMinHashAggAccumulator>(vmMinMax<CompactMinMaxSense::kMin>);
}

TEST_F(AggAccumulatorTest, MinOwnsItsValue) {
    checkOwnsItsValue<CompactMinHashAggAccumulator>(vmMinMax<CompactMinMaxSense::kMin>);
}

TEST_F(AggAccumulatorTest, MinIgnoresNullishInputs) {
    auto accumulator = inputAccumulator<CompactMinHashAggAccumulator>();
    auto inputs = sequence({TagValueView::nothing(),
                            TagValueView::null(),
                            TagValueView{value::TypeTags::bsonUndefined, 0}});
    ASSERT_BSONOBJ_EQ(BSON("" << BSONNULL), toBson(run(accumulator, inputs).view()));
    inputs.push_back(TagValueOwned::numberInt32(7));
    inputs.push_back(TagValueOwned::fromRaw(value::TypeTags::bsonUndefined, 0));
    ASSERT_BSONOBJ_EQ(BSON("" << 7), toBson(run(accumulator, inputs).view()));
}

TEST_F(AggAccumulatorTest, MinUsesCollatorAfterClone) {
    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kReverseString);
    auto accumulator = collatedAccumulator<CompactMinHashAggAccumulator>(collator);
    auto clone = accumulator.clone();
    Sequence inputs;
    inputs.push_back(TagValueOwned::fromRaw(value::makeNewString("long-owned-string-by")));
    inputs.push_back(TagValueOwned::fromRaw(value::makeNewString("long-owned-string-az")));
    ASSERT_BSONOBJ_EQ(BSON("" << "long-owned-string-by"), toBson(run(*clone, inputs).view()));
}

TEST_F(AggAccumulatorTest, MinHeapMemUsage) {
    checkHeapMemUsage<CompactMinHashAggAccumulator>();
}

// When Min replaces a heap value with a fixed-size value, heap usage should go down to zero.
TEST_F(AggAccumulatorTest, MinHeapMemUsageAfterOverwrite) {
    auto accumulator = inputAccumulator<CompactMinHashAggAccumulator>();
    withState(accumulator, [&](std::byte* buffer) {
        Sequence strings;
        strings.push_back(bigString());
        accumulate(accumulator, buffer, strings);
        ASSERT_GT(accumulator.heapMemUsage(buffer), 0u);
        accumulate(accumulator, buffer, sequence({TagValueView::numberInt32(2)}));
        ASSERT_EQ(0u, accumulator.heapMemUsage(buffer));
    });
}

TEST_F(AggAccumulatorTest, MinHeapMemUsageAfterMerge) {
    auto accumulator = inputAccumulator<CompactMinHashAggAccumulator>();
    checkHeapMemUsageAfterMerge(accumulator);
}

TEST_F(AggAccumulatorTest, MinSinglePartialSerialization) {
    checkSinglePartialSerialization(inputAccumulator<CompactMinHashAggAccumulator>());
}

TEST_F(AggAccumulatorTest, MinEmptyPartialSerialization) {
    checkMergeWithEmptyRange(inputAccumulator<CompactMinHashAggAccumulator>());
}

TEST_F(AggAccumulatorTest, MinOneByOnePartialSerialization) {
    checkPerElementPartialSerialization(inputAccumulator<CompactMinHashAggAccumulator>());
}

TEST_F(AggAccumulatorTest, MinSplitPartialSerialization) {
    checkSplitPartialSerializationMatchesExpected(inputAccumulator<CompactMinHashAggAccumulator>());
}

TEST_F(AggAccumulatorTest, MinPartialSerializeMergeUsesCollator) {
    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kReverseString);
    auto accumulator = collatedAccumulator<CompactMinHashAggAccumulator>(collator);
    std::vector<TagValueOwned> partials;
    partials.push_back(getPartial(
        accumulator,
        sequence({TagValueOwned::fromRaw(value::makeNewString("long-owned-string-az")).view()})));
    partials.push_back(getPartial(
        accumulator,
        sequence({TagValueOwned::fromRaw(value::makeNewString("long-owned-string-by")).view()})));
    // The reversing collation orders "by" before "az", unlike the binary order.
    ASSERT_BSONOBJ_EQ(BSON("" << "long-owned-string-by"),
                      toBson(mergeAndFinalize(accumulator, partials).view()));
}

TEST_F(AggAccumulatorTest, MaxMatchesVm) {
    checkMatchesExpected<CompactMaxHashAggAccumulator>(vmMinMax<CompactMinMaxSense::kMax>);
}

TEST_F(AggAccumulatorTest, MaxOwnsItsValue) {
    checkOwnsItsValue<CompactMaxHashAggAccumulator>(vmMinMax<CompactMinMaxSense::kMax>);
}

TEST_F(AggAccumulatorTest, MaxIgnoresNullishInputs) {
    auto accumulator = inputAccumulator<CompactMaxHashAggAccumulator>();
    auto inputs = sequence({TagValueView::nothing(),
                            TagValueView::null(),
                            TagValueView{value::TypeTags::bsonUndefined, 0}});
    ASSERT_THAT(getPartial(accumulator, inputs).view(), IdenticalTo(TagValueView::nothing()));
    ASSERT_THAT(run(accumulator, inputs).view(), IdenticalTo(TagValueView::null()));
    inputs.push_back(TagValueOwned::numberInt32(7));
    inputs.push_back(TagValueOwned::fromRaw(value::TypeTags::bsonUndefined, 0));
    ASSERT_THAT(run(accumulator, inputs).view(), IdenticalTo(TagValueView::numberInt32(7)));
}

TEST_F(AggAccumulatorTest, MaxUsesCollatorAfterClone) {
    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kReverseString);
    auto accumulator = collatedAccumulator<CompactMaxHashAggAccumulator>(collator);
    auto clone = accumulator.clone();
    Sequence inputs;
    inputs.push_back(TagValueOwned::fromRaw(value::makeNewString("long-owned-string-az")));
    inputs.push_back(TagValueOwned::fromRaw(value::makeNewString("long-owned-string-by")));
    ASSERT_BSONOBJ_EQ(BSON("" << "long-owned-string-az"), toBson(run(*clone, inputs).view()));
}

TEST_F(AggAccumulatorTest, MaxHeapMemUsage) {
    auto accumulator = inputAccumulator<CompactMaxHashAggAccumulator>();
    checkHeapMemUsage(accumulator);
    checkHeapMemUsageAfterMerge(accumulator);
}

TEST_F(AggAccumulatorTest, MaxSinglePartialSerialization) {
    checkSinglePartialSerialization(inputAccumulator<CompactMaxHashAggAccumulator>());
}

TEST_F(AggAccumulatorTest, MaxEmptyPartialSerialization) {
    checkMergeWithEmptyRange(inputAccumulator<CompactMaxHashAggAccumulator>());
}

TEST_F(AggAccumulatorTest, MaxOneByOnePartialSerialization) {
    checkPerElementPartialSerialization(inputAccumulator<CompactMaxHashAggAccumulator>());
}

TEST_F(AggAccumulatorTest, MaxSplitPartialSerialization) {
    checkSplitPartialSerializationMatchesExpected(inputAccumulator<CompactMaxHashAggAccumulator>());
}

TEST_F(AggAccumulatorTest, MaxPartialMergeUsesCollatorAndOwnsValue) {
    CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kReverseString);
    auto accumulator = collatedAccumulator<CompactMaxHashAggAccumulator>(collator);
    const auto low = TagValueOwned::fromRaw(value::makeNewString("long-owned-string-by"));
    const auto high = TagValueOwned::fromRaw(value::makeNewString("long-owned-string-az"));
    const auto lowPartial = getPartial(accumulator, sequence({low.view()}));
    const auto highPartial = getPartial(accumulator, sequence({high.view()}));

    withState(accumulator, [&](std::byte* buffer) {
        accumulator.mergePartial(buffer, lowPartial.view());
        accumulator.mergePartial(buffer, highPartial.view());
        value::OwnedValueAccessor result;
        accumulator.finalize(buffer, result);
        ASSERT_NE(result.getViewOfValue().value, highPartial.value());
        ASSERT_THAT(result.getViewOfValue(), IdenticalTo(high.view()));
    });
}

TEST_F(AggAccumulatorTest, SumAndPushLayout) {
    CompactStateLayout layout;
    // Derive the expected offsets from sizeof/alignof, since the size of the standard library types
    // inside these states (e.g. std::vector) varies by platform and build mode.
    constexpr auto alignUp = [](size_t n, size_t alignment) {
        return (n + alignment - 1) & ~(alignment - 1);
    };
    constexpr size_t sumOffset = 0;
    constexpr size_t pushOffset =
        alignUp(sumOffset + sizeof(value::DoubleDoubleSumState), alignof(CompactPushState));
    constexpr size_t layoutAlignment =
        std::max(alignof(value::DoubleDoubleSumState), alignof(CompactPushState));
    ASSERT_EQ(sumOffset, layout.add<value::DoubleDoubleSumState>().offset());
    ASSERT_EQ(pushOffset, layout.add<CompactPushState>().offset());
    ASSERT_EQ(pushOffset + sizeof(CompactPushState), layout.size());
    ASSERT_EQ(layoutAlignment, layout.alignment());
    ASSERT_FALSE(layout.triviallyDestructible());
}

}  // namespace
}  // namespace mongo::sbe
