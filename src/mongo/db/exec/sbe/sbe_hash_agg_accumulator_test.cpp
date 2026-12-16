// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

/**
 * This file contains tests for sbe::HashAggStage.
 */

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/exec/sbe/expressions/compile_ctx.h"
#include "mongo/db/exec/sbe/expressions/expression.h"
#include "mongo/db/exec/sbe/sbe_plan_stage_test.h"
#include "mongo/db/exec/sbe/stages/hash_agg_accumulator.h"
#include "mongo/db/exec/sbe/stages/hashagg_base.h"
#include "mongo/db/exec/sbe/stages/min_max_n_heap.h"
#include "mongo/db/exec/sbe/stages/stages.h"
#include "mongo/db/exec/sbe/values/bson.h"
#include "mongo/db/exec/sbe/values/row.h"
#include "mongo/db/exec/sbe/values/slot.h"
#include "mongo/db/exec/sbe/values/util.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/exec/sbe/vm/vm.h"
#include "mongo/db/query/collation/collator_interface.h"
#include "mongo/db/query/collation/collator_interface_mock.h"
#include "mongo/platform/decimal128.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/scopeguard.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <utility>
#include <vector>


namespace mongo::sbe {
// The capped accumulators (push, addToSet) now take their size cap as a constructor argument
// rather than reading a server parameter. Tests that do not exercise cap enforcement pass the
// former default cap (100MB), which is large enough never to trigger. The cap is lowered to an
// int32 in the VM builtins, so this must fit in an int32.
static constexpr int64_t kDefaultCap = 100 * 1024 * 1024;

class HashAggAccumulatorTest : public unittest::Test {
public:
    void setUp() override {
        unittest::Test::setUp();

        _mockSpilledAggregateStorage.clear();

        _table.clear();
        _table.emplace(std::make_pair(
            value::MaterializedRow(0),  // The key is not relevant to testing the accumulator.
            value::MaterializedRow(1))  // The one value in this row stores the accumulator's state.
        );
        _tableEntryIt = _table.begin();

        // The '_accumulatorState' accessor is a view into the accumulator's table entry.
        _accumulatorState = std::make_unique<HashAggAccessor>(
            _tableEntryIt,
            0 /* The first and only column in the row that '_tableEntryIt' references. */);

        auto env = std::make_unique<RuntimeEnvironment>();

        _inSlot = env->registerSlot(value::TypeTags::Nothing, 0, false, &_slotIdGenerator);
        _spillSlot = env->registerSlot(value::TypeTags::Nothing, 0, false, &_slotIdGenerator);
        _outSlot = _slotIdGenerator.generate();

        _collatorSlot =
            env->registerSlot(value::TypeTags::collator,
                              value::bitcastFrom<CollatorInterface*>(new CollatorInterfaceMock(
                                  CollatorInterfaceMock::MockType::kToLowerString)),
                              true, /* owned */
                              &_slotIdGenerator);

        _compileCtx = std::make_unique<CompileCtx>(std::move(env));
    }

    void tearDown() override {
        unittest::Test::tearDown();
    }

protected:
    HashAggAccessor& accumulatorState() {
        return *_accumulatorState;
    }

    value::SlotId generateSlotId() {
        return _slotIdGenerator.generate();
    }

    value::SlotIdGenerator& slotIdGenerator() {
        return _slotIdGenerator;
    }

    CompileCtx& compileContext() {
        return *_compileCtx;
    }

    value::SlotId inSlot() const {
        return _inSlot;
    }

    value::SlotId spillSlot() const {
        return _spillSlot;
    }

    value::SlotId outSlot() const {
        return _outSlot;
    }

    value::SlotId collatorSlot() const {
        return _collatorSlot;
    }

    RuntimeEnvironment::Accessor& inAccessor() const {
        return *_compileCtx->getRuntimeEnvAccessor(_inSlot);
    }

    RuntimeEnvironment::Accessor& spillAccessor() const {
        return *_compileCtx->getRuntimeEnvAccessor(_spillSlot);
    }

    void moveAccumulatorStateToMockSpillStorage() {
        _mockSpilledAggregateStorage.emplace_back();
        _mockSpilledAggregateStorage.back().reset(_accumulatorState->copyOrMoveValue());
    }

    bool isMockSpillStorageEmpty() const {
        return _mockSpilledAggregateStorage.empty();
    }

    std::pair<value::TypeTags, value::Value> consumePartialAggregateFromMockSpillStorage() {
        invariant(!_mockSpilledAggregateStorage.empty());
        ON_BLOCK_EXIT([&]() { _mockSpilledAggregateStorage.pop_front(); });
        return _mockSpilledAggregateStorage.front().copyOrMoveValue().releaseToRaw();
    }

private:
    /**
     * The test fixture maintains a hash agg table with one row whose value has one column that
     * stores the accumulator's state.
     */
    TableType _table;
    typename TableType::iterator _tableEntryIt;

    std::unique_ptr<HashAggAccessor> _accumulatorState;

    value::SlotIdGenerator _slotIdGenerator;
    std::unique_ptr<CompileCtx> _compileCtx;

    value::SlotId _inSlot;
    value::SlotId _spillSlot;
    value::SlotId _outSlot;
    value::SlotId _collatorSlot;

    std::deque<value::OwnedValueAccessor> _mockSpilledAggregateStorage;
};

TEST_F(HashAggAccumulatorTest, ArithmeticAverageHashAggAccumulatorTerminal) {
    ArithmeticAverageHashAggAccumulatorTerminal accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    //
    // Test the general case: add several values and ensure the result is the average value.
    //
    accumulator.initialize(bytecode, accumulatorState());

    // Input 10 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(10));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 90 to the accumulator.
    inAccessor().reset(value::TagValueView::numberDouble(90));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a string to the accumulator, which we expect it to ignore.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeSmallString(":/")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 200 to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeCopyDecimal(Decimal128(200))));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT_EQ(tagResult, value::TypeTags::NumberDecimal);
    ASSERT_EQ(value::bitcastTo<Decimal128>(valResult), Decimal128(100));

    //
    // Test that we can reinitialize the same accumulator and use it again.
    //
    accumulator.initialize(bytecode, accumulatorState());

    // Input 10 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(10));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 90 to the accumulator.
    inAccessor().reset(value::TagValueView::numberDouble(90));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto result = accumulatorState().getViewOfValue();
    ASSERT_EQ(result.tag, value::TypeTags::NumberDouble);
    ASSERT_EQ(value::bitcastTo<double>(result.value), double{50});
}

TEST_F(HashAggAccumulatorTest, ArithmeticAverageHashAggAccumulatorTerminalEmpty) {
    ArithmeticAverageHashAggAccumulatorTerminal accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    //
    // Accumulating any empty list of values should produce a null value.
    //
    accumulator.initialize(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT_EQ(tagResult, value::TypeTags::Null);
}

TEST_F(HashAggAccumulatorTest, ArithmeticAverageHashAggAccumulatorTerminalSpilled) {
    ArithmeticAverageHashAggAccumulatorTerminal accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());
    accumulator.prepareForMerge(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    // Input 4 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(4));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 40 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(40));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Input 400 to the accumulator.
    inAccessor().reset(value::TagValueView::numberDouble(400));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 4,000 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(4000));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Spill and then reset the empty accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Input 40,000 to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeCopyDecimal(Decimal128(40000))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 400,000 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt64(400000));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Merge each of the spilled partial aggregates.
    value::MaterializedRow mergedAggregate(1);
    value::MaterializedSingleRowAccessor mergedAggregateAccessor(mergedAggregate, 0);
    auto [tagRecovered, valRecovered] = consumePartialAggregateFromMockSpillStorage();
    mergedAggregate.reset(0, value::TagValueOwned::fromRaw(tagRecovered, valRecovered));

    while (!isMockSpillStorageEmpty()) {
        spillAccessor().reset(
            value::TagValueOwned::fromRaw(consumePartialAggregateFromMockSpillStorage()));
        accumulator.merge(bytecode, mergedAggregateAccessor);
    }

    // Repopulate the accumulator's state slot with the merged aggregate value so that we can
    // finalize it and validate the result.
    accumulatorState().reset(mergedAggregate.copyOrMoveValue(0));
    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT_EQ(tagResult, value::TypeTags::NumberDecimal);
    ASSERT_EQ(value::bitcastTo<Decimal128>(valResult), Decimal128(74074));
}

TEST_F(HashAggAccumulatorTest, ArithmeticAverageHashAggAccumulatorPartial) {
    ArithmeticAverageHashAggAccumulatorPartial accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    //
    // Test the general case: add several values and ensure the result is the average value
    // reprsented as a partial sum in the format that the merging node expects to see.
    //
    accumulator.initialize(bytecode, accumulatorState());

    // Input 10 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(10));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 90 to the accumulator.
    inAccessor().reset(value::TagValueView::numberDouble(90));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a string to the accumulator, which we expect it to ignore.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeSmallString(":/")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 200 to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeCopyDecimal(Decimal128(200))));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT_EQ(tagResult, value::TypeTags::Object);
    // Convert the result to BSON to simplify the comparison.
    auto resultObj = [&]() {
        BSONObjBuilder resultBuilder;
        bson::convertToBsonObj(resultBuilder, value::getObjectView(valResult));
        return resultBuilder.obj();
    }();
    ASSERT_BSONOBJ_EQ_UNORDERED(BSON("count" << 3 << "ps" << BSON_ARRAY(1 << 100 << 0 << 200)),
                                resultObj);

    //
    // Test that we can reinitialize the same accumulator and use it again.
    //
    accumulator.initialize(bytecode, accumulatorState());

    // Input 10 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(10));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 90 to the accumulator.
    inAccessor().reset(value::TagValueView::numberDouble(90));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto result = accumulatorState().getViewOfValue();
    ASSERT_EQ(result.tag, value::TypeTags::Object);
    resultObj = [&]() {
        BSONObjBuilder resultBuilder;
        bson::convertToBsonObj(resultBuilder, value::getObjectView(result.value));
        return resultBuilder.obj();
    }();
    ASSERT_BSONOBJ_EQ_UNORDERED(BSON("count" << 2 << "ps" << BSON_ARRAY(1 << 100 << 0)), resultObj);
}

TEST_F(HashAggAccumulatorTest, ArithmeticAverageHashAggAccumulatorPartialEmpty) {
    ArithmeticAverageHashAggAccumulatorPartial accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    //
    // Accumulating any empty list of values should produce an empty partial sum.
    //
    accumulator.initialize(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT_EQ(tagResult, value::TypeTags::Object);
    // Convert the result to BSON to simplify the comparison.
    auto resultObj = [&]() {
        BSONObjBuilder resultBuilder;
        bson::convertToBsonObj(resultBuilder, value::getObjectView(valResult));
        return resultBuilder.obj();
    }();
    ASSERT_BSONOBJ_EQ_UNORDERED(BSON("count" << 0 << "ps" << BSON_ARRAY(16 << 0 << 0)), resultObj);
}

TEST_F(HashAggAccumulatorTest, ArithmeticAverageHashAggAccumulatorPartialSpilled) {
    ArithmeticAverageHashAggAccumulatorPartial accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());
    accumulator.prepareForMerge(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    // Input 4 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(4));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 40 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(40));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Input 400 to the accumulator.
    inAccessor().reset(value::TagValueView::numberDouble(400));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 4,000 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(4000));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Spill and then reset the empty accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Input 40,000 to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeCopyDecimal(Decimal128(40000))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 400,000 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt64(400000));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Merge each of the spilled partial aggregates.
    value::MaterializedRow mergedAggregate(1);
    value::MaterializedSingleRowAccessor mergedAggregateAccessor(mergedAggregate, 0);
    auto [tagRecovered, valRecovered] = consumePartialAggregateFromMockSpillStorage();
    mergedAggregate.reset(0, value::TagValueOwned::fromRaw(tagRecovered, valRecovered));

    while (!isMockSpillStorageEmpty()) {
        spillAccessor().reset(
            value::TagValueOwned::fromRaw(consumePartialAggregateFromMockSpillStorage()));
        accumulator.merge(bytecode, mergedAggregateAccessor);
    }

    // Repopulate the accumulator's state slot with the merged aggregate value so that we can
    // finalize it and validate the result.
    accumulatorState().reset(mergedAggregate.copyOrMoveValue(0));
    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT_EQ(tagResult, value::TypeTags::Object);
    // Convert the result to BSON to simplify the comparison.
    auto resultObj = [&]() {
        BSONObjBuilder resultBuilder;
        bson::convertToBsonObj(resultBuilder, value::getObjectView(valResult));
        return resultBuilder.obj();
    }();
    ASSERT_BSONOBJ_EQ_UNORDERED(BSON("count" << 6 << "ps" << BSON_ARRAY(1 << 404444 << 0 << 40000)),
                                resultObj);
}

namespace {
BSONArray sortSbeArray(value::TypeTags tagArray, value::Value valArray) {
    std::vector<std::pair<value::TypeTags, value::Value>> elementValues;
    value::arrayForEach(tagArray, valArray, [&](value::TypeTags tag, value::Value val) {
        elementValues.emplace_back(tag, val);
    });

    std::sort(elementValues.begin(),
              elementValues.end(),
              [](std::pair<value::TypeTags, value::Value>& left,
                 std::pair<value::TypeTags, value::Value>& right) {
                  auto [tagComparison, valComparison] =
                      value::compareValue(left.first, left.second, right.first, right.second);
                  ASSERT_EQ(tagComparison, value::TypeTags::NumberInt32);
                  return value::bitcastTo<int32_t>(valComparison) < 0;
              });

    BSONArrayBuilder builder;
    for (auto [tag, val] : elementValues) {
        bson::appendValueToBsonArr(builder, tag, val);
    }
    return builder.arr();
}
}  // namespace

TEST_F(HashAggAccumulatorTest, AddToSetHashAggAccumulator) {
    AddToSetHashAggAccumulator accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none, kDefaultCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    //
    // Test the general case: add several values and ensure the result is an array that includes
    // each value exactly once.
    //
    accumulator.initialize(bytecode, accumulatorState());

    // Input 1 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 2 to the accumulator.
    inAccessor().reset(value::TagValueView::numberDouble(2));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeSmallString("3")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 4 to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeCopyDecimal(Decimal128(4))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a duplicate 1 to the accumulator.
    inAccessor().reset(value::TagValueView::numberDouble(1));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a duplicate 2 to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeCopyDecimal(Decimal128(2))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a duplicate string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeSmallString("3")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a duplicate 4 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(4));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT_EQ(tagResult, value::TypeTags::Array);
    ASSERT_BSONOBJ_EQ(BSON_ARRAY(1 << 2 << 4 << "3"), sortSbeArray(tagResult, valResult));

    //
    // Test that we can reinitialize the same accumulator and use it again.
    //
    accumulator.initialize(bytecode, accumulatorState());

    // Input 1 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 10 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(10));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a duplicate 1 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto result = accumulatorState().getViewOfValue();
    ASSERT_BSONOBJ_EQ(BSON_ARRAY(1 << 10), sortSbeArray(result.tag, result.value));
}

TEST_F(HashAggAccumulatorTest, AddToSetHashAggAccumulatorEmpty) {
    AddToSetHashAggAccumulator accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none, kDefaultCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    //
    // Accumulating any empty list of values should produce a Nothing value.
    //
    accumulator.initialize(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT_EQ(tagResult, value::TypeTags::Nothing);
}

TEST_F(HashAggAccumulatorTest, SetUnionHashAggAccumulator) {
    SetUnionHashAggAccumulator accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none, kDefaultCap);
    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());
    accumulator.initialize(bytecode, accumulatorState());
    auto input = BSON("values" << BSON_ARRAY(1 << 2 << 1 << "a heap-allocated string"));
    inAccessor().reset(bson::convertToOwned(input.firstElement()));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());
    auto result = accumulatorState().getViewOfValue();
    ASSERT_EQ(result.tag, value::TypeTags::Array);
    ASSERT_BSONOBJ_EQ(BSON_ARRAY(1 << 2 << "a heap-allocated string"),
                      sortSbeArray(result.tag, result.value));
}

TEST_F(HashAggAccumulatorTest, AddToSetHashAggAccumulatorWithCollator) {
    AddToSetHashAggAccumulator accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), collatorSlot(), kDefaultCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    // Input an accurate string to the accumulator.
    inAccessor().reset(
        value::TagValueOwned::fromRaw(value::makeNewString("mY codE NEVer has anY buGs")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a second accurate string to the accumulator.
    inAccessor().reset(
        value::TagValueOwned::fromRaw(value::makeNewString("I doN't nEed TO bACK up My data")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a duplicate (up to the collation) of the first string to the accumulator.
    inAccessor().reset(
        value::TagValueOwned::fromRaw(value::makeNewString("my code never has any bugs")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a duplicate (up to the collation) of the second string to the accumulator.
    inAccessor().reset(
        value::TagValueOwned::fromRaw(value::makeNewString("i don't need to back up my data")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input an exact duplicate of the first string to the accumulator.
    inAccessor().reset(
        value::TagValueOwned::fromRaw(value::makeNewString("mY codE NEVer has anY buGs")));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT_BSONOBJ_EQ(BSON_ARRAY("I doN't nEed TO bACK up My data" << "mY codE NEVer has anY buGs"),
                      sortSbeArray(tagResult, valResult));
}

TEST_F(HashAggAccumulatorTest, AddToSetHashAggAccumulatorSpilled) {
    AddToSetHashAggAccumulator accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none, kDefaultCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());
    accumulator.prepareForMerge(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    // Input 1 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 2 to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeCopyDecimal(Decimal128(2))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a duplicate 1 to the accumulator.
    inAccessor().reset(value::TagValueView::numberDouble(1));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString("3")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Input 2 to the accumulator.
    inAccessor().reset(value::TagValueView::numberDouble(2));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 1 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a duplicate 2 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt64(2));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Spill and then reset the empty accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Input 1 to the accumulator.
    inAccessor().reset(value::TagValueView::numberDouble(1));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString("3")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Merge each of the spilled partial aggregates.
    value::MaterializedRow mergedAggregate(1);
    value::MaterializedSingleRowAccessor mergedAggregateAccessor(mergedAggregate, 0);
    auto [tagRecovered, valRecovered] = consumePartialAggregateFromMockSpillStorage();
    mergedAggregate.reset(0, value::TagValueOwned::fromRaw(tagRecovered, valRecovered));

    while (!isMockSpillStorageEmpty()) {
        spillAccessor().reset(
            value::TagValueOwned::fromRaw(consumePartialAggregateFromMockSpillStorage()));
        accumulator.merge(bytecode, mergedAggregateAccessor);
    }

    // Repopulate the accumulator's state slot with the merged aggregate value so that we can
    // finalize it and validate the result.
    accumulatorState().reset(mergedAggregate.copyOrMoveValue(0));
    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT_BSONOBJ_EQ(BSON_ARRAY(1 << 2 << "3"), sortSbeArray(tagResult, valResult));
}

TEST_F(HashAggAccumulatorTest, AddToSetHashAggAccumulatorWithCollatorSpilled) {
    AddToSetHashAggAccumulator accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), collatorSlot(), kDefaultCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());
    accumulator.prepareForMerge(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    // Input an accurate string to the accumulator.
    inAccessor().reset(
        value::TagValueOwned::fromRaw(value::makeNewString("mY codE NEVer has anY buGs")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a second accurate string to the accumulator.
    inAccessor().reset(
        value::TagValueOwned::fromRaw(value::makeNewString("I doN't nEed TO bACK up My data")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Input a duplicate (up to the collation) of the first string to the accumulator.
    inAccessor().reset(
        value::TagValueOwned::fromRaw(value::makeNewString("my code never has any bugs")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Input a duplicate (up to the collation) of the second string to the accumulator.
    inAccessor().reset(
        value::TagValueOwned::fromRaw(value::makeNewString("i don't need to back up my data")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a third string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(
        value::makeNewString("thIS BuG iS ProBaBlY causeD By The cOMPiLEr")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Merge each of the spilled partial aggregates.
    value::MaterializedRow mergedAggregate(1);
    value::MaterializedSingleRowAccessor mergedAggregateAccessor(mergedAggregate, 0);
    auto [tagRecovered, valRecovered] = consumePartialAggregateFromMockSpillStorage();
    mergedAggregate.reset(0, value::TagValueOwned::fromRaw(tagRecovered, valRecovered));

    while (!isMockSpillStorageEmpty()) {
        spillAccessor().reset(
            value::TagValueOwned::fromRaw(consumePartialAggregateFromMockSpillStorage()));
        accumulator.merge(bytecode, mergedAggregateAccessor);
    }

    // Repopulate the accumulator's state slot with the merged aggregate value so that we can
    // finalize it and validate the result.
    accumulatorState().reset(mergedAggregate.copyOrMoveValue(0));
    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT_BSONOBJ_EQ(BSON_ARRAY("I doN't nEed TO bACK up My data"
                                 << "mY codE NEVer has anY buGs"
                                 << "thIS BuG iS ProBaBlY causeD By The cOMPiLEr"),
                      sortSbeArray(tagResult, valResult));
}

TEST_F(HashAggAccumulatorTest, AddToSetHashAggAccumulatorEnforcesCap) {
    int64_t sizeCap = 192;
    AddToSetHashAggAccumulator accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none, sizeCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());
    accumulator.prepareForMerge(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    // Input a 64-byte string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(64, 'a'))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a second 64-byte string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(64, 'b'))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a duplicate of the first string. This addition should not exceed the cap, because it
    // does not add a new element.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(64, 'a'))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a third string to the accumulator, which we expect to overflow the cap.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(64, 'c'))));
    ASSERT_THROWS_CODE(accumulator.accumulate(bytecode, accumulatorState()),
                       DBException,
                       ErrorCodes::ExceededMemoryLimit);
}

TEST_F(HashAggAccumulatorTest, AddToSetHashAggAccumulatorEnforcesCapSpilled) {
    int64_t sizeCap = 192;
    AddToSetHashAggAccumulator accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none, sizeCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());
    accumulator.prepareForMerge(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    // Input a 64-byte string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(64, 'a'))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a second 64-byte string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(64, 'b'))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Input a duplicate of the first string.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(64, 'a'))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Input a duplicate of the second string.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(64, 'b'))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a third string to the accumulator, which will overflow the cap during merging.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(64, 'c'))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Merge each of the spilled partial aggregates.
    value::MaterializedRow mergedAggregate(1);
    value::MaterializedSingleRowAccessor mergedAggregateAccessor(mergedAggregate, 0);
    auto [tagRecovered, valRecovered] = consumePartialAggregateFromMockSpillStorage();
    mergedAggregate.reset(0, value::TagValueOwned::fromRaw(tagRecovered, valRecovered));

    while (true) {
        spillAccessor().reset(
            value::TagValueOwned::fromRaw(consumePartialAggregateFromMockSpillStorage()));

        if (isMockSpillStorageEmpty()) {
            // This is the last partial aggregate, which we expect to exceed the cap.
            ASSERT_THROWS_CODE(accumulator.merge(bytecode, mergedAggregateAccessor),
                               DBException,
                               ErrorCodes::ExceededMemoryLimit);
            break;
        }

        accumulator.merge(bytecode, mergedAggregateAccessor);
    }
}

TEST_F(HashAggAccumulatorTest, PushHashAggAccumulator) {
    PushHashAggAccumulator accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none, kDefaultCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    //
    // Test the general case: add several values and ensure the result is an array of those values.
    //
    accumulator.initialize(bytecode, accumulatorState());

    // Input 1 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 2 to the accumulator.
    inAccessor().reset(value::TagValueView::numberDouble(2));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeSmallString("3")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 4 to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeCopyDecimal(Decimal128(4))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input an array into the accumulator.
    auto [tagInput, valInput] = value::makeNewArray();
    inAccessor().reset(value::TagValueOwned::fromRaw(tagInput, valInput));
    ASSERT(tagInput == value::TypeTags::Array);
    value::getArrayView(valInput)->push_back_raw(value::TypeTags::NumberInt64,
                                                 value::bitcastFrom<int64_t>(5));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT(value::isArray(tagResult));
    auto resultArr = [&]() {
        BSONArrayBuilder resultBuilder;
        bson::convertToBsonArr(resultBuilder, value::ArrayEnumerator(tagResult, valResult));
        return resultBuilder.arr();
    }();
    ASSERT_BSONOBJ_EQ(BSON_ARRAY(1 << 2 << "3" << 4 << BSON_ARRAY(5)), resultArr);

    //
    // Test that we can reinitialize the same accumulator and use it again.
    //
    accumulator.initialize(bytecode, accumulatorState());

    // Input 1 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input another 1 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto result = accumulatorState().getViewOfValue();
    std::tie(tagResult, valResult) = {result.tag, result.value};
    ASSERT(value::isArray(tagResult));
    resultArr = [&]() {
        BSONArrayBuilder resultBuilder;
        bson::convertToBsonArr(resultBuilder, value::ArrayEnumerator(tagResult, valResult));
        return resultBuilder.arr();
    }();
    ASSERT_BSONOBJ_EQ(BSON_ARRAY(1 << 1), resultArr);
}

TEST_F(HashAggAccumulatorTest, PushHashAggAccumulatorEmpty) {
    PushHashAggAccumulator accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none, kDefaultCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    //
    // Accumulating any empty list of values should produce a Nothing value.
    //
    accumulator.initialize(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT_EQ(tagResult, value::TypeTags::Nothing);
}

TEST_F(HashAggAccumulatorTest, PushHashAggAccumulatorSpilled) {
    PushHashAggAccumulator accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none, kDefaultCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());
    accumulator.prepareForMerge(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    // Input 1 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 2 to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeCopyDecimal(Decimal128(2))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString("3")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Input 4 to the accumulator.
    inAccessor().reset(value::TagValueView::numberDouble(4));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input an array to the accumulator.
    auto [tagInput, valInput] = value::makeNewArray();
    inAccessor().reset(value::TagValueOwned::fromRaw(tagInput, valInput));
    ASSERT(tagInput == value::TypeTags::Array);
    value::getArrayView(valInput)->push_back_raw(value::TypeTags::NumberInt64,
                                                 value::bitcastFrom<int64_t>(5));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Spill and then reset the empty accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Input 6 to the accumulator.
    inAccessor().reset(value::TagValueView::numberDouble(6));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString("7")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Merge each of the spilled partial aggregates.
    value::MaterializedRow mergedAggregate(1);
    value::MaterializedSingleRowAccessor mergedAggregateAccessor(mergedAggregate, 0);
    auto [tagRecovered, valRecovered] = consumePartialAggregateFromMockSpillStorage();
    mergedAggregate.reset(0, value::TagValueOwned::fromRaw(tagRecovered, valRecovered));

    while (!isMockSpillStorageEmpty()) {
        spillAccessor().reset(
            value::TagValueOwned::fromRaw(consumePartialAggregateFromMockSpillStorage()));
        accumulator.merge(bytecode, mergedAggregateAccessor);
    }

    // Repopulate the accumulator's state slot with the merged aggregate value so that we can
    // finalize it and validate the result.
    accumulatorState().reset(mergedAggregate.copyOrMoveValue(0));
    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT(value::isArray(tagResult));
    auto resultArr = [&]() {
        BSONArrayBuilder resultBuilder;
        bson::convertToBsonArr(resultBuilder, value::ArrayEnumerator(tagResult, valResult));
        return resultBuilder.arr();
    }();
    ASSERT_BSONOBJ_EQ(BSON_ARRAY(1 << 2 << "3" << 4 << BSON_ARRAY(5) << 6 << "7"), resultArr);
}

TEST_F(HashAggAccumulatorTest, PushMergeTransfersRecoveredElements) {
    PushHashAggAccumulator accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none, kDefaultCap);
    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());
    accumulator.prepareForMerge(compileContext(), &accumulatorState());
    accumulator.initialize(bytecode, accumulatorState());
    auto string = value::TagValueOwned::fromRaw(
        value::makeNewString("A string long enough to require a heap allocation"));
    inAccessor().reset(std::move(string));
    accumulator.accumulate(bytecode, accumulatorState());
    spillAccessor().reset(accumulatorState().copyOrMoveValue());
    const auto spillValue = spillAccessor().getViewOfValue().value;
    auto values =
        value::getArrayView(spillValue)->getAt(static_cast<size_t>(vm::AggArrayWithSize::kValues));
    const auto stringValue = value::getArrayView(values.value)->getAt(0).value;
    value::MaterializedRow merged(1);
    value::MaterializedSingleRowAccessor mergedAccessor(merged, 0);
    accumulator.merge(bytecode, mergedAccessor);
    // Release the spill row before inspecting the merged value: the destination must own it.
    spillAccessor().reset(value::TagValueView::nothing());
    accumulatorState().reset(merged.copyOrMoveValue(0));
    accumulator.finalize(bytecode, accumulatorState());
    auto [tag, val] = accumulatorState().getViewOfValue();
    ASSERT_EQ(tag, value::TypeTags::Array);
    ASSERT_EQ(value::getArrayView(val)->getAt(0).value, stringValue);
}

TEST_F(HashAggAccumulatorTest, PushMergeTransfersMultipleNestedPartialsIntoNonemptyArray) {
    PushHashAggAccumulator accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none, kDefaultCap);
    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());
    accumulator.prepareForMerge(compileContext(), &accumulatorState());

    value::MaterializedRow merged(1);
    value::MaterializedSingleRowAccessor mergedAccessor(merged, 0);
    BSONArrayBuilder expected;
    std::vector<value::TagValueView> transferred;
    for (int partial = 0; partial < 3; ++partial) {
        accumulator.initialize(bytecode, accumulatorState());
        for (int i = 0; i < 32; ++i) {
            const auto text = std::string(64, 'a' + partial) + std::to_string(i);
            auto nested = value::TagValueOwned::fromRaw(value::makeNewArray());
            auto* array = value::getArrayView(nested.value());
            array->push_back_raw(value::makeNewString(text));
            auto object = value::TagValueOwned::fromRaw(value::makeNewObject());
            value::getObjectView(object.value())
                ->push_back_raw("value", value::makeNewString(text));
            array->push_back(std::move(object));
            inAccessor().reset(std::move(nested));
            accumulator.accumulate(bytecode, accumulatorState());
            expected << BSON_ARRAY(text << BSON("value" << text));
        }

        if (partial == 0) {
            mergedAccessor.reset(accumulatorState().copyOrMoveValue());
            continue;
        }
        spillAccessor().reset(accumulatorState().copyOrMoveValue());
        const auto source = spillAccessor().getViewOfValue();
        const auto values = value::getArrayView(source.value)
                                ->getAt(static_cast<size_t>(vm::AggArrayWithSize::kValues));
        auto* array = value::getArrayView(values.value);
        for (size_t i = 0; i < array->size(); ++i) {
            transferred.push_back(array->getAt(i));
        }
        accumulator.merge(bytecode, mergedAccessor);
        spillAccessor().reset(value::TagValueView::nothing());
    }

    accumulatorState().reset(merged.copyOrMoveValue(0));
    accumulator.finalize(bytecode, accumulatorState());
    const auto result = accumulatorState().getViewOfValue();
    auto* array = value::getArrayView(result.value);
    ASSERT_EQ(array->size(), 96);
    for (size_t i = 0; i < transferred.size(); ++i) {
        ASSERT_EQ(array->getAt(32 + i).value, transferred[i].value);
    }
    BSONArrayBuilder actual;
    bson::convertToBsonArr(actual, value::ArrayEnumerator(result.tag, result.value));
    ASSERT_BSONOBJ_EQ(actual.arr(), expected.arr());
}

TEST_F(HashAggAccumulatorTest, PushHashAggAccumulatorEnforcesCap) {
    int64_t sizeCap = 192;
    PushHashAggAccumulator accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none, sizeCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());
    accumulator.prepareForMerge(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    // Input a 64-byte string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(64, 'a'))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a second 64-byte string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(64, 'b'))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a third string to the accumulator, which we expect to overflow the cap.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(64, 'c'))));
    ASSERT_THROWS_CODE(accumulator.accumulate(bytecode, accumulatorState()),
                       DBException,
                       ErrorCodes::ExceededMemoryLimit);
}

TEST_F(HashAggAccumulatorTest, PushHashAggAccumulatorIgnoresMissingInputsUnderCap) {
    constexpr int64_t sizeCap = 32;
    PushHashAggAccumulator accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none, sizeCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());
    accumulator.initialize(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());
    inAccessor().reset(value::TagValueView::nothing());
    for (int i = 0; i < 100; ++i) {
        accumulator.accumulate(bytecode, accumulatorState());
    }
    inAccessor().reset(value::TagValueView::numberInt32(2));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());
    auto [tag, val] = accumulatorState().getViewOfValue();
    ASSERT_EQ(tag, value::TypeTags::Array);
    BSONArrayBuilder result;
    bson::convertToBsonArr(result, value::ArrayEnumerator(tag, val));
    ASSERT_BSONOBJ_EQ(BSON_ARRAY(1 << 2), result.arr());
}

TEST_F(HashAggAccumulatorTest, AddToSetHashAggAccumulatorIgnoresMissingInputsUnderCap) {
    constexpr int64_t sizeCap = 32;
    AddToSetHashAggAccumulator accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none, sizeCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());
    accumulator.initialize(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());
    inAccessor().reset(value::TagValueView::nothing());
    for (int i = 0; i < 100; ++i) {
        accumulator.accumulate(bytecode, accumulatorState());
    }
    inAccessor().reset(value::TagValueView::numberInt32(2));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());
    auto [tag, val] = accumulatorState().getViewOfValue();
    ASSERT_EQ(tag, value::TypeTags::Array);
    ASSERT_BSONOBJ_EQ(BSON_ARRAY(1 << 2), sortSbeArray(tag, val));
}

TEST_F(HashAggAccumulatorTest, PushHashAggAccumulatorEnforcesCapSpilled) {
    int64_t sizeCap = 192;
    PushHashAggAccumulator accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none, sizeCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());
    accumulator.prepareForMerge(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    // Input a 32-byte string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(32, 'a'))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a second 32-byte string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(32, 'a'))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Input a third 32-byte string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(32, 'a'))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a fourth 32-byte string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(32, 'a'))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Input a fifth string to the accumulator, which will overflow the cap during merging.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(64, 'a'))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Merge each of the spilled partial aggregates.
    value::MaterializedRow mergedAggregate(1);
    value::MaterializedSingleRowAccessor mergedAggregateAccessor(mergedAggregate, 0);
    auto [tagRecovered, valRecovered] = consumePartialAggregateFromMockSpillStorage();
    mergedAggregate.reset(0, value::TagValueOwned::fromRaw(tagRecovered, valRecovered));

    while (true) {
        spillAccessor().reset(
            value::TagValueOwned::fromRaw(consumePartialAggregateFromMockSpillStorage()));

        if (isMockSpillStorageEmpty()) {
            // This is the last partial aggregate, which we expect to exceed the cap.
            ASSERT_THROWS_CODE(accumulator.merge(bytecode, mergedAggregateAccessor),
                               DBException,
                               ErrorCodes::ExceededMemoryLimit);
            break;
        }

        accumulator.merge(bytecode, mergedAggregateAccessor);
    }
}

TEST_F(HashAggAccumulatorTest, FirstHashAggAccumulator) {
    FirstHashAggAccumulator accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    //
    // Test the general case: add several values and ensure the result is the first value.
    //
    accumulator.initialize(bytecode, accumulatorState());

    // Input 1 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(
        "I am a very important value that will surely be saved by the accumulator!")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input an array into the accumulator.
    auto [tagInput, valInput] = value::makeNewArray();
    inAccessor().reset(value::TagValueOwned::fromRaw(tagInput, valInput));
    ASSERT(tagInput == value::TypeTags::Array);
    value::getArrayView(valInput)->push_back_raw(value::TypeTags::NumberInt64,
                                                 value::bitcastFrom<int64_t>(5));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT_EQ(tagResult, value::TypeTags::NumberInt32);
    ASSERT_EQ(value::bitcastTo<int32_t>(valResult), 1);

    //
    // Test that we can reinitialize the same accumulator and use it again.
    //
    accumulator.initialize(bytecode, accumulatorState());

    // Input a string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString("First among equals")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input another 1 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto accumState = accumulatorState().getViewOfValue();
    ASSERT(value::isString(accumState.tag));
    ASSERT_EQ(value::getStringView(accumState.tag, accumState.value), "First among equals");
}

TEST_F(HashAggAccumulatorTest, FirstHashAggAccumulatorEmpty) {
    FirstHashAggAccumulator accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    //
    // Accumulating any empty list of values should produce a Nothing value.
    //
    accumulator.initialize(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT_EQ(tagResult, value::TypeTags::Nothing);
}

TEST_F(HashAggAccumulatorTest, FirstHashAggAccumulatorSpilled) {
    FirstHashAggAccumulator accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());
    accumulator.prepareForMerge(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    // Input 1 to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeCopyDecimal(Decimal128(1))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString("2")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Input 3 to the accumulator.
    inAccessor().reset(value::TagValueView::numberDouble(3));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input an array to the accumulator.
    auto [tagInput, valInput] = value::makeNewArray();
    inAccessor().reset(value::TagValueOwned::fromRaw(tagInput, valInput));
    ASSERT(tagInput == value::TypeTags::Array);
    value::getArrayView(valInput)->push_back_raw(value::TypeTags::NumberInt64,
                                                 value::bitcastFrom<int64_t>(4));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Spill and then reset the empty accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Input 5 to the accumulator.
    inAccessor().reset(value::TagValueView::numberDouble(5));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString("6")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Merge each of the spilled partial aggregates.
    value::MaterializedRow mergedAggregate(1);
    value::MaterializedSingleRowAccessor mergedAggregateAccessor(mergedAggregate, 0);
    auto [tagRecovered, valRecovered] = consumePartialAggregateFromMockSpillStorage();
    mergedAggregate.reset(0, value::TagValueOwned::fromRaw(tagRecovered, valRecovered));

    while (!isMockSpillStorageEmpty()) {
        spillAccessor().reset(
            value::TagValueOwned::fromRaw(consumePartialAggregateFromMockSpillStorage()));
        accumulator.merge(bytecode, mergedAggregateAccessor);
    }

    // Repopulate the accumulator's state slot with the merged aggregate value so that we can
    // finalize it and validate the result.
    accumulatorState().reset(mergedAggregate.copyOrMoveValue(0));
    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT_EQ(tagResult, value::TypeTags::NumberDecimal);
    ASSERT_EQ(value::bitcastTo<Decimal128>(valResult), Decimal128(1));
}

TEST_F(HashAggAccumulatorTest, CountHashAggAccumulatorTerminal) {
    CountHashAggAccumulatorTerminal accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    //
    // Test the general case: add several values and ensure the result is the count.
    //
    accumulator.initialize(bytecode, accumulatorState());

    // Input 1 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString("Every value counts.")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input an array into the accumulator.
    auto [tagInput, valInput] = value::makeNewArray();
    inAccessor().reset(value::TagValueOwned::fromRaw(tagInput, valInput));
    ASSERT(tagInput == value::TypeTags::Array);
    value::getArrayView(valInput)->push_back_raw(value::TypeTags::NumberInt64,
                                                 value::bitcastFrom<int64_t>(3));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT_EQ(tagResult, value::TypeTags::NumberInt32);
    ASSERT_EQ(value::bitcastTo<int32_t>(valResult), 3);

    //
    // Test that we can reinitialize the same accumulator and use it again.
    //
    accumulator.initialize(bytecode, accumulatorState());

    // Input a string to the accumulator.
    inAccessor().reset(
        value::TagValueOwned::fromRaw(value::makeNewString("Another day, another value.")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input another 1 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto accumStateTagVal = accumulatorState().getViewOfValue();
    ASSERT_EQ(accumStateTagVal.tag, value::TypeTags::NumberInt32);
    ASSERT_EQ(value::bitcastTo<int32_t>(accumStateTagVal.value), 2);
}

TEST_F(HashAggAccumulatorTest, CountHashAggAccumulatorTerminalEmpty) {
    CountHashAggAccumulatorTerminal accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    //
    // Accumulating any empty list of values should produce 0.
    //
    accumulator.initialize(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT_EQ(tagResult, value::TypeTags::NumberInt32);
    ASSERT_EQ(value::bitcastTo<int32_t>(valResult), 0);
}

TEST_F(HashAggAccumulatorTest, CountHashAggAccumulatorTerminalLargeValue) {
    CountHashAggAccumulatorTerminal accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    //
    // Test adding 2^31 + 1 documents to the accumulator, which we expect to result in a
    // NumberInt64 instead of the nusual NumberInt32.
    //
    int64_t unusuallyLargeNumberOfDocuments =
        static_cast<int64_t>(std::numeric_limits<int32_t>::max()) + 1;

    // With optimizations disabled, it would take about 45 minutes to add all these values. Feel
    // free to enable this flag if have that kind of free time, but by default, we take the "else"
    // case, which artifically initializes the accumulator with the state it would have after adding
    // all these values.
#ifdef ENABLE_UNIT_TESTS_THAT_ARE_A_WASTE_OF_TIME
    accumulator.initialize(bytecode, accumulatorState());

    for (int64_t i = 0; i < unusuallyLargeNumberOfDocuments - 2; ++i) {
        inAccessor().reset(value::TagValueView::numberInt32(1));
        accumulator.accumulate(bytecode, accumulatorState());
    }
#else
    accumulatorState().reset(value::TagValueView::numberInt64(unusuallyLargeNumberOfDocuments - 2));
#endif

    // Add the last two values for real.
    for (int64_t i = unusuallyLargeNumberOfDocuments - 2; i < unusuallyLargeNumberOfDocuments;
         ++i) {
        inAccessor().reset(value::TagValueView::numberInt32(1));
        accumulator.accumulate(bytecode, accumulatorState());
    }

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT_EQ(tagResult, value::TypeTags::NumberInt64);
    ASSERT_EQ(value::bitcastTo<int64_t>(valResult), unusuallyLargeNumberOfDocuments);
}

TEST_F(HashAggAccumulatorTest, CountHashAggAccumulatorTerminalSpilled) {
    CountHashAggAccumulatorTerminal accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());
    accumulator.prepareForMerge(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    // Input 1 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 2 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(2));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Input 3 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(3));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 4 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(4));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Spill and then reset the empty accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Input 5 to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeCopyDecimal(Decimal128(5))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Merge each of the spilled partial aggregates.
    value::MaterializedRow mergedAggregate(1);
    value::MaterializedSingleRowAccessor mergedAggregateAccessor(mergedAggregate, 0);
    auto [tagRecovered, valRecovered] = consumePartialAggregateFromMockSpillStorage();
    mergedAggregate.reset(0, value::TagValueOwned::fromRaw(tagRecovered, valRecovered));

    while (!isMockSpillStorageEmpty()) {
        spillAccessor().reset(
            value::TagValueOwned::fromRaw(consumePartialAggregateFromMockSpillStorage()));
        accumulator.merge(bytecode, mergedAggregateAccessor);
    }

    // Repopulate the accumulator's state slot with the merged aggregate value so that we can
    // finalize it and validate the result.
    accumulatorState().reset(mergedAggregate.copyOrMoveValue(0));
    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT_EQ(tagResult, value::TypeTags::NumberInt32);
    ASSERT_EQ(value::bitcastTo<int32_t>(valResult), 5);
}

TEST_F(HashAggAccumulatorTest, CountHashAggAccumulatorPartial) {
    CountHashAggAccumulatorPartial accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    //
    // Test the general case: add several values and ensure the result is an array-serialized
    // DoubleDoubleSum representation of the count.
    //
    accumulator.initialize(bytecode, accumulatorState());

    // Input 1 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input a string to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString("Every value counts.")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input an array into the accumulator.
    auto [tagInput, valInput] = value::makeNewArray();
    inAccessor().reset(value::TagValueOwned::fromRaw(tagInput, valInput));
    ASSERT(tagInput == value::TypeTags::Array);
    value::getArrayView(valInput)->push_back_raw(value::TypeTags::NumberInt64,
                                                 value::bitcastFrom<int64_t>(3));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT(value::isArray(tagResult));
    auto resultArr = [&]() {
        BSONArrayBuilder resultBuilder;
        bson::convertToBsonArr(resultBuilder, value::ArrayEnumerator(tagResult, valResult));
        return resultBuilder.arr();
    }();
    ASSERT_BSONOBJ_EQ(BSON_ARRAY(16 << 3.0 << 0.0), resultArr);

    //
    // Test that we can reinitialize the same accumulator and use it again.
    //
    accumulator.initialize(bytecode, accumulatorState());

    // Input a string to the accumulator.
    inAccessor().reset(
        value::TagValueOwned::fromRaw(value::makeNewString("Another day, another value.")));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input another 1 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto accumStateTagVal = accumulatorState().getViewOfValue();
    ASSERT(value::isArray(accumStateTagVal.tag));
    resultArr = [&]() {
        BSONArrayBuilder resultBuilder;
        bson::convertToBsonArr(
            resultBuilder, value::ArrayEnumerator(accumStateTagVal.tag, accumStateTagVal.value));
        return resultBuilder.arr();
    }();
    ASSERT_BSONOBJ_EQ(BSON_ARRAY(16 << 2.0 << 0.0), resultArr);
}

TEST_F(HashAggAccumulatorTest, CountHashAggAccumulatorPartialEmpty) {
    CountHashAggAccumulatorPartial accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    //
    // Accumulating any empty list of values should produce 0 as an array-serialized
    // DoubleDoubleSum.
    //
    accumulator.initialize(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT(value::isArray(tagResult));
    auto resultArr = [&]() {
        BSONArrayBuilder resultBuilder;
        bson::convertToBsonArr(resultBuilder, value::ArrayEnumerator(tagResult, valResult));
        return resultBuilder.arr();
    }();
    ASSERT_BSONOBJ_EQ(BSON_ARRAY(16 << 0.0 << 0.0), resultArr);
}

TEST_F(HashAggAccumulatorTest, CountHashAggAccumulatorPartialSpilled) {
    CountHashAggAccumulatorPartial accumulator(
        outSlot(), spillSlot(), makeVariable(inSlot()), boost::none);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());
    accumulator.prepareForMerge(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    // Input 1 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 2 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(2));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Input 3 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(3));
    accumulator.accumulate(bytecode, accumulatorState());

    // Input 4 to the accumulator.
    inAccessor().reset(value::TagValueView::numberInt32(4));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Spill and then reset the empty accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Input 5 to the accumulator.
    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeCopyDecimal(Decimal128(5))));
    accumulator.accumulate(bytecode, accumulatorState());

    // Spill and reset the accumulator.
    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    // Merge each of the spilled partial aggregates.
    value::MaterializedRow mergedAggregate(1);
    value::MaterializedSingleRowAccessor mergedAggregateAccessor(mergedAggregate, 0);
    auto [tagRecovered, valRecovered] = consumePartialAggregateFromMockSpillStorage();
    mergedAggregate.reset(0, value::TagValueOwned::fromRaw(tagRecovered, valRecovered));

    while (!isMockSpillStorageEmpty()) {
        spillAccessor().reset(
            value::TagValueOwned::fromRaw(consumePartialAggregateFromMockSpillStorage()));
        accumulator.merge(bytecode, mergedAggregateAccessor);
    }

    // Repopulate the accumulator's state slot with the merged aggregate value so that we can
    // finalize it and validate the result.
    accumulatorState().reset(mergedAggregate.copyOrMoveValue(0));
    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT(value::isArray(tagResult));
    auto resultArr = [&]() {
        BSONArrayBuilder resultBuilder;
        bson::convertToBsonArr(resultBuilder, value::ArrayEnumerator(tagResult, valResult));
        return resultBuilder.arr();
    }();
    ASSERT_BSONOBJ_EQ(BSON_ARRAY(16 << 5.0 << 0.0), resultArr);
}

TEST_F(HashAggAccumulatorTest, MinNHashAggAccumulatorEstimateSizeIncludesMaxSizeExpr) {
    MinNHashAggAccumulator smallAccumulator(
        outSlot(),
        spillSlot(),
        makeVariable(inSlot()),
        boost::none,
        makeConstant(value::TypeTags::NumberInt64, value::bitcastFrom<int64_t>(3)),
        kDefaultCap);

    auto largeMaxSizeExpr =
        makeConstant(value::TypeTags::NumberInt64, value::bitcastFrom<int64_t>(3));
    for (int i = 0; i < 10; ++i) {
        largeMaxSizeExpr =
            makeFunction(EFn::kValueBlockAdd, largeMaxSizeExpr->clone(), largeMaxSizeExpr->clone());
    }

    MinNHashAggAccumulator largeAccumulator(outSlot(),
                                            spillSlot(),
                                            makeVariable(inSlot()),
                                            boost::none,
                                            largeMaxSizeExpr->clone(),
                                            kDefaultCap);

    ASSERT_LT(smallAccumulator.estimateSize(), largeAccumulator.estimateSize());
}

TEST_F(HashAggAccumulatorTest, MinNHashAggAccumulator) {
    MinNHashAggAccumulator accumulator(
        outSlot(),
        spillSlot(),
        makeVariable(inSlot()),
        boost::none,
        makeConstant(value::TypeTags::NumberInt64, value::bitcastFrom<int64_t>(3)),
        kDefaultCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    {
        auto [stateTag, stateVal] = accumulatorState().getViewOfValue();
        ASSERT(value::isArray(stateTag));
        auto* state = value::getArrayView(stateVal);
        auto* heap = value::getArrayView(state->getAt(0).value);
        ASSERT_EQ(heap->size(), 0u);
    }

    inAccessor().reset(value::TagValueView::numberInt32(5));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(2));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(8));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(9));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT(value::isArray(tagResult));
    auto resultArr = [&]() {
        BSONArrayBuilder resultBuilder;
        bson::convertToBsonArr(resultBuilder, value::ArrayEnumerator(tagResult, valResult));
        return resultBuilder.arr();
    }();
    ASSERT_BSONOBJ_EQ(BSON_ARRAY(1 << 2 << 5), resultArr);
}

TEST_F(HashAggAccumulatorTest, MinNHashAggAccumulatorEmpty) {
    MinNHashAggAccumulator accumulator(
        outSlot(),
        spillSlot(),
        makeVariable(inSlot()),
        boost::none,
        makeConstant(value::TypeTags::NumberInt64, value::bitcastFrom<int64_t>(3)),
        kDefaultCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT(value::isArray(tagResult));
    auto resultArr = [&]() {
        BSONArrayBuilder resultBuilder;
        bson::convertToBsonArr(resultBuilder, value::ArrayEnumerator(tagResult, valResult));
        return resultBuilder.arr();
    }();
    ASSERT_BSONOBJ_EQ(BSONArray(), resultArr);
}

TEST_F(HashAggAccumulatorTest, MinNHashAggAccumulatorIgnoresNulls) {
    MinNHashAggAccumulator accumulator(
        outSlot(),
        spillSlot(),
        makeVariable(inSlot()),
        boost::none,
        makeConstant(value::TypeTags::NumberInt64, value::bitcastFrom<int64_t>(3)),
        kDefaultCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(5));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView{value::TypeTags::Null, 0});
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView{value::TypeTags::Nothing, 0});
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(2));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT(value::isArray(tagResult));
    auto resultArr = [&]() {
        BSONArrayBuilder resultBuilder;
        bson::convertToBsonArr(resultBuilder, value::ArrayEnumerator(tagResult, valResult));
        return resultBuilder.arr();
    }();
    ASSERT_BSONOBJ_EQ(BSON_ARRAY(2 << 5), resultArr);
}

TEST_F(HashAggAccumulatorTest, MinNHashAggAccumulatorReinit) {
    MinNHashAggAccumulator accumulator(
        outSlot(),
        spillSlot(),
        makeVariable(inSlot()),
        boost::none,
        makeConstant(value::TypeTags::NumberInt64, value::bitcastFrom<int64_t>(2)),
        kDefaultCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(10));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(20));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    {
        auto [tagResult, valResult] = accumulatorState().getViewOfValue();
        ASSERT(value::isArray(tagResult));
        auto resultArr = [&]() {
            BSONArrayBuilder resultBuilder;
            bson::convertToBsonArr(resultBuilder, value::ArrayEnumerator(tagResult, valResult));
            return resultBuilder.arr();
        }();
        ASSERT_BSONOBJ_EQ(BSON_ARRAY(10 << 20), resultArr);
    }

    accumulator.initialize(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(5));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    {
        auto [tagResult, valResult] = accumulatorState().getViewOfValue();
        ASSERT(value::isArray(tagResult));
        auto resultArr = [&]() {
            BSONArrayBuilder resultBuilder;
            bson::convertToBsonArr(resultBuilder, value::ArrayEnumerator(tagResult, valResult));
            return resultBuilder.arr();
        }();
        ASSERT_BSONOBJ_EQ(BSON_ARRAY(1 << 5), resultArr);
    }
}

TEST_F(HashAggAccumulatorTest, MaxNHashAggAccumulator) {
    MaxNHashAggAccumulator accumulator(
        outSlot(),
        spillSlot(),
        makeVariable(inSlot()),
        boost::none,
        makeConstant(value::TypeTags::NumberInt64, value::bitcastFrom<int64_t>(3)),
        kDefaultCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(5));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(2));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(8));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(9));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT(value::isArray(tagResult));
    auto resultArr = [&]() {
        BSONArrayBuilder resultBuilder;
        bson::convertToBsonArr(resultBuilder, value::ArrayEnumerator(tagResult, valResult));
        return resultBuilder.arr();
    }();
    ASSERT_BSONOBJ_EQ(BSON_ARRAY(9 << 8 << 5), resultArr);
}

TEST_F(HashAggAccumulatorTest, MaxNHashAggAccumulatorEmpty) {
    MaxNHashAggAccumulator accumulator(
        outSlot(),
        spillSlot(),
        makeVariable(inSlot()),
        boost::none,
        makeConstant(value::TypeTags::NumberInt64, value::bitcastFrom<int64_t>(3)),
        kDefaultCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT(value::isArray(tagResult));
    auto resultArr = [&]() {
        BSONArrayBuilder resultBuilder;
        bson::convertToBsonArr(resultBuilder, value::ArrayEnumerator(tagResult, valResult));
        return resultBuilder.arr();
    }();
    ASSERT_BSONOBJ_EQ(BSONArray(), resultArr);
}

TEST_F(HashAggAccumulatorTest, MinNHashAggAccumulatorSpilled) {
    MinNHashAggAccumulator accumulator(
        outSlot(),
        spillSlot(),
        makeVariable(inSlot()),
        boost::none,
        makeConstant(value::TypeTags::NumberInt64, value::bitcastFrom<int64_t>(3)),
        kDefaultCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());
    accumulator.prepareForMerge(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(5));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(2));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(8));
    accumulator.accumulate(bytecode, accumulatorState());

    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(9));
    accumulator.accumulate(bytecode, accumulatorState());

    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(3));
    accumulator.accumulate(bytecode, accumulatorState());

    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    value::MaterializedRow mergedAggregate(1);
    value::MaterializedSingleRowAccessor mergedAggregateAccessor(mergedAggregate, 0);
    auto [tagRecovered, valRecovered] = consumePartialAggregateFromMockSpillStorage();
    mergedAggregate.reset(0, value::TagValueOwned::fromRaw(tagRecovered, valRecovered));

    while (!isMockSpillStorageEmpty()) {
        spillAccessor().reset(
            value::TagValueOwned::fromRaw(consumePartialAggregateFromMockSpillStorage()));
        accumulator.merge(bytecode, mergedAggregateAccessor);
    }

    accumulatorState().reset(mergedAggregate.copyOrMoveValue(0));
    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT(value::isArray(tagResult));
    auto resultArr = [&]() {
        BSONArrayBuilder resultBuilder;
        bson::convertToBsonArr(resultBuilder, value::ArrayEnumerator(tagResult, valResult));
        return resultBuilder.arr();
    }();
    ASSERT_BSONOBJ_EQ(BSON_ARRAY(1 << 2 << 3), resultArr);
}

TEST_F(HashAggAccumulatorTest, MaxNHashAggAccumulatorSpilled) {
    MaxNHashAggAccumulator accumulator(
        outSlot(),
        spillSlot(),
        makeVariable(inSlot()),
        boost::none,
        makeConstant(value::TypeTags::NumberInt64, value::bitcastFrom<int64_t>(3)),
        kDefaultCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());
    accumulator.prepareForMerge(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(5));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(2));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(8));
    accumulator.accumulate(bytecode, accumulatorState());

    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(9));
    accumulator.accumulate(bytecode, accumulatorState());

    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(7));
    accumulator.accumulate(bytecode, accumulatorState());

    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    value::MaterializedRow mergedAggregate(1);
    value::MaterializedSingleRowAccessor mergedAggregateAccessor(mergedAggregate, 0);
    auto [tagRecovered, valRecovered] = consumePartialAggregateFromMockSpillStorage();
    mergedAggregate.reset(0, value::TagValueOwned::fromRaw(tagRecovered, valRecovered));

    while (!isMockSpillStorageEmpty()) {
        spillAccessor().reset(
            value::TagValueOwned::fromRaw(consumePartialAggregateFromMockSpillStorage()));
        accumulator.merge(bytecode, mergedAggregateAccessor);
    }

    accumulatorState().reset(mergedAggregate.copyOrMoveValue(0));
    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT(value::isArray(tagResult));
    auto resultArr = [&]() {
        BSONArrayBuilder resultBuilder;
        bson::convertToBsonArr(resultBuilder, value::ArrayEnumerator(tagResult, valResult));
        return resultBuilder.arr();
    }();
    ASSERT_BSONOBJ_EQ(BSON_ARRAY(9 << 8 << 7), resultArr);
}

TEST_F(HashAggAccumulatorTest, MinNHashAggAccumulatorWithCollator) {
    MinNHashAggAccumulator accumulator(
        outSlot(),
        spillSlot(),
        makeVariable(inSlot()),
        collatorSlot(),
        makeConstant(value::TypeTags::NumberInt64, value::bitcastFrom<int64_t>(2)),
        kDefaultCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString("banana")));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString("Apple")));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString("cherry")));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT(value::isArray(tagResult));
    auto resultArr = [&]() {
        BSONArrayBuilder resultBuilder;
        bson::convertToBsonArr(resultBuilder, value::ArrayEnumerator(tagResult, valResult));
        return resultBuilder.arr();
    }();
    ASSERT_BSONOBJ_EQ(BSON_ARRAY("Apple" << "banana"), resultArr);
}

TEST_F(HashAggAccumulatorTest, MaxNHashAggAccumulatorWithCollator) {
    MaxNHashAggAccumulator accumulator(
        outSlot(),
        spillSlot(),
        makeVariable(inSlot()),
        collatorSlot(),
        makeConstant(value::TypeTags::NumberInt64, value::bitcastFrom<int64_t>(2)),
        kDefaultCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString("banana")));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString("Apple")));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString("cherry")));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT(value::isArray(tagResult));
    auto resultArr = [&]() {
        BSONArrayBuilder resultBuilder;
        bson::convertToBsonArr(resultBuilder, value::ArrayEnumerator(tagResult, valResult));
        return resultBuilder.arr();
    }();
    ASSERT_BSONOBJ_EQ(BSON_ARRAY("cherry" << "banana"), resultArr);
}

TEST_F(HashAggAccumulatorTest, MinNHashAggAccumulatorPartialSkipsSort) {
    MinNHashAggAccumulatorPartial accumulator(
        outSlot(),
        spillSlot(),
        makeVariable(inSlot()),
        boost::none,
        makeConstant(value::TypeTags::NumberInt64, value::bitcastFrom<int64_t>(3)),
        kDefaultCap);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(5));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(2));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(8));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(1));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueView::numberInt32(9));
    accumulator.accumulate(bytecode, accumulatorState());

    accumulator.finalize(bytecode, accumulatorState());

    auto [tagResult, valResult] = accumulatorState().getViewOfValue();
    ASSERT(value::isArray(tagResult));
    auto resultArr = [&]() {
        BSONArrayBuilder resultBuilder;
        bson::convertToBsonArr(resultBuilder, value::ArrayEnumerator(tagResult, valResult));
        return resultBuilder.arr();
    }();
    ASSERT_BSONOBJ_EQ(BSON_ARRAY(5 << 2 << 1), resultArr);
}

TEST_F(HashAggAccumulatorTest, MinNHashAggAccumulatorEnforcesMemLimit) {
    MinNHashAggAccumulator accumulator(
        outSlot(),
        spillSlot(),
        makeVariable(inSlot()),
        boost::none,
        makeConstant(value::TypeTags::NumberInt64, value::bitcastFrom<int64_t>(3)),
        192);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(64, 'a'))));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(64, 'b'))));
    accumulator.accumulate(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(64, 'c'))));
    ASSERT_THROWS_CODE(accumulator.accumulate(bytecode, accumulatorState()),
                       DBException,
                       ErrorCodes::ExceededMemoryLimit);
}

TEST(MinMaxNHeapTest, MemoryLimitCheckDoesNotOverflow) {
    constexpr auto limit = std::numeric_limits<int32_t>::max();
    value::Array heap;
    ASSERT_THROWS_CODE(minMaxNInsert(heap,
                                     1,
                                     limit - 1,
                                     limit,
                                     value::ValueCompare<true>{nullptr},
                                     value::TagValueOwned::numberInt32(0)),
                       DBException,
                       ErrorCodes::ExceededMemoryLimit);
}

TEST_F(HashAggAccumulatorTest, MinNHashAggAccumulatorEnforcesMemLimitSpilled) {
    MinNHashAggAccumulator accumulator(
        outSlot(),
        spillSlot(),
        makeVariable(inSlot()),
        boost::none,
        makeConstant(value::TypeTags::NumberInt64, value::bitcastFrom<int64_t>(3)),
        192);

    vm::ByteCode bytecode;
    accumulator.prepare(compileContext(), &accumulatorState());
    accumulator.prepareForMerge(compileContext(), &accumulatorState());

    accumulator.initialize(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(64, 'a'))));
    accumulator.accumulate(bytecode, accumulatorState());

    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(64, 'b'))));
    accumulator.accumulate(bytecode, accumulatorState());

    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    inAccessor().reset(value::TagValueOwned::fromRaw(value::makeNewString(std::string(64, 'c'))));
    accumulator.accumulate(bytecode, accumulatorState());

    moveAccumulatorStateToMockSpillStorage();
    accumulator.initialize(bytecode, accumulatorState());

    value::MaterializedRow mergedAggregate(1);
    value::MaterializedSingleRowAccessor mergedAggregateAccessor(mergedAggregate, 0);
    auto [tagRecovered, valRecovered] = consumePartialAggregateFromMockSpillStorage();
    mergedAggregate.reset(0, value::TagValueOwned::fromRaw(tagRecovered, valRecovered));

    while (true) {
        spillAccessor().reset(
            value::TagValueOwned::fromRaw(consumePartialAggregateFromMockSpillStorage()));

        if (isMockSpillStorageEmpty()) {
            ASSERT_THROWS_CODE(accumulator.merge(bytecode, mergedAggregateAccessor),
                               DBException,
                               ErrorCodes::ExceededMemoryLimit);
            break;
        }

        accumulator.merge(bytecode, mergedAggregateAccessor);
    }
}
}  // namespace mongo::sbe
