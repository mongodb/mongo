// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/sbe/expression_test_base.h"
#include "mongo/db/exec/sbe/expressions/expression.h"
#include "mongo/db/exec/sbe/expressions/sbe_fn_names.h"
#include "mongo/db/exec/sbe/expressions/sbe_test_interruptible.h"
#include "mongo/db/exec/sbe/sbe_block_test_helpers.h"
#include "mongo/db/exec/sbe/sbe_unittest.h"
#include "mongo/db/exec/sbe/values/block_interface.h"
#include "mongo/db/exec/sbe/values/cell_interface.h"
#include "mongo/db/exec/sbe/values/slot.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/query/collation/collator_interface_mock.h"
#include "mongo/unittest/unittest.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace mongo::sbe {
using namespace std::literals::string_view_literals;

class SBEBlockExpressionTest : public EExpressionTestFixture {
public:
    /**
     * Makes an SBE value::Array. Shadows the version in parent class EExpressionTestFixture which
     * is for BSON arrays.
     */
    static TypedValue makeArrayFromValues(std::vector<TypedValue> vals) {
        value::TagValueOwned arr = value::TagValueOwned::fromRaw(value::makeNewArray());
        for (auto [t, v] : vals) {
            value::getArrayView(arr.value())->push_back_raw(t, v);
        }
        return arr.releaseToRaw();
    }

    void assertBlockOfBool(value::TypeTags tag,
                           value::Value val,
                           std::vector<boost::optional<bool>> expected) {
        std::vector<std::pair<value::TypeTags, value::Value>> tvPairs;
        for (auto b : expected) {
            if (b) {
                tvPairs.push_back(makeBool(*b));
            } else {
                tvPairs.push_back(makeNothing());
            }
        }
        assertBlockEq(tag, val, tvPairs);
    }

    void testFoldF(std::vector<std::pair<value::TypeTags, value::Value>> vals,
                   std::vector<int32_t> filterPosInfo,
                   std::vector<boost::optional<bool>> expectedResult);

    void testCmpScalar(EPrimBinary::Op, EFn cmpFunctionName, value::ValueBlock* valBlock);
    void testBlockBlockArithmeticOp(EPrimBinary::Op scalarOp,
                                    EFn blockFunctionName,
                                    value::ValueBlock* bitsetBlock,
                                    value::ValueBlock* leftBlock,
                                    value::ValueBlock* rightBlock,
                                    bool monoBlockExpected = false);
    void testBlockScalarArithmeticOp(EPrimBinary::Op scalarOp,
                                     EFn blockFunctionName,
                                     value::ValueBlock* bitsetBlock,
                                     value::ValueBlock* block,
                                     std::pair<value::TypeTags, value::Value> scalar);
    void testBlockSum(sbe::value::OwnedValueAccessor& aggAccessor,
                      std::vector<TypedValue> blockData,
                      std::vector<bool> bitsetData,
                      TypedValue expectedResult);

    enum class BlockType { HETEROGENEOUS = 0, MONOBLOCK, BOOLBLOCK };

    void testBlockLogicalOp(EPrimBinary::Op scalarOp,
                            EFn blockFunctionName,
                            value::ValueBlock* leftBlock,
                            value::ValueBlock* rightBlock,
                            BlockType bt = BlockType::HETEROGENEOUS);

    std::pair<std::vector<boost::optional<bool>>, std::vector<boost::optional<bool>>>
    naiveLogicalAndOr(std::unique_ptr<value::ValueBlock> leftBlock,
                      std::unique_ptr<value::ValueBlock> rightBlock) {
        auto left = leftBlock->extract();
        auto right = rightBlock->extract();
        ASSERT_EQ(left.count(), right.count());

        std::vector<boost::optional<bool>> andRes;
        std::vector<boost::optional<bool>> orRes;

        for (size_t i = 0; i < left.count(); ++i) {
            ASSERT_TRUE(left.tags()[i] == value::TypeTags::Boolean ||
                        left.tags()[i] == value::TypeTags::Nothing);
            ASSERT_TRUE(right.tags()[i] == value::TypeTags::Boolean ||
                        right.tags()[i] == value::TypeTags::Nothing);
            // Use short-circuit logic
            if (left.tags()[i] == value::TypeTags::Nothing) {
                andRes.push_back(boost::none);
                orRes.push_back(boost::none);
                continue;
            }
            auto leftBool = value::bitcastTo<bool>(left.vals()[i]);

            if (right.tags()[i] == value::TypeTags::Nothing) {
                andRes.push_back(leftBool ? boost::none : boost::optional<bool>{false});
                orRes.push_back(leftBool ? boost::optional<bool>{true} : boost::none);
                continue;
            }
            auto rightBool = value::bitcastTo<bool>(right.vals()[i]);

            andRes.push_back(leftBool && rightBool);
            orRes.push_back(leftBool || rightBool);
        }

        return std::pair{andRes, orRes};
    }

    // Represents the inputs and expected output for one FillType test case. All data in this struct
    // should be considered unowned.
    struct FillTypeTest {
        value::ValueBlock* inputBlock;
        TypedValue typeMask;
        TypedValue fill;
        TypedValues expected;
    };

    void runFillTypeTest(FillTypeTest testCase) {
        value::ViewOfValueAccessor blockAccessor;
        auto blockSlot = bindAccessor(&blockAccessor);
        value::ViewOfValueAccessor typeMaskAccessor;
        auto typeMaskSlot = bindAccessor(&typeMaskAccessor);
        value::ViewOfValueAccessor fillAccessor;
        auto fillSlot = bindAccessor(&fillAccessor);

        auto fillTypeExpr = sbe::makeE<sbe::EFunction>(EFn::kValueBlockFillType,
                                                       sbe::makeEs(makeE<EVariable>(blockSlot),
                                                                   makeE<EVariable>(typeMaskSlot),
                                                                   makeE<EVariable>(fillSlot)));
        auto compiledExpr = compileExpression(*fillTypeExpr);

        blockAccessor.reset(value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(testCase.inputBlock));
        typeMaskAccessor.reset(testCase.typeMask.first, testCase.typeMask.second);
        fillAccessor.reset(testCase.fill.first, testCase.fill.second);

        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockEq(result.tag(), result.value(), testCase.expected);
    }
};

// A custom ValueBlock derived class to test only tryMin()/tryMax() path is exercised and deblock()
// path is not
class MinMaxTestBlock : public value::ValueBlock {
public:
    MinMaxTestBlock() = default;

    MinMaxTestBlock(std::pair<value::TypeTags, value::Value> minVal,
                    std::pair<value::TypeTags, value::Value> maxVal,
                    size_t count)
        : _minVal(minVal), _maxVal(maxVal), _count(count) {}

    MinMaxTestBlock(const MinMaxTestBlock& o) : value::ValueBlock(o) {
        _minVal = copyValue(o._minVal.first, o._minVal.second);
        _minVal = copyValue(o._minVal.first, o._minVal.second);
        _count = o._count;
    }

    ~MinMaxTestBlock() override {
        value::releaseValue(_minVal.first, _minVal.second);
        value::releaseValue(_maxVal.first, _maxVal.second);
    }

    size_t count() override {
        return _count;
    }

    value::DeblockedTagVals deblock(
        boost::optional<value::DeblockedTagValStorage>& storage) override {
        MONGO_UNREACHABLE_TASSERT(8836300);
    }

    std::unique_ptr<value::ValueBlock> clone() const override {
        return std::make_unique<MinMaxTestBlock>(*this);
    }

    value::TagValueView tryMin() const override {
        return value::rawToView(_minVal);
    }

    value::TagValueView tryMax() const override {
        return value::rawToView(_maxVal);
    }

    int getApproximateSize() const final {
        return sizeof(*this) + sbe::value::getApproximateSize(_minVal.first, _minVal.second) +
            sbe::value::getApproximateSize(_maxVal.first, _maxVal.second);
    }

private:
    std::pair<value::TypeTags, value::Value> _minVal = {value::TypeTags::Nothing, 0};
    std::pair<value::TypeTags, value::Value> _maxVal = {value::TypeTags::Nothing, 0};
    size_t _count = 0;
};

TEST_F(SBEBlockExpressionTest, BlockExistsTest) {
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    auto existsExpr = sbe::makeE<sbe::EFunction>(EFn::kValueBlockExists,
                                                 sbe::makeEs(makeE<EVariable>(blockSlot)));
    auto compiledExpr = compileExpression(*existsExpr);

    value::HeterogeneousBlock block;
    block.push_back(makeInt32(42));
    block.push_back(makeInt32(43));
    block.push_back(makeInt32(44));
    block.push_back(makeNothing());
    block.push_back(makeInt32(46));

    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));
    value::TagValueOwned result =
        value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    assertBlockOfBool(result.tag(), result.value(), {true, true, true, false, true});
}

TEST_F(SBEBlockExpressionTest, BlockIsNullishTest) {
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    auto isNullishExpr = sbe::makeE<sbe::EFunction>(EFn::kValueBlockIsNullish,
                                                    sbe::makeEs(makeE<EVariable>(blockSlot)));
    auto compiledExpr = compileExpression(*isNullishExpr);

    value::HeterogeneousBlock block;
    block.push_back(makeNull());
    block.push_back(makeInt32(43));
    block.push_back(makeInt32(44));
    block.push_back(makeNothing());
    block.push_back(makeUndefined());

    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));
    value::TagValueOwned result =
        value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    assertBlockOfBool(result.tag(), result.value(), {true, false, false, true, true});
}

static std::pair<value::TypeTags, value::Value> makeMinKey() {
    return {value::TypeTags::MinKey, value::Value{0u}};
}

static std::pair<value::TypeTags, value::Value> makeMaxKey() {
    return {value::TypeTags::MaxKey, value::Value{0u}};
}

TEST_F(SBEBlockExpressionTest, BlockMqlComparisonRankTest) {
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    auto rankExpr = sbe::makeE<sbe::EFunction>(EFn::kValueBlockMqlComparisonRank,
                                               sbe::makeEs(makeE<EVariable>(blockSlot)));
    auto compiledExpr = compileExpression(*rankExpr);

    // MinKey ranks below Nothing/undefined, which in turn rank below every other value.
    {
        value::HeterogeneousBlock block;
        block.push_back(makeMinKey());
        block.push_back(makeNothing());
        block.push_back(makeUndefined());
        block.push_back(makeNull());
        block.push_back(makeInt32(42));
        block.push_back(makeMaxKey());

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockEq(result.tag(),
                      result.value(),
                      std::vector<std::pair<value::TypeTags, value::Value>>{makeInt32(0),
                                                                            makeInt32(1),
                                                                            makeInt32(1),
                                                                            makeInt32(2),
                                                                            makeInt32(2),
                                                                            makeInt32(2)});
    }

    // MonoBlocks take the homogeneous fast path, which computes the rank once for the whole block.
    for (auto&& [input, expectedRank] : std::vector<std::pair<TypedValue, int32_t>>{
             {makeMinKey(), 0},
             {makeNothing(), 1},
             {makeUndefined(), 1},
             {makeInt32(42), 2},
         }) {
        value::MonoBlock monoBlock(2, input.first, input.second);

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&monoBlock));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockEq(result.tag(),
                      result.value(),
                      std::vector<std::pair<value::TypeTags, value::Value>>{
                          makeInt32(expectedRank), makeInt32(expectedRank)});
    }
}

// The rank operation is declared 'kMonotonic': rank never decreases as a value moves up the MQL
// sort order (MinKey 0 < missing/undefined 1 < everything else 2). That lets
// ValueBlock::mapMonotonicFastPath() derive the whole result from the block's bounds, without ever
// materializing the values. An UnextractableTestBlock proves the fast path was taken rather than
// merely producing the right answer: any call to extract() on it uasserts.
TEST_F(SBEBlockExpressionTest, BlockMqlComparisonRankMonotonicFastPathTest) {
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    auto rankExpr = sbe::makeE<sbe::EFunction>(EFn::kValueBlockMqlComparisonRank,
                                               sbe::makeEs(makeE<EVariable>(blockSlot)));
    auto compiledExpr = compileExpression(*rankExpr);

    UnextractableTestBlock block;
    block.push_back(makeInt32(1));
    block.push_back(makeInt32(5));
    block.push_back(makeInt32(9));
    // Bounds sharing a type tag always share a rank, so the result is uniform. Note that the bounds
    // may be loose (they need not appear in the block); any value between them has the same
    // canonical type, and therefore the same rank.
    block.setMin(value::TypeTags::NumberInt32, value::bitcastFrom<int32_t>(1));
    block.setMax(value::TypeTags::NumberInt32, value::bitcastFrom<int32_t>(9));

    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));
    value::TagValueOwned result =
        value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    ASSERT_EQ(result.tag(), value::TypeTags::valueBlock);
    ASSERT_TRUE(value::getValueBlock(result.value())->as<value::MonoBlock>())
        << "the monotonic fast path must collapse the result to a MonoBlock";
    assertBlockEq(result.tag(),
                  result.value(),
                  std::vector<std::pair<value::TypeTags, value::Value>>{
                      makeInt32(2), makeInt32(2), makeInt32(2)});
}

// Cases where the monotonic fast path must bail out and rank each value individually. The
// non-dense case is the important one: a block holding Nothing has values that rank below its
// bounds, so collapsing it to a single rank would report missing values as ordinary ones.
TEST_F(SBEBlockExpressionTest, BlockMqlComparisonRankMonotonicBailoutTest) {
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    auto rankExpr = sbe::makeE<sbe::EFunction>(EFn::kValueBlockMqlComparisonRank,
                                               sbe::makeEs(makeE<EVariable>(blockSlot)));
    auto compiledExpr = compileExpression(*rankExpr);

    // Not dense: the Nothing ranks 1 even though both bounds rank 2.
    {
        TestBlock block;
        block.push_back(makeInt32(1));
        block.push_back(makeNothing());
        block.push_back(makeInt32(9));
        block.setMin(value::TypeTags::NumberInt32, value::bitcastFrom<int32_t>(1));
        block.setMax(value::TypeTags::NumberInt32, value::bitcastFrom<int32_t>(9));

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockEq(result.tag(),
                      result.value(),
                      std::vector<std::pair<value::TypeTags, value::Value>>{
                          makeInt32(2), makeInt32(1), makeInt32(2)});
    }

    // Bounds with different type tags straddle a rank boundary, so no single rank applies.
    {
        TestBlock block;
        block.push_back(makeMinKey());
        block.push_back(makeUndefined());
        block.push_back(makeInt32(5));
        block.setMin(makeMinKey().first, makeMinKey().second);
        block.setMax(value::TypeTags::NumberInt32, value::bitcastFrom<int32_t>(9));

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockEq(result.tag(),
                      result.value(),
                      std::vector<std::pair<value::TypeTags, value::Value>>{
                          makeInt32(0), makeInt32(1), makeInt32(2)});
    }
}

TEST_F(SBEBlockExpressionTest, BlockTypeMatchInvalidMaskTest) {
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    auto typeMatchExpr = sbe::makeE<sbe::EFunction>(
        EFn::kValueBlockTypeMatch,
        sbe::makeEs(makeE<EVariable>(blockSlot),
                    sbe::makeE<sbe::EConstant>(sbe::value::TypeTags::NumberDouble,
                                               value::bitcastFrom<double>(13.8))));

    auto compiledExpr = compileExpression(*typeMatchExpr);

    value::HeterogeneousBlock block;
    block.push_back(makeInt32(42));
    block.push_back(makeDouble(42.5));
    block.push_back(makeNothing());
    block.push_back(value::makeNewString("45"sv));

    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));
    value::TagValueOwned result =
        value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    assertBlockEq(result.tag(),
                  result.value(),
                  std::vector<std::pair<value::TypeTags, value::Value>>{
                      makeNothing(), makeNothing(), makeNothing(), makeNothing()});
}

TEST_F(SBEBlockExpressionTest, BlockTypeMatchHeterogeneousTest) {
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    auto typeMatchExpr = sbe::makeE<sbe::EFunction>(
        EFn::kValueBlockTypeMatch,
        sbe::makeEs(makeE<EVariable>(blockSlot),
                    sbe::makeE<sbe::EConstant>(sbe::value::TypeTags::NumberInt32,
                                               getBSONTypeMask(BSONType::numberInt))));

    auto compiledExpr = compileExpression(*typeMatchExpr);

    value::HeterogeneousBlock block;
    block.push_back(makeInt32(42));
    block.push_back(makeDouble(42.5));
    block.push_back(makeInt64(43));
    block.push_back(makeInt32(44));
    block.push_back(makeNothing());
    block.push_back(value::makeNewString("45"sv));

    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));
    value::TagValueOwned result =
        value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    assertBlockEq(result.tag(),
                  result.value(),
                  std::vector<std::pair<value::TypeTags, value::Value>>{makeBool(true),
                                                                        makeBool(false),
                                                                        makeBool(false),
                                                                        makeBool(true),
                                                                        makeNothing(),
                                                                        makeBool(false)});
}

TEST_F(SBEBlockExpressionTest, BlockTypeMatchHomogeneousTest) {
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    auto typeMatchExpr = sbe::makeE<sbe::EFunction>(
        EFn::kValueBlockTypeMatch,
        sbe::makeEs(makeE<EVariable>(blockSlot),
                    sbe::makeE<sbe::EConstant>(sbe::value::TypeTags::NumberInt32,
                                               getBSONTypeMask(BSONType::numberInt))));

    auto compiledExpr = compileExpression(*typeMatchExpr);

    {
        value::Int32Block block;
        block.push_back(42);
        block.push_back(43);
        block.push_back(44);
        block.pushNothing();
        block.push_back(46);

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockEq(
            result.tag(),
            result.value(),
            std::vector<std::pair<value::TypeTags, value::Value>>{
                makeBool(true), makeBool(true), makeBool(true), makeNothing(), makeBool(true)});
    }

    {
        value::Int32Block denseBlock;
        denseBlock.push_back(1);
        denseBlock.push_back(2);

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&denseBlock));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockOfBool(result.tag(), result.value(), {true, true});
    }

    {
        value::Int32Block sparseBlock;
        sparseBlock.pushNothing();
        sparseBlock.pushNothing();

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&sparseBlock));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockEq(
            result.tag(),
            result.value(),
            std::vector<std::pair<value::TypeTags, value::Value>>{makeNothing(), makeNothing()});
    }

    {
        value::MonoBlock monoBlock(2, value::TypeTags::NumberInt32, value::bitcastFrom<int>(10));

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&monoBlock));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockOfBool(result.tag(), result.value(), {true, true});
    }

    {
        value::MonoBlock monoBlock(
            2, value::TypeTags::NumberDouble, value::bitcastFrom<double>(10.3));

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&monoBlock));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockOfBool(result.tag(), result.value(), {false, false});
    }

    {
        auto [blockTag, blockVal] = value::makeNewString("MonoBlock string"sv);
        value::MonoBlock monoBlock(2, blockTag, blockVal);

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&monoBlock));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockOfBool(result.tag(), result.value(), {false, false});
    }

    {
        value::MonoBlock monoBlock(2, value::TypeTags::Nothing, value::Value{0u});

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&monoBlock));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockEq(
            result.tag(),
            result.value(),
            std::vector<std::pair<value::TypeTags, value::Value>>{makeNothing(), makeNothing()});
    }
}

TEST_F(SBEBlockExpressionTest, BlockIsTimezoneNoTimezoneDBTest) {
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    auto isTimezoneExpr = sbe::makeE<sbe::EFunction>(
        EFn::kValueBlockIsTimezone,
        sbe::makeEs(sbe::makeE<sbe::EConstant>(value::TypeTags::NumberInt32, 0),
                    makeE<EVariable>(blockSlot)));

    auto compiledExpr = compileExpression(*isTimezoneExpr);

    value::HeterogeneousBlock block;
    block.push_back(makeInt32(42));
    block.push_back(makeDouble(42.5));
    block.push_back(value::makeNewString("UTC"sv));
    block.push_back(makeNothing());
    block.push_back(value::makeNewString("45"sv));

    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));
    value::TagValueOwned result =
        value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    assertBlockEq(result.tag(),
                  result.value(),
                  std::vector<std::pair<value::TypeTags, value::Value>>{
                      makeNothing(), makeNothing(), makeNothing(), makeNothing(), makeNothing()});
}

TEST_F(SBEBlockExpressionTest, BlockIsTimezoneHeterogeneousTest) {
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    TimeZoneDatabase* tzdb = new TimeZoneDatabase();
    auto isTimezoneExpr = sbe::makeE<sbe::EFunction>(
        EFn::kValueBlockIsTimezone,
        sbe::makeEs(sbe::makeE<sbe::EConstant>(value::TypeTags::timeZoneDB,
                                               value::bitcastFrom<TimeZoneDatabase*>(tzdb)),
                    makeE<EVariable>(blockSlot)));

    auto compiledExpr = compileExpression(*isTimezoneExpr);

    value::HeterogeneousBlock block;
    block.push_back(makeInt32(42));
    block.push_back(makeDouble(42.5));
    block.push_back(value::makeNewString("UTC"sv));
    block.push_back(makeInt32(44));
    block.push_back(makeNothing());
    block.push_back(value::makeNewString("45"sv));

    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));
    value::TagValueOwned result =
        value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    assertBlockOfBool(result.tag(), result.value(), {false, false, true, false, false, false});
    delete tzdb;
}

TEST_F(SBEBlockExpressionTest, BlockIsTimezoneHomogeneousTest) {
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    TimeZoneDatabase* tzdb = new TimeZoneDatabase();
    auto isTimezoneExpr = sbe::makeE<sbe::EFunction>(
        EFn::kValueBlockIsTimezone,
        sbe::makeEs(sbe::makeE<sbe::EConstant>(value::TypeTags::timeZoneDB,
                                               value::bitcastFrom<TimeZoneDatabase*>(tzdb)),
                    makeE<EVariable>(blockSlot)));

    auto compiledExpr = compileExpression(*isTimezoneExpr);

    {
        auto [blockTag, blockVal] = value::makeNewString("GMT"sv);
        value::MonoBlock monoBlock(2, blockTag, blockVal);

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&monoBlock));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockOfBool(result.tag(), result.value(), {true, true});
    }

    {
        value::MonoBlock monoBlock(
            2, value::TypeTags::NumberDouble, value::bitcastFrom<double>(10.3));

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&monoBlock));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockOfBool(result.tag(), result.value(), {false, false});
    }

    {
        auto [blockTag, blockVal] = value::makeNewString("MonoBlock string"sv);
        value::MonoBlock monoBlock(2, blockTag, blockVal);

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&monoBlock));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockOfBool(result.tag(), result.value(), {false, false});
    }

    {
        value::MonoBlock monoBlock(2, value::TypeTags::Nothing, value::Value{0u});

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&monoBlock));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockOfBool(result.tag(), result.value(), {false, false});
    }
    delete tzdb;
}

TEST_F(SBEBlockExpressionTest, BlockExistsMonoHomogeneousTest) {
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    auto existsExpr = sbe::makeE<sbe::EFunction>(EFn::kValueBlockExists,
                                                 sbe::makeEs(makeE<EVariable>(blockSlot)));
    auto compiledExpr = compileExpression(*existsExpr);

    {
        value::Int32Block block;
        block.push_back(42);
        block.push_back(43);
        block.push_back(44);
        block.pushNothing();
        block.push_back(46);

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockOfBool(result.tag(), result.value(), {true, true, true, false, true});
    }

    {
        value::Int32Block denseBlock;
        denseBlock.push_back(1);
        denseBlock.push_back(2);

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&denseBlock));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockOfBool(result.tag(), result.value(), {true, true});
    }

    {
        value::Int32Block sparseBlock;
        sparseBlock.pushNothing();
        sparseBlock.pushNothing();

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&sparseBlock));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockOfBool(result.tag(), result.value(), {false, false});
    }

    {
        auto [blockTag, blockVal] = value::makeNewString("MonoBlock string"sv);
        value::MonoBlock monoBlock(2, blockTag, blockVal);

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&monoBlock));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockOfBool(result.tag(), result.value(), {true, true});
    }

    {
        value::MonoBlock monoBlock(2, value::TypeTags::Nothing, value::Value{0u});

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&monoBlock));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockOfBool(result.tag(), result.value(), {false, false});
    }
}

TEST_F(SBEBlockExpressionTest, BlockFillEmptyShallowTest) {
    value::OwnedValueAccessor fillAccessor;
    auto fillSlot = bindAccessor(&fillAccessor);
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    auto fillEmptyExpr = sbe::makeE<sbe::EFunction>(
        EFn::kValueBlockFillEmpty,
        sbe::makeEs(makeE<EVariable>(blockSlot), makeE<EVariable>(fillSlot)));
    auto compiledExpr = compileExpression(*fillEmptyExpr);

    auto [fillTag, fillVal] = makeInt32(45);
    fillAccessor.reset(fillTag, fillVal);

    value::HeterogeneousBlock block;
    block.push_back(makeInt32(42));
    block.push_back(makeInt32(43));
    block.push_back(makeInt32(44));
    block.push_back(makeNothing());
    block.push_back(makeInt32(46));

    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));
    value::TagValueOwned result =
        value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    assertBlockEq(
        result.tag(),
        result.value(),
        std::vector{makeInt32(42), makeInt32(43), makeInt32(44), makeInt32(45), makeInt32(46)});
}

TEST_F(SBEBlockExpressionTest, BlockFillEmptyDeepTest) {
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    value::OwnedValueAccessor fillAccessor;
    auto fillSlot = bindAccessor(&fillAccessor);
    auto fillEmptyExpr = sbe::makeE<sbe::EFunction>(
        EFn::kValueBlockFillEmpty,
        sbe::makeEs(makeE<EVariable>(blockSlot), makeE<EVariable>(fillSlot)));
    auto compiledExpr = compileExpression(*fillEmptyExpr);

    fillAccessor.reset(
        value::TagValueOwned::fromRaw(value::makeNewString("Replacement for missing value"sv)));
    auto [fillTag, fillVal] = fillAccessor.getViewOfValue();

    value::HeterogeneousBlock block;
    block.push_back(value::makeNewString("First string"sv));
    block.push_back(makeNothing());
    block.push_back(value::makeNewString("Second string"sv));
    block.push_back(value::makeNewString("Third string"sv));
    block.push_back(value::makeNewString("tinystr"sv));  // Stored as shallow StringSmall type

    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));
    value::TagValueOwned result =
        value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    auto extracted = block.extract();
    assertBlockEq(result.tag(),
                  result.value(),
                  std::vector<std::pair<value::TypeTags, value::Value>>{
                      extracted[0], {fillTag, fillVal}, extracted[2], extracted[3], extracted[4]});
}

TEST_F(SBEBlockExpressionTest, BlockFillEmptyNothingTest) {
    value::OwnedValueAccessor fillAccessor;
    auto fillSlot = bindAccessor(&fillAccessor);
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    auto fillEmptyExpr = sbe::makeE<sbe::EFunction>(
        EFn::kValueBlockFillEmpty,
        sbe::makeEs(makeE<EVariable>(blockSlot), makeE<EVariable>(fillSlot)));
    auto compiledExpr = compileExpression(*fillEmptyExpr);

    auto [fillTag, fillVal] = makeNothing();
    fillAccessor.reset(fillTag, fillVal);

    value::HeterogeneousBlock block;
    block.push_back(makeInt32(42));
    block.push_back(makeInt32(43));
    block.push_back(makeInt32(44));
    block.push_back(makeNothing());
    block.push_back(makeInt32(46));

    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));
    value::TagValueOwned result =
        value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    assertBlockEq(
        result.tag(),
        result.value(),
        std::vector{makeInt32(42), makeInt32(43), makeInt32(44), makeNothing(), makeInt32(46)});
}

TEST_F(SBEBlockExpressionTest, BlockFillEmptyMonoHomogeneousTest) {
    value::OwnedValueAccessor fillAccessor;
    auto fillSlot = bindAccessor(&fillAccessor);
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    auto fillEmptyExpr = sbe::makeE<sbe::EFunction>(
        EFn::kValueBlockFillEmpty,
        sbe::makeEs(makeE<EVariable>(blockSlot), makeE<EVariable>(fillSlot)));
    auto compiledExpr = compileExpression(*fillEmptyExpr);

    value::Int32Block block;
    block.push_back(42);
    block.push_back(43);
    block.push_back(44);
    block.pushNothing();
    block.push_back(46);

    {
        // Matching type
        auto [fillTag, fillVal] = makeInt32(45);
        fillAccessor.reset(fillTag, fillVal);

        {
            blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                                value::bitcastFrom<value::ValueBlock*>(&block));
            value::TagValueOwned result =
                value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

            assertBlockEq(
                result.tag(),
                result.value(),
                std::vector{
                    makeInt32(42), makeInt32(43), makeInt32(44), makeInt32(45), makeInt32(46)});
        }

        {
            // Block that only has Nothings.
            value::Int32Block nothingBlock;
            nothingBlock.pushNothing();
            nothingBlock.pushNothing();

            blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                                value::bitcastFrom<value::ValueBlock*>(&nothingBlock));
            value::TagValueOwned result =
                value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

            assertBlockEq(
                result.tag(), result.value(), TypedValues{{fillTag, fillVal}, {fillTag, fillVal}});
        }

        {
            // Dense block.
            value::Int32Block denseBlock;
            denseBlock.push_back(1);
            denseBlock.push_back(2);

            blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                                value::bitcastFrom<value::ValueBlock*>(&denseBlock));
            value::TagValueOwned result =
                value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

            assertBlockEq(result.tag(), result.value(), TypedValues{makeInt32(1), makeInt32(2)});
        }
    }

    {
        // Deep replacement value of a different type.
        auto [fillTag, fillVal] = value::makeNewString("Replacement for missing value"sv);
        fillAccessor.reset(fillTag, fillVal);

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockEq(
            result.tag(),
            result.value(),
            std::vector{
                makeInt32(42), makeInt32(43), makeInt32(44), {fillTag, fillVal}, makeInt32(46)});
    }

    {
        auto [blockTag, blockVal] = value::makeNewString("MonoBlock string"sv);
        value::MonoBlock monoBlock(2, blockTag, blockVal);

        auto fill = value::TagValueOwned::fromRaw(makeInt32(0));
        fillAccessor.reset(std::move(fill));

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&monoBlock));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        auto extracted = monoBlock.extract();
        assertBlockEq(
            result.tag(),
            result.value(),
            std::vector<std::pair<value::TypeTags, value::Value>>{extracted[0], extracted[1]});
    }

    {
        value::MonoBlock monoBlock(2, value::TypeTags::Nothing, value::Value{0u});

        fillAccessor.reset(
            value::TagValueOwned::fromRaw(value::makeNewString("MonoBlock string"sv)));
        auto [fillTag, fillVal] = fillAccessor.getViewOfValue();

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&monoBlock));
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockEq(result.tag(),
                      result.value(),
                      std::vector{std::pair(fillTag, fillVal), std::pair(fillTag, fillVal)});
    }
}

TEST_F(SBEBlockExpressionTest, BlockFillTypeTest) {
    auto fill = makeObject(BSON("a" << "replacement for arrays"));
    value::TagValueOwned fillOwned = value::TagValueOwned::fromRaw(fill.first, fill.second);

    value::HeterogeneousBlock block;
    block.push_back(value::makeNewString("First string"sv));
    block.push_back(makeNothing());
    block.push_back(value::makeNewString("Second string"sv));
    block.push_back(makeArray(BSON_ARRAY(1 << 2 << 3)));
    block.push_back(value::makeNewString("Third string"sv));
    block.push_back(makeArray(BSON_ARRAY(4 << 5 << 6)));
    block.push_back(value::makeNewString("tinystr"sv));  // Stored as shallow StringSmall type

    auto extracted = block.extract();

    {
        auto typeMask = makeInt32(getBSONTypeMask(BSONType::array));

        runFillTypeTest(FillTypeTest{
            .inputBlock = &block,
            .typeMask = typeMask,
            .fill = fill,
            .expected = TypedValues{
                extracted[0], extracted[1], extracted[2], fill, extracted[4], fill, extracted[6]}});
    }

    {
        // A type mask that isnt a NumberInt32 will return a block of Nothings.
        auto typeMask = makeDouble(1.0);

        runFillTypeTest(FillTypeTest{.inputBlock = &block,
                                     .typeMask = typeMask,
                                     .fill = fill,
                                     .expected = TypedValues{makeNothing(),
                                                             makeNothing(),
                                                             makeNothing(),
                                                             makeNothing(),
                                                             makeNothing(),
                                                             makeNothing(),
                                                             makeNothing()}});
    }
}

TEST_F(SBEBlockExpressionTest, BlockFillTypeMonoHomogeneousTest) {
    value::Int32Block block;
    block.push_back(42);
    block.push_back(43);
    block.push_back(44);
    block.pushNothing();
    block.push_back(46);

    auto extracted = block.extract();

    {
        auto fill = makeDecimal("1234.5678");
        value::TagValueOwned fillOwned = value::TagValueOwned::fromRaw(fill.first, fill.second);

        auto typeMask = makeInt32(getBSONTypeMask(BSONType::numberDouble));

        runFillTypeTest(FillTypeTest{
            .inputBlock = &block,
            .typeMask = typeMask,
            .fill = fill,
            .expected =
                TypedValues{extracted[0], extracted[1], extracted[2], extracted[3], extracted[4]}});
    }

    {
        // Block matches the type mask and fillTag is the same as the block type.
        auto fill = makeInt32(10);

        auto typeMask = makeInt32(getBSONTypeMask(BSONType::numberInt));

        {
            // Input block has Nothing.
            runFillTypeTest(
                FillTypeTest{.inputBlock = &block,
                             .typeMask = typeMask,
                             .fill = fill,
                             .expected = TypedValues{fill, fill, fill, extracted[3], fill}});
        }

        {
            // Input block is dense.
            value::Int32Block denseBlock{std::vector<value::Value>{value::bitcastFrom<int32_t>(1),
                                                                   value::bitcastFrom<int32_t>(2),
                                                                   value::bitcastFrom<int32_t>(3)}};

            {
                runFillTypeTest(FillTypeTest{.inputBlock = &denseBlock,
                                             .typeMask = typeMask,
                                             .fill = fill,
                                             .expected = TypedValues{fill, fill, fill}});
            }

            {
                // Fill with Nothing.
                fill = makeNothing();

                runFillTypeTest(FillTypeTest{.inputBlock = &denseBlock,
                                             .typeMask = typeMask,
                                             .fill = fill,
                                             .expected = TypedValues{fill, fill, fill}});
            }
        }
    }

    {
        // Block matches the type mask and fillTag is different than the block type so fall back
        // to ValueBlock::fillType().
        auto fill = makeDecimal("1234.5678");
        value::TagValueOwned fillOwned = value::TagValueOwned::fromRaw(fill.first, fill.second);

        auto typeMask = makeInt32(getBSONTypeMask(BSONType::numberInt));

        runFillTypeTest(
            FillTypeTest{.inputBlock = &block,
                         .typeMask = typeMask,
                         .fill = fill,
                         .expected = TypedValues{fill, fill, fill, extracted[3], fill}});
    }

    {
        auto [blockTag, blockVal] = value::makeNewString("MonoBlock string"sv);
        value::MonoBlock monoBlock(2, blockTag, blockVal);
        auto extracted = monoBlock.extract();

        auto fill = makeDecimal("1234.5678");
        value::TagValueOwned fillOwned = value::TagValueOwned::fromRaw(fill.first, fill.second);

        {
            // MonoBlock that doesn't match the type mask.
            auto typeMask = makeInt32(getBSONTypeMask(BSONType::array));

            runFillTypeTest(FillTypeTest{.inputBlock = &monoBlock,
                                         .typeMask = typeMask,
                                         .fill = fill,
                                         .expected = TypedValues{extracted[0], extracted[1]}});
        }

        {
            // MonoBlock that matches the type mask.
            auto typeMask = makeInt32(getBSONTypeMask(BSONType::string));

            runFillTypeTest(FillTypeTest{.inputBlock = &monoBlock,
                                         .typeMask = typeMask,
                                         .fill = fill,
                                         .expected = TypedValues{fill, fill}});
        }
    }
}

TEST_F(SBEBlockExpressionTest, BlockFillEmptyBlockTest) {
    value::ViewOfValueAccessor fillAccessor;
    auto fillSlot = bindAccessor(&fillAccessor);
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    auto fillEmptyExpr = sbe::makeE<sbe::EFunction>(
        EFn::kValueBlockFillEmptyBlock,
        sbe::makeEs(makeE<EVariable>(blockSlot), makeE<EVariable>(fillSlot)));
    auto compiledExpr = compileExpression(*fillEmptyExpr);

    value::HeterogeneousBlock fillBlock;
    fillBlock.push_back(makeInt32(742));
    fillBlock.push_back(makeInt32(743));
    fillBlock.push_back(makeInt32(744));
    fillBlock.push_back(makeInt32(745));
    fillBlock.push_back(makeInt32(746));

    fillAccessor.reset(sbe::value::TypeTags::valueBlock,
                       value::bitcastFrom<value::ValueBlock*>(&fillBlock));

    value::HeterogeneousBlock block;
    block.push_back(makeInt32(42));
    block.push_back(makeInt32(43));
    block.push_back(makeInt32(44));
    block.push_back(makeNothing());
    block.push_back(makeInt32(46));

    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));
    value::TagValueOwned result =
        value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    assertBlockEq(
        result.tag(),
        result.value(),
        std::vector{makeInt32(42), makeInt32(43), makeInt32(44), makeInt32(745), makeInt32(46)});
}

TEST_F(SBEBlockExpressionTest, BlockCountTest) {
    sbe::value::OwnedValueAccessor aggAccessor;
    bindAccessor(&aggAccessor);

    auto testCount = [&](std::vector<bool> bitsetData, size_t count) {
        value::ViewOfValueAccessor bitsetAccessor;
        auto bitsetSlot = bindAccessor(&bitsetAccessor);

        auto bitset = makeHeterogeneousBoolBlock(bitsetData);
        bitsetAccessor.reset(sbe::value::TypeTags::valueBlock,
                             value::bitcastFrom<value::ValueBlock*>(bitset.get()));

        auto compiledExpr = sbe::makeE<sbe::EFunction>(EFn::kValueBlockAggCount,
                                                       sbe::makeEs(makeE<EVariable>(bitsetSlot)));
        auto compiledFinalExpr = compileAggExpression(*compiledExpr, &aggAccessor);

        auto [runTag, runVal] = runCompiledExpression(compiledFinalExpr.get());

        ASSERT_EQ(runTag, value::TypeTags::NumberInt64);
        auto expectedCount = makeInt64(count);
        auto [compTag, compVal] =
            value::compareValue(runTag, runVal, expectedCount.first, expectedCount.second);

        ASSERT_EQ(compTag, value::TypeTags::NumberInt32);
        ASSERT_EQ(value::bitcastTo<int32_t>(compVal), 0);
    };

    testCount({false, false, false, false, false, false}, 0);
    testCount({true, false, true, true, false, true}, 4);
    testCount({true, true, true, true, true, true}, 6);
}

TEST_F(SBEBlockExpressionTest, BlockAggSumTest) {
    sbe::value::OwnedValueAccessor aggAccessor;
    bindAccessor(&aggAccessor);

    // Bitset is 0.
    testBlockSum(aggAccessor,
                 {makeNothing(), makeNothing(), makeNothing(), makeNothing()},
                 {false, false, false, false},
                 {value::TypeTags::Nothing, 0});
    // All values are nothing
    testBlockSum(aggAccessor,
                 {makeNothing(), makeNothing(), makeNothing()},
                 {true, true, false},
                 {value::TypeTags::Nothing, 0});
    // Only int32.
    testBlockSum(
        aggAccessor,
        {makeInt32(1), makeNothing(), makeInt32(2), makeInt32(3), makeNothing(), makeInt32(4)},
        {false, false, true, true, false, true},
        {value::TypeTags::NumberInt32, value::bitcastFrom<int32_t>(9)});
    // Put the int64 last for type promotion at the end.
    testBlockSum(
        aggAccessor,
        {makeInt32(1), makeNothing(), makeInt32(2), makeInt32(3), makeNothing(), makeInt64(4)},
        {false, false, true, true, false, true},
        {value::TypeTags::NumberInt64, value::bitcastFrom<int64_t>(9)});
    // Put the int64 first for early type promotion.
    testBlockSum(
        aggAccessor,
        {makeInt64(1), makeNothing(), makeInt32(2), makeInt32(3), makeNothing(), makeInt32(4)},
        {true, false, true, true, false, true},
        {value::TypeTags::NumberInt64, value::bitcastFrom<int64_t>(10)});
    // Mix types with double.
    testBlockSum(
        aggAccessor,
        {makeInt32(1), makeNothing(), makeDouble(2), makeInt32(3), makeNothing(), makeInt64(4)},
        {false, false, true, true, false, true},
        {value::TypeTags::NumberDouble, value::bitcastFrom<double>(9)});
    // Mix types with Decimal128.
    testBlockSum(
        aggAccessor,
        {makeInt32(1), makeNothing(), makeDouble(2), makeInt32(3), makeDecimal("50"), makeInt64(4)},
        {false, false, true, true, true, true},
        makeDecimal("59"));
    // Mix types with Nothing.
    testBlockSum(
        aggAccessor,
        {makeInt32(1), makeNothing(), makeDouble(2), makeInt32(3), makeDecimal("50"), makeInt64(4)},
        {false, true, true, true, true, true},
        makeDecimal("59"));
    // One Decimal128, to test for memory leaks.
    testBlockSum(aggAccessor, {makeDecimal("50")}, {true}, makeDecimal("50"));
    // A few Decimal128 values.
    testBlockSum(aggAccessor,
                 {makeDecimal("50"),
                  makeDecimal("50"),
                  makeDecimal("50"),
                  makeDecimal("50"),
                  makeDecimal("50"),
                  makeDecimal("50")},
                 {false, true, true, true, true, true},
                 makeDecimal("250"));
}  // BlockAggSumTest

TEST_F(SBEBlockExpressionTest, BlockAggDoubleDoubleSumTest) {
    sbe::value::OwnedValueAccessor aggAccessor;
    bindAccessor(&aggAccessor);

    // Bitset is 0.
    testBlockSum(aggAccessor,
                 {makeNothing(), makeNothing(), makeNothing(), makeNothing()},
                 {false, false, false, false},
                 makeArrayFromValues(makeInt32s({0, 0, 0})));
    // All values are nothing
    testBlockSum(aggAccessor,
                 {makeNothing(), makeNothing(), makeNothing()},
                 {true, true, false},
                 makeArrayFromValues(makeInt32s({0, 0, 0})));
    // Only int32.
    testBlockSum(
        aggAccessor,
        {makeInt32(1), makeNothing(), makeInt32(2), makeInt32(3), makeNothing(), makeInt32(4)},
        {false, false, true, true, false, true},
        makeArrayFromValues(makeInt32s({0, 9, 0})));
    // Put the int64 last for type promotion at the end.
    testBlockSum(
        aggAccessor,
        {makeInt32(1), makeNothing(), makeInt32(2), makeInt32(3), makeNothing(), makeInt64(4)},
        {false, false, true, true, false, true},
        makeArrayFromValues(makeInt32s({0, 9, 0})));
    // Put the int64 first for early type promotion.
    testBlockSum(
        aggAccessor,
        {makeInt64(1), makeNothing(), makeInt32(2), makeInt32(3), makeNothing(), makeInt32(4)},
        {true, false, true, true, false, true},
        makeArrayFromValues(makeInt32s({0, 10, 0})));
    // Mix types with double.
    testBlockSum(
        aggAccessor,
        {makeInt32(1), makeNothing(), makeDouble(2), makeInt32(3), makeNothing(), makeInt64(4)},
        {false, false, true, true, false, true},
        makeArrayFromValues(makeInt32s({0, 9, 0})));
    // Mix types with Decimal128.
    testBlockSum(
        aggAccessor,
        {makeInt32(1), makeNothing(), makeDouble(2), makeInt32(3), makeDecimal("50"), makeInt64(4)},
        {false, false, true, true, true, true},
        makeArrayFromValues(makeInt32s({0, 9, 0, 50})));
    // Mix types with Nothing.
    testBlockSum(
        aggAccessor,
        {makeInt32(1), makeNothing(), makeDouble(2), makeInt32(3), makeDecimal("50"), makeInt64(4)},
        {false, true, true, true, true, true},
        makeArrayFromValues(makeInt32s({0, 9, 0, 50})));
    // One Decimal128, to test for memory leaks.
    testBlockSum(
        aggAccessor, {makeDecimal("50")}, {true}, makeArrayFromValues(makeInt32s({0, 0, 0, 50})));
    // A few Decimal128 values.
    testBlockSum(aggAccessor,
                 {makeDecimal("50"),
                  makeDecimal("50"),
                  makeDecimal("50"),
                  makeDecimal("50"),
                  makeDecimal("50"),
                  makeDecimal("50")},
                 {false, true, true, true, true, true},
                 makeArrayFromValues(makeInt32s({0, 0, 0, 250})));
}  // BlockAggDoubleDoubleSumTest

TEST_F(SBEBlockExpressionTest, BlockMinMaxTest) {
    sbe::value::OwnedValueAccessor aggAccessor;
    bindAccessor(&aggAccessor);

    value::ViewOfValueAccessor blockAccessor;
    value::ViewOfValueAccessor bitsetAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    auto bitsetSlot = bindAccessor(&bitsetAccessor);

    value::HeterogeneousBlock block;
    block.push_back(makeInt32(42));
    block.push_back(makeNothing());
    block.push_back(makeInt32(43));
    block.push_back(makeInt32(40));
    block.push_back(makeNothing());
    block.push_back(makeInt32(41));
    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));

    auto bitset = makeHeterogeneousBoolBlock({true, true, false, false, true, true});
    bitsetAccessor.reset(sbe::value::TypeTags::valueBlock,
                         value::bitcastFrom<value::ValueBlock*>(bitset.get()));

    {
        auto compiledExpr = sbe::makeE<sbe::EFunction>(
            EFn::kValueBlockAggMin,
            sbe::makeEs(makeE<EVariable>(bitsetSlot), makeE<EVariable>(blockSlot)));
        auto compiledMinExpr = compileAggExpression(*compiledExpr, &aggAccessor);

        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledMinExpr.get()));

        ASSERT_EQ(result.tag(), value::TypeTags::NumberInt32);
        auto expectedMin = makeInt32(41);
        auto [t, v] = value::compareValue(
            result.tag(), result.value(), expectedMin.first, expectedMin.second);

        ASSERT_EQ(t, value::TypeTags::NumberInt32);
        ASSERT_EQ(value::bitcastTo<int32_t>(v), 0);
    }

    {
        aggAccessor.reset(value::TagValueView::nothing());

        auto compiledExpr = sbe::makeE<sbe::EFunction>(
            EFn::kValueBlockAggMax,
            sbe::makeEs(makeE<EVariable>(bitsetSlot), makeE<EVariable>(blockSlot)));

        auto compiledMinExpr = compileAggExpression(*compiledExpr, &aggAccessor);

        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledMinExpr.get()));

        ASSERT_EQ(result.tag(), value::TypeTags::NumberInt32);
        auto expectedMax = makeInt32(42);
        auto [t, v] = value::compareValue(
            result.tag(), result.value(), expectedMax.first, expectedMax.second);

        ASSERT_EQ(t, value::TypeTags::NumberInt32);
        ASSERT_EQ(value::bitcastTo<int32_t>(v), 0);
    }
}

TEST_F(SBEBlockExpressionTest, BlockMinMaxDeepTest) {
    sbe::value::OwnedValueAccessor aggAccessor;
    bindAccessor(&aggAccessor);

    value::ViewOfValueAccessor blockAccessor;
    value::ViewOfValueAccessor bitsetAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    auto bitsetSlot = bindAccessor(&bitsetAccessor);

    value::HeterogeneousBlock block;
    block.push_back(value::makeNewString("zoom"sv));  // TypeTags::StringSmall
    block.push_back(makeInt32(42));
    block.push_back(makeInt32(41));
    block.push_back(makeInt32(40));
    block.push_back(value::makeNewString("abcdefg"sv));    // TypeTags::StringSmall
    block.push_back(value::makeNewString("abcdefgh"sv));   // TypeTags::StringBig
    block.push_back(value::makeNewString("abcdefghi"sv));  // TypeTags::StringBig
    block.push_back(makeNothing());
    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));

    auto bitset = makeHeterogeneousBoolBlock({false, true, true, false, true, true, false, true});
    bitsetAccessor.reset(sbe::value::TypeTags::valueBlock,
                         value::bitcastFrom<value::ValueBlock*>(bitset.get()));

    {
        auto compiledExpr = sbe::makeE<sbe::EFunction>(
            EFn::kValueBlockAggMin,
            sbe::makeEs(makeE<EVariable>(bitsetSlot), makeE<EVariable>(blockSlot)));

        auto compiledMinExpr = compileAggExpression(*compiledExpr, &aggAccessor);

        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledMinExpr.get()));

        ASSERT_EQ(result.tag(), value::TypeTags::NumberInt32);
        auto expectedMin = makeInt32(41);
        auto [t, v] = value::compareValue(
            result.tag(), result.value(), expectedMin.first, expectedMin.second);

        ASSERT_EQ(t, value::TypeTags::NumberInt32);
        ASSERT_EQ(value::bitcastTo<int32_t>(v), 0);
    }

    {
        aggAccessor.reset(value::TagValueView::nothing());

        auto compiledExpr = sbe::makeE<sbe::EFunction>(
            EFn::kValueBlockAggMax,
            sbe::makeEs(makeE<EVariable>(bitsetSlot), makeE<EVariable>(blockSlot)));

        auto compiledMinExpr = compileAggExpression(*compiledExpr, &aggAccessor);

        value::TagValueOwned run =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledMinExpr.get()));

        ASSERT_EQ(run.tag(), value::TypeTags::StringBig);
        value::TagValueOwned max =
            value::TagValueOwned::fromRaw(value::makeNewString("abcdefgh"sv));
        auto [t, v] = value::compareValue(run.tag(), run.value(), max.tag(), max.value());

        ASSERT_EQ(t, value::TypeTags::NumberInt32);
        ASSERT_EQ(value::bitcastTo<int32_t>(v), 0);
    }
}

TEST_F(SBEBlockExpressionTest, BlockMinMaxSkipExtractTest) {
    sbe::value::OwnedValueAccessor aggAccessor;
    bindAccessor(&aggAccessor);

    value::ViewOfValueAccessor blockAccessor;
    value::ViewOfValueAccessor bitsetAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    auto bitsetSlot = bindAccessor(&bitsetAccessor);

    MinMaxTestBlock block{makeInt32(10), makeInt32(50), 5};
    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<MinMaxTestBlock*>(&block));

    auto bitset = makeHeterogeneousBoolBlock({false, true, true, true, false});
    bitsetAccessor.reset(sbe::value::TypeTags::valueBlock,
                         value::bitcastFrom<value::ValueBlock*>(bitset.get()));

    {
        aggAccessor.reset(value::TagValueView::numberInt32(-10));
        auto compiledExpr = sbe::makeE<sbe::EFunction>(
            EFn::kValueBlockAggMin,
            sbe::makeEs(makeE<EVariable>(bitsetSlot), makeE<EVariable>(blockSlot)));
        auto compiledMinExpr = compileAggExpression(*compiledExpr, &aggAccessor);

        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledMinExpr.get()));

        ASSERT_EQ(result.tag(), value::TypeTags::NumberInt32);
        auto expectedMin = makeInt32(-10);
        auto [t, v] = value::compareValue(
            result.tag(), result.value(), expectedMin.first, expectedMin.second);

        ASSERT_EQ(t, value::TypeTags::NumberInt32);
        ASSERT_EQ(value::bitcastTo<int32_t>(v), 0);
    }

    {
        aggAccessor.reset(value::TagValueView::numberInt32(100));

        auto compiledExpr = sbe::makeE<sbe::EFunction>(
            EFn::kValueBlockAggMax,
            sbe::makeEs(makeE<EVariable>(bitsetSlot), makeE<EVariable>(blockSlot)));

        auto compiledMaxExpr = compileAggExpression(*compiledExpr, &aggAccessor);

        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledMaxExpr.get()));

        ASSERT_EQ(result.tag(), value::TypeTags::NumberInt32);
        auto expectedMax = makeInt32(100);
        auto [t, v] = value::compareValue(
            result.tag(), result.value(), expectedMax.first, expectedMax.second);

        ASSERT_EQ(t, value::TypeTags::NumberInt32);
        ASSERT_EQ(value::bitcastTo<int32_t>(v), 0);
    }

    // Exercise the tryMin/tryMax fast path to get block level min/max when bitset is allTrue

    auto allTrueBitset = makeBoolBlock({true, true, true, true, true});
    bitsetAccessor.reset(sbe::value::TypeTags::valueBlock,
                         value::bitcastFrom<value::ValueBlock*>(allTrueBitset.get()));
    {
        aggAccessor.reset(value::TagValueView::nothing());
        auto compiledExpr = sbe::makeE<sbe::EFunction>(
            EFn::kValueBlockAggMin,
            sbe::makeEs(makeE<EVariable>(bitsetSlot), makeE<EVariable>(blockSlot)));
        auto compiledMinExpr = compileAggExpression(*compiledExpr, &aggAccessor);

        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledMinExpr.get()));

        ASSERT_EQ(result.tag(), value::TypeTags::NumberInt32);
        auto expectedMin = makeInt32(10);
        auto [t, v] = value::compareValue(
            result.tag(), result.value(), expectedMin.first, expectedMin.second);

        ASSERT_EQ(t, value::TypeTags::NumberInt32);
        ASSERT_EQ(value::bitcastTo<int32_t>(v), 0);
    }

    {
        aggAccessor.reset(value::TagValueView::nothing());

        auto compiledExpr = sbe::makeE<sbe::EFunction>(
            EFn::kValueBlockAggMax,
            sbe::makeEs(makeE<EVariable>(bitsetSlot), makeE<EVariable>(blockSlot)));

        auto compiledMaxExpr = compileAggExpression(*compiledExpr, &aggAccessor);

        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledMaxExpr.get()));

        ASSERT_EQ(result.tag(), value::TypeTags::NumberInt32);
        auto expectedMax = makeInt32(50);
        auto [t, v] = value::compareValue(
            result.tag(), result.value(), expectedMax.first, expectedMax.second);

        ASSERT_EQ(t, value::TypeTags::NumberInt32);
        ASSERT_EQ(value::bitcastTo<int32_t>(v), 0);
    }
}

TEST_F(SBEBlockExpressionTest, BlockApplyLambdaTest) {
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);

    FrameId frame = 10;
    // Multiply each value by two.
    auto expr = makeE<sbe::EFunction>(
        EFn::kValueBlockApplyLambda,
        sbe::makeEs(makeC(makeNothing()),
                    makeE<EVariable>(blockSlot),
                    makeE<ELocalLambda>(frame,
                                        makeE<EPrimBinary>(EPrimBinary::Op::mul,
                                                           makeE<EVariable>(frame, 0),
                                                           makeC(makeInt32(2))))));
    auto compiledExpr = compileExpression(*expr);

    value::HeterogeneousBlock block;
    block.push_back(makeInt32(42));
    block.push_back(makeInt32(43));
    block.push_back(makeInt32(44));
    block.push_back(makeNothing());
    block.push_back(makeInt32(46));

    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));
    value::TagValueOwned result =
        value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    assertBlockEq(result.tag(),
                  result.value(),
                  std::vector<std::pair<value::TypeTags, value::Value>>{
                      makeInt32(84), makeInt32(86), makeInt32(88), makeNothing(), makeInt32(92)});
}

TEST_F(SBEBlockExpressionTest, BlockApplyMaskedLambdaTest) {
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    value::ViewOfValueAccessor maskAccessor;
    auto maskSlot = bindAccessor(&maskAccessor);

    FrameId frame = 10;
    // Multiply each value by two.
    auto expr = makeE<sbe::EFunction>(
        EFn::kValueBlockApplyLambda,
        sbe::makeEs(makeE<EVariable>(maskSlot),
                    makeE<EVariable>(blockSlot),
                    makeE<ELocalLambda>(frame,
                                        makeE<EPrimBinary>(EPrimBinary::Op::mul,
                                                           makeE<EVariable>(frame, 0),
                                                           makeC(makeInt32(2))))));
    auto compiledExpr = compileExpression(*expr);

    value::HeterogeneousBlock block;
    block.push_back(makeInt32(42));
    block.push_back(makeInt32(43));
    block.push_back(makeInt32(44));
    block.push_back(makeNothing());
    block.push_back(makeInt32(46));

    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));

    auto mask = makeHeterogeneousBoolBlock({true, false, true, true, false});
    maskAccessor.reset(sbe::value::TypeTags::valueBlock,
                       value::bitcastFrom<value::ValueBlock*>(mask.get()));

    value::TagValueOwned result =
        value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    assertBlockEq(result.tag(),
                  result.value(),
                  std::vector<std::pair<value::TypeTags, value::Value>>{
                      makeInt32(84), makeNothing(), makeInt32(88), makeNothing(), makeNothing()});
}

// Tracks the owned values returned by the masked lambda, independently of the input block.
class CountingBlock final : public value::ValueBlock {
public:
    explicit CountingBlock(int* live) : _live(live) {
        ++*_live;
    }

    ~CountingBlock() override {
        --*_live;
    }

    std::unique_ptr<value::ValueBlock> clone() const override {
        return std::make_unique<CountingBlock>(_live);
    }

    size_t count() override {
        return 0;
    }

    int getApproximateSize() const override {
        return sizeof(*this);
    }

protected:
    value::DeblockedTagVals deblock(boost::optional<value::DeblockedTagValStorage>&) override {
        MONGO_UNREACHABLE;
    }

private:
    int* _live;
};

TEST_F(SBEBlockExpressionTest, InterruptedMaskedLambdaReleasesPriorOwnedResults) {
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    value::ViewOfValueAccessor maskAccessor;
    auto maskSlot = bindAccessor(&maskAccessor);

    auto [arrayTag, arrayVal] = makeArray(BSON_ARRAY(false));
    FrameId frame = 10;
    auto expr = makeE<EFunction>(
        EFn::kValueBlockApplyLambda,
        makeEs(makeE<EVariable>(maskSlot),
               makeE<EVariable>(blockSlot),
               makeE<ELocalLambda>(
                   frame,
                   makeE<EIf>(makeE<EFunction>(EFn::kIsMember,
                                               makeEs(makeC(makeBool(true)),
                                                      makeE<EConstant>(arrayTag, arrayVal))),
                              makeC(makeNothing()),
                              makeE<EVariable>(frame, 0)))));
    auto code = compileExpression(*expr);

    int live = 0;
    value::HeterogeneousBlock block;
    for (int i = 0; i < 1024; ++i) {
        block.push_back(value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(new CountingBlock(&live)));
    }
    blockAccessor.reset(value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));
    auto mask = makeHeterogeneousBoolBlock(std::vector<bool>(1024, true));
    maskAccessor.reset(value::TypeTags::valueBlock,
                       value::bitcastFrom<value::ValueBlock*>(mask.get()));

    CountingInterruptible interruptible(1);
    ASSERT_THROWS_CODE(_vm.run(code.get(), &interruptible), DBException, ErrorCodes::Interrupted);
    ASSERT_EQ(interruptible.checks(), 1);
    ASSERT_EQ(live, 1024);
}

void SBEBlockExpressionTest::testBlockLogicalOp(EPrimBinary::Op scalarOp,
                                                EFn blockFunctionName,
                                                value::ValueBlock* leftBlock,
                                                value::ValueBlock* rightBlock,
                                                BlockType bt) {
    auto leftValuesNum = leftBlock->count();
    auto rightValuesNum = rightBlock->count();
    ASSERT_EQ(leftValuesNum, rightValuesNum) << " left block has " << leftValuesNum
                                             << " values while right block has " << rightValuesNum;

    value::ViewOfValueAccessor leftAccessor;
    value::ViewOfValueAccessor rightAccessor;
    value::ViewOfValueAccessor leftScalarAccessor;
    value::ViewOfValueAccessor rightScalarAccessor;

    auto leftBlockSlot = bindAccessor(&leftAccessor);
    auto rightBlockSlot = bindAccessor(&rightAccessor);
    auto leftScalarSlot = bindAccessor(&leftScalarAccessor);
    auto rightScalarSlot = bindAccessor(&rightScalarAccessor);

    leftAccessor.reset(sbe::value::TypeTags::valueBlock,
                       value::bitcastFrom<value::ValueBlock*>(leftBlock));
    rightAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(rightBlock));

    {
        // Run the block expresseion.
        auto blockExpr = makeE<sbe::EFunction>(
            blockFunctionName,
            sbe::makeEs(makeE<EVariable>(leftBlockSlot), makeE<EVariable>(rightBlockSlot)));
        auto compiledBlockExpr = compileExpression(*blockExpr);
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledBlockExpr.get()));

        // Compare the results against the result of the scalar operation.
        auto scalarExpr = sbe::makeE<sbe::EPrimBinary>(
            scalarOp, makeE<EVariable>(leftScalarSlot), makeE<EVariable>(rightScalarSlot));


        std::vector<std::pair<value::TypeTags, value::Value>> scalarResults;
        scalarResults.reserve(leftValuesNum);

        auto leftExtractedValues = leftBlock->extract();
        auto rightExtractedValues = rightBlock->extract();

        for (size_t i = 0; i < leftValuesNum; ++i) {
            leftScalarAccessor.reset(leftExtractedValues.tags()[i], leftExtractedValues.vals()[i]);
            rightScalarAccessor.reset(rightExtractedValues.tags()[i],
                                      rightExtractedValues.vals()[i]);

            auto compiledScalarExpr = compileExpression(*scalarExpr);
            scalarResults.push_back(runCompiledExpression(compiledScalarExpr.get()));
        }

        assertBlockEq(result.tag(), result.value(), scalarResults);

        if (BlockType::MONOBLOCK == bt) {  // It should be a MonoBlock
            auto* block = value::bitcastTo<value::ValueBlock*>(result.value());
            ASSERT(block->as<value::MonoBlock>());
        }

        if (BlockType::BOOLBLOCK == bt) {  // It should be a BoolBlock
            auto* block = value::bitcastTo<value::ValueBlock*>(result.value());
            ASSERT(block->as<value::BoolBlock>());
        }
    }
}

TEST_F(SBEBlockExpressionTest, BlockHeterogeneousLogicAndOrTest) {
    size_t monoBlockSize = 5;

    auto [fTag, fVal] = makeBool(false);
    std::unique_ptr<value::ValueBlock> falseMonoblock =
        std::make_unique<value::MonoBlock>(monoBlockSize, fTag, fVal);

    auto [tTag, tVal] = makeBool(true);
    std::unique_ptr<value::ValueBlock> trueMonoblock =
        std::make_unique<value::MonoBlock>(monoBlockSize, tTag, tVal);

    auto [lTag, lVal] = makeDouble(2.5);
    std::unique_ptr<value::ValueBlock> leftMonoblock =
        std::make_unique<value::MonoBlock>(monoBlockSize, lTag, lVal);

    value::TagValueOwned s = value::TagValueOwned::fromRaw(value::makeSmallString("small"));
    std::unique_ptr<value::ValueBlock> rightMonoblock =
        std::make_unique<value::MonoBlock>(monoBlockSize, s.tag(), s.value());

    value::HeterogeneousBlock leftBlockValues;
    leftBlockValues.push_back(makeBool(true));
    leftBlockValues.push_back(makeInt32(43));
    leftBlockValues.push_back(makeBool(false));
    leftBlockValues.push_back(makeNothing());
    leftBlockValues.push_back(makeBool(true));

    value::HeterogeneousBlock rightBlockValues;
    rightBlockValues.push_back(makeBool(true));
    rightBlockValues.push_back(makeBool(true));
    rightBlockValues.push_back(makeBool(false));
    rightBlockValues.push_back(makeBool(true));
    rightBlockValues.push_back(makeBool(false));

    {  // AND
        testBlockLogicalOp(sbe::EPrimBinary::logicAnd,
                           EFn::kValueBlockLogicalAnd,
                           &leftBlockValues,
                           &rightBlockValues);
    }

    {
        // AND reverse inputs.
        testBlockLogicalOp(sbe::EPrimBinary::logicAnd,
                           EFn::kValueBlockLogicalAnd,
                           &rightBlockValues,
                           &leftBlockValues);
    }

    {
        // OR
        testBlockLogicalOp(sbe::EPrimBinary::logicOr,
                           EFn::kValueBlockLogicalOr,
                           &leftBlockValues,
                           &rightBlockValues);
    }

    {
        // OR reverse inputs.
        testBlockLogicalOp(sbe::EPrimBinary::logicOr,
                           EFn::kValueBlockLogicalOr,
                           &rightBlockValues,
                           &leftBlockValues,
                           BlockType::BOOLBLOCK);
    }

    rightBlockValues.clear();
    rightBlockValues.push_back(makeBool(false));
    rightBlockValues.push_back(makeDouble(12.5));
    rightBlockValues.push_back(makeNothing());
    rightBlockValues.push_back(makeBool(true));
    rightBlockValues.push_back(makeBool(true));

    {
        // AND
        testBlockLogicalOp(sbe::EPrimBinary::logicAnd,
                           EFn::kValueBlockLogicalAnd,
                           &rightBlockValues,
                           &leftBlockValues);
    }

    {
        // AND reverse inputs.
        testBlockLogicalOp(sbe::EPrimBinary::logicAnd,
                           EFn::kValueBlockLogicalAnd,
                           &rightBlockValues,
                           &leftBlockValues);
    }

    {
        // OR
        testBlockLogicalOp(sbe::EPrimBinary::logicOr,
                           EFn::kValueBlockLogicalOr,
                           &leftBlockValues,
                           &rightBlockValues);
    }

    {
        // OR reverse inputs.
        testBlockLogicalOp(sbe::EPrimBinary::logicOr,
                           EFn::kValueBlockLogicalOr,
                           &rightBlockValues,
                           &leftBlockValues);
    }

    // Monoblocks
    {
        // AND with false monoblock.
        testBlockLogicalOp(sbe::EPrimBinary::logicAnd,
                           EFn::kValueBlockLogicalAnd,
                           &leftBlockValues,
                           falseMonoblock.get());
    }

    {
        // AND with false monoblock reverse inputs.
        testBlockLogicalOp(sbe::EPrimBinary::logicAnd,
                           EFn::kValueBlockLogicalAnd,
                           falseMonoblock.get(),
                           &leftBlockValues,
                           BlockType::MONOBLOCK);
    }

    {
        // OR with false monoblock.
        testBlockLogicalOp(sbe::EPrimBinary::logicOr,
                           EFn::kValueBlockLogicalOr,
                           &leftBlockValues,
                           falseMonoblock.get());
    }

    {
        // OR with false monoblock reverse inputs.
        testBlockLogicalOp(sbe::EPrimBinary::logicOr,
                           EFn::kValueBlockLogicalOr,
                           falseMonoblock.get(),
                           &leftBlockValues);
    }

    {
        // AND with true monoblock.
        testBlockLogicalOp(sbe::EPrimBinary::logicAnd,
                           EFn::kValueBlockLogicalAnd,
                           &leftBlockValues,
                           trueMonoblock.get());
    }

    {
        // AND with true monoblock reverse inputs.
        testBlockLogicalOp(sbe::EPrimBinary::logicAnd,
                           EFn::kValueBlockLogicalAnd,
                           trueMonoblock.get(),
                           &leftBlockValues);
    }

    {
        // OR with true monoblock.
        testBlockLogicalOp(sbe::EPrimBinary::logicOr,
                           EFn::kValueBlockLogicalOr,
                           &leftBlockValues,
                           trueMonoblock.get());
    }

    {
        // OR with true monoblock reverse inputs.
        testBlockLogicalOp(sbe::EPrimBinary::logicOr,
                           EFn::kValueBlockLogicalOr,
                           trueMonoblock.get(),
                           &leftBlockValues,
                           BlockType::MONOBLOCK);
    }

    {
        // AND true monoblock and non boolean monoblock.
        testBlockLogicalOp(sbe::EPrimBinary::logicAnd,
                           EFn::kValueBlockLogicalAnd,
                           leftMonoblock.get(),
                           trueMonoblock.get(),
                           BlockType::MONOBLOCK);
    }

    {
        // AND true monoblock and non boolean monoblock reversed.
        testBlockLogicalOp(sbe::EPrimBinary::logicAnd,
                           EFn::kValueBlockLogicalAnd,
                           trueMonoblock.get(),
                           rightMonoblock.get(),
                           BlockType::MONOBLOCK);
    }

    {
        // AND false monoblock and non boolean monoblock.
        testBlockLogicalOp(sbe::EPrimBinary::logicAnd,
                           EFn::kValueBlockLogicalAnd,
                           leftMonoblock.get(),
                           falseMonoblock.get(),
                           BlockType::MONOBLOCK);
    }

    {
        // AND false monoblock and non boolean monoblock reversed.
        testBlockLogicalOp(sbe::EPrimBinary::logicAnd,
                           EFn::kValueBlockLogicalAnd,
                           falseMonoblock.get(),
                           rightMonoblock.get(),
                           BlockType::MONOBLOCK);
    }

    {
        // AND non boolean monoblocks.
        testBlockLogicalOp(sbe::EPrimBinary::logicAnd,
                           EFn::kValueBlockLogicalAnd,
                           leftMonoblock.get(),
                           rightMonoblock.get(),
                           BlockType::MONOBLOCK);
    }

    {
        // OR true monoblock and non boolean monoblock.
        testBlockLogicalOp(sbe::EPrimBinary::logicOr,
                           EFn::kValueBlockLogicalOr,
                           leftMonoblock.get(),
                           trueMonoblock.get(),
                           BlockType::MONOBLOCK);
    }

    {
        // OR true monoblock and non boolean monoblock reversed.
        testBlockLogicalOp(sbe::EPrimBinary::logicOr,
                           EFn::kValueBlockLogicalOr,
                           trueMonoblock.get(),
                           rightMonoblock.get(),
                           BlockType::MONOBLOCK);
    }

    {
        // OR false monoblock and non boolean monoblock.
        testBlockLogicalOp(sbe::EPrimBinary::logicOr,
                           EFn::kValueBlockLogicalOr,
                           leftMonoblock.get(),
                           falseMonoblock.get(),
                           BlockType::MONOBLOCK);
    }

    {
        // OR false monoblock and non boolean monoblock reversed.
        testBlockLogicalOp(sbe::EPrimBinary::logicOr,
                           EFn::kValueBlockLogicalOr,
                           falseMonoblock.get(),
                           rightMonoblock.get(),
                           BlockType::MONOBLOCK);
    }

    {
        // OR non boolean monoblocks.
        testBlockLogicalOp(sbe::EPrimBinary::logicOr,
                           EFn::kValueBlockLogicalOr,
                           leftMonoblock.get(),
                           rightMonoblock.get(),
                           BlockType::MONOBLOCK);
    }

    leftBlockValues.clear();
    leftBlockValues.push_back(value::makeSmallString("small"));
    leftBlockValues.push_back(makeNothing());
    leftBlockValues.push_back(makeNothing());
    leftBlockValues.push_back(makeInt32(125));
    leftBlockValues.push_back(makeDecimal("5.5"));

    rightBlockValues.clear();
    rightBlockValues.push_back(makeNothing());
    rightBlockValues.push_back(makeInt32(124));
    rightBlockValues.push_back(value::makeSmallString("another"));
    rightBlockValues.push_back(makeNothing());
    rightBlockValues.push_back(makeNothing());

    {
        // AND non boolean produces Nothing monoblock.
        testBlockLogicalOp(sbe::EPrimBinary::logicAnd,
                           EFn::kValueBlockLogicalAnd,
                           &leftBlockValues,
                           &rightBlockValues,
                           BlockType::MONOBLOCK);
    }

    {
        // OR non boolean produces Nothing monoblock.
        testBlockLogicalOp(sbe::EPrimBinary::logicOr,
                           EFn::kValueBlockLogicalOr,
                           &leftBlockValues,
                           &rightBlockValues,
                           BlockType::MONOBLOCK);
    }

    // Bool block
    leftBlockValues.clear();
    leftBlockValues.push_back(makeBool(false));
    leftBlockValues.push_back(makeBool(true));
    leftBlockValues.push_back(makeBool(false));
    leftBlockValues.push_back(makeBool(true));
    leftBlockValues.push_back(makeBool(true));

    rightBlockValues.clear();
    rightBlockValues.push_back(makeBool(false));
    rightBlockValues.push_back(makeBool(false));
    rightBlockValues.push_back(makeBool(true));
    rightBlockValues.push_back(makeBool(true));
    rightBlockValues.push_back(makeBool(false));

    {
        // AND BoolBlock
        testBlockLogicalOp(sbe::EPrimBinary::logicAnd,
                           EFn::kValueBlockLogicalAnd,
                           &leftBlockValues,
                           &rightBlockValues,
                           BlockType::BOOLBLOCK);
    }

    {
        // OR BoolBlock.
        testBlockLogicalOp(sbe::EPrimBinary::logicOr,
                           EFn::kValueBlockLogicalOr,
                           &leftBlockValues,
                           &rightBlockValues,
                           BlockType::BOOLBLOCK);
    }
}

TEST_F(SBEBlockExpressionTest, BlockLogicAndOrTest) {
    value::ViewOfValueAccessor blockAccessorLeft;
    value::ViewOfValueAccessor blockAccessorRight;
    value::ViewOfValueAccessor falseMonoBlockAccessor;
    value::ViewOfValueAccessor trueMonoBlockAccessor;
    value::ViewOfValueAccessor nothingMonoBlockAccessor;
    auto blockLeftSlot = bindAccessor(&blockAccessorLeft);
    auto blockRightSlot = bindAccessor(&blockAccessorRight);
    auto falseMonoBlockSlot = bindAccessor(&falseMonoBlockAccessor);
    auto trueMonoBlockSlot = bindAccessor(&trueMonoBlockAccessor);
    auto nothingMonoBlockSlot = bindAccessor(&nothingMonoBlockAccessor);

    auto leftBlock = makeHeterogeneousBoolBlock({true, false, true, false});
    blockAccessorLeft.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(leftBlock.get()));

    auto rightBlock = makeHeterogeneousBoolBlock({true, true, false, false});
    blockAccessorRight.reset(sbe::value::TypeTags::valueBlock,
                             value::bitcastFrom<value::ValueBlock*>(rightBlock.get()));

    auto [fTag, fVal] = makeBool(false);
    std::unique_ptr<value::ValueBlock> falseMonoBlock =
        std::make_unique<value::MonoBlock>(leftBlock->count(), fTag, fVal);
    falseMonoBlockAccessor.reset(sbe::value::TypeTags::valueBlock,
                                 value::bitcastFrom<value::ValueBlock*>(falseMonoBlock.get()));

    auto [tTag, tVal] = makeBool(true);
    std::unique_ptr<value::ValueBlock> trueMonoBlock =
        std::make_unique<value::MonoBlock>(leftBlock->count(), tTag, tVal);
    trueMonoBlockAccessor.reset(sbe::value::TypeTags::valueBlock,
                                value::bitcastFrom<value::ValueBlock*>(trueMonoBlock.get()));

    std::unique_ptr<value::ValueBlock> nothingMonoBlock =
        std::make_unique<value::MonoBlock>(leftBlock->count(), value::TypeTags::Nothing, 0);
    nothingMonoBlockAccessor.reset(sbe::value::TypeTags::valueBlock,
                                   value::bitcastFrom<value::ValueBlock*>(nothingMonoBlock.get()));

    {
        auto expr = makeE<sbe::EFunction>(
            EFn::kValueBlockLogicalAnd,
            sbe::makeEs(makeE<EVariable>(blockLeftSlot), makeE<EVariable>(blockRightSlot)));
        auto compiledExpr = compileExpression(*expr);

        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockOfBool(result.tag(), result.value(), {true, false, false, false});
    }

    {
        auto expr = makeE<sbe::EFunction>(
            EFn::kValueBlockLogicalOr,
            sbe::makeEs(makeE<EVariable>(blockLeftSlot), makeE<EVariable>(blockRightSlot)));
        auto compiledExpr = compileExpression(*expr);

        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockOfBool(result.tag(), result.value(), {true, true, true, false});
    }

    {
        // MonoBlock test
        std::vector<value::SlotId> blockSlots{
            blockLeftSlot, falseMonoBlockSlot, trueMonoBlockSlot, nothingMonoBlockSlot};
        std::vector<std::unique_ptr<value::ValueBlock>> kBlocks;
        kBlocks.push_back(leftBlock->clone());
        kBlocks.push_back(falseMonoBlock->clone());
        kBlocks.push_back(trueMonoBlock->clone());
        kBlocks.push_back(nothingMonoBlock->clone());

        for (size_t i = 0; i < blockSlots.size(); ++i) {
            for (size_t j = 0; j < blockSlots.size(); ++j) {
                auto andExpr = makeE<sbe::EFunction>(
                    EFn::kValueBlockLogicalAnd,
                    sbe::makeEs(makeE<EVariable>(blockSlots[i]), makeE<EVariable>(blockSlots[j])));
                auto compiledAndExpr = compileExpression(*andExpr);

                value::TagValueOwned andRes =
                    value::TagValueOwned::fromRaw(runCompiledExpression(compiledAndExpr.get()));

                auto orExpr = makeE<sbe::EFunction>(
                    EFn::kValueBlockLogicalOr,
                    sbe::makeEs(makeE<EVariable>(blockSlots[i]), makeE<EVariable>(blockSlots[j])));
                auto compiledOrExpr = compileExpression(*orExpr);

                value::TagValueOwned orRes =
                    value::TagValueOwned::fromRaw(runCompiledExpression(compiledOrExpr.get()));

                auto [andNaive, orNaive] =
                    naiveLogicalAndOr(kBlocks[i]->clone(), kBlocks[j]->clone());

                assertBlockOfBool(andRes.tag(), andRes.value(), andNaive);
                assertBlockOfBool(orRes.tag(), orRes.value(), orNaive);
            }
        }
    }

    {
        // N-ary test: every combination of 3 operands (including MonoBlocks in any position, so
        // that short-circuiting happens at each step) must match the chained binary evaluation.
        std::vector<value::SlotId> blockSlots{
            blockLeftSlot, falseMonoBlockSlot, trueMonoBlockSlot, nothingMonoBlockSlot};
        std::vector<std::vector<boost::optional<bool>>> kValues;
        for (auto* b :
             {leftBlock.get(), falseMonoBlock.get(), trueMonoBlock.get(), nothingMonoBlock.get()}) {
            auto ext = b->extract();
            std::vector<boost::optional<bool>> v;
            for (size_t k = 0; k < ext.count(); ++k) {
                v.push_back(ext.tags()[k] == value::TypeTags::Nothing
                                ? boost::optional<bool>{}
                                : boost::optional<bool>{value::bitcastTo<bool>(ext.vals()[k])});
            }
            kValues.push_back(std::move(v));
        }

        auto fold = [](bool isAnd, boost::optional<bool> l, boost::optional<bool> r) {
            if (!l) {
                return boost::optional<bool>{};
            }
            return (*l == isAnd) ? r : l;
        };

        for (bool isAnd : {true, false}) {
            for (size_t i = 0; i < blockSlots.size(); ++i) {
                for (size_t j = 0; j < blockSlots.size(); ++j) {
                    for (size_t k = 0; k < blockSlots.size(); ++k) {
                        auto expr = makeE<sbe::EFunction>(
                            isAnd ? EFn::kValueBlockLogicalAnd : EFn::kValueBlockLogicalOr,
                            sbe::makeEs(makeE<EVariable>(blockSlots[i]),
                                        makeE<EVariable>(blockSlots[j]),
                                        makeE<EVariable>(blockSlots[k])));
                        auto compiledExpr = compileExpression(*expr);
                        value::TagValueOwned res = value::TagValueOwned::fromRaw(
                            runCompiledExpression(compiledExpr.get()));

                        std::vector<boost::optional<bool>> expected;
                        for (size_t n = 0; n < kValues[i].size(); ++n) {
                            expected.push_back(fold(
                                isAnd, fold(isAnd, kValues[i][n], kValues[j][n]), kValues[k][n]));
                        }
                        assertBlockOfBool(res.tag(), res.value(), expected);

                        // When the combination of arguments ends up returning the last operand
                        // value, check that it is returned without being manipulated.
                        const auto& neutralValue = isAnd ? trueMonoBlockSlot : falseMonoBlockSlot;
                        if (blockSlots[i] == neutralValue && blockSlots[j] == neutralValue &&
                            blockSlots[k] == blockLeftSlot) {
                            auto directRes =
                                value::TagValueMaybeOwned::fromRaw(runExpression(*expr));
                            ASSERT_FALSE(directRes.owned());
                            ASSERT_EQ(directRes.tag(), value::TypeTags::valueBlock);
                            ASSERT_EQ(directRes.value(),
                                      value::bitcastFrom<value::ValueBlock*>(leftBlock.get()));
                        }
                    }
                }
            }
        }
    }

    // Verify that owned stack values have their ownership properly transferred.
    for (bool isAnd : {true, false}) {
        for (bool shortCircuitAtMiddle : {true, false}) {
            auto makeOwnedBlock = [](bool fill) {
                return makeE<sbe::EFunction>(
                    EFn::kValueBlockNewFill,
                    sbe::makeEs(makeC(makeBool(fill)), makeC(makeInt32(4))));
            };
            auto expr = makeE<sbe::EFunction>(
                isAnd ? EFn::kValueBlockLogicalAnd : EFn::kValueBlockLogicalOr,
                sbe::makeEs(makeOwnedBlock(isAnd),
                            makeOwnedBlock(shortCircuitAtMiddle ? !isAnd : isAnd),
                            makeOwnedBlock(!isAnd)));
            auto result = value::TagValueMaybeOwned::fromRaw(runExpression(*expr));
            ASSERT_TRUE(result.owned());
            assertBlockOfBool(result.tag(), result.value(), {!isAnd, !isAnd, !isAnd, !isAnd});
        }
    }

    {
        // BoolBlock test
        value::ViewOfValueAccessor boolBlockAccessorLeft;
        value::ViewOfValueAccessor boolBlockAccessorRight;
        auto boolBlockLeftSlot = bindAccessor(&boolBlockAccessorLeft);
        auto boolBlockRightSlot = bindAccessor(&boolBlockAccessorRight);

        auto leftBoolBlock = makeBoolBlock({true, false, true, false});
        boolBlockAccessorLeft.reset(sbe::value::TypeTags::valueBlock,
                                    value::bitcastFrom<value::ValueBlock*>(leftBoolBlock.get()));

        auto rightBoolBlock = makeBoolBlock({true, true, false, false});
        boolBlockAccessorRight.reset(sbe::value::TypeTags::valueBlock,
                                     value::bitcastFrom<value::ValueBlock*>(rightBoolBlock.get()));

        auto andExpr = makeE<sbe::EFunction>(
            EFn::kValueBlockLogicalAnd,
            sbe::makeEs(makeE<EVariable>(boolBlockLeftSlot), makeE<EVariable>(boolBlockRightSlot)));
        auto compiledAndExpr = compileExpression(*andExpr);

        value::TagValueOwned andRes =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledAndExpr.get()));

        auto orExpr = makeE<sbe::EFunction>(
            EFn::kValueBlockLogicalOr,
            sbe::makeEs(makeE<EVariable>(boolBlockLeftSlot), makeE<EVariable>(boolBlockRightSlot)));
        auto compiledOrExpr = compileExpression(*orExpr);

        value::TagValueOwned orRes =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledOrExpr.get()));

        assertBlockOfBool(andRes.tag(), andRes.value(), {true, false, false, false});
        assertBlockOfBool(orRes.tag(), orRes.value(), {true, true, true, false});

        // Test HeterogeneousBlock fallback when applying the op to a bool block on one side and
        // heterogeneous on the other.
        auto heterogeneousAndExpr = makeE<sbe::EFunction>(
            EFn::kValueBlockLogicalAnd,
            sbe::makeEs(makeE<EVariable>(blockLeftSlot), makeE<EVariable>(boolBlockRightSlot)));
        auto compiledHeterogeneousAndExpr = compileExpression(*andExpr);

        value::TagValueOwned andHeterogeneous = value::TagValueOwned::fromRaw(
            runCompiledExpression(compiledHeterogeneousAndExpr.get()));

        auto heretergeneousOrExpr = makeE<sbe::EFunction>(
            EFn::kValueBlockLogicalOr,
            sbe::makeEs(makeE<EVariable>(blockLeftSlot), makeE<EVariable>(boolBlockRightSlot)));
        auto compiledHeterogeneousOrExpr = compileExpression(*orExpr);

        value::TagValueOwned orHeterogeneous =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledHeterogeneousOrExpr.get()));

        assertBlockOfBool(
            andHeterogeneous.tag(), andHeterogeneous.value(), {true, false, false, false});
        assertBlockOfBool(
            orHeterogeneous.tag(), orHeterogeneous.value(), {true, true, true, false});
    }
}

void SBEBlockExpressionTest::testFoldF(std::vector<std::pair<value::TypeTags, value::Value>> vals,
                                       std::vector<int32_t> filterPosInfo,
                                       std::vector<boost::optional<bool>> expectedResult) {
    value::ViewOfValueAccessor valBlockAccessor;
    value::ViewOfValueAccessor cellBlockAccessor;
    auto valBlockSlot = bindAccessor(&valBlockAccessor);
    auto cellBlockSlot = bindAccessor(&cellBlockAccessor);

    auto materializedCellBlock = std::make_unique<value::MaterializedCellBlock>();
    materializedCellBlock->_deblocked = nullptr;  // This is never read by the test.
    materializedCellBlock->_filterPosInfo = filterPosInfo;

    auto valBlock = std::make_unique<value::HeterogeneousBlock>();
    for (auto v : vals) {
        valBlock->push_back(v);
    }
    valBlockAccessor.reset(sbe::value::TypeTags::valueBlock,
                           value::bitcastFrom<value::ValueBlock*>(valBlock.get()));
    cellBlockAccessor.reset(sbe::value::TypeTags::cellBlock,
                            value::bitcastFrom<value::CellBlock*>(materializedCellBlock.get()));

    {
        auto expr = makeE<sbe::EFunction>(
            EFn::kCellFoldValues_F,
            sbe::makeEs(makeE<EVariable>(valBlockSlot), makeE<EVariable>(cellBlockSlot)));
        auto compiledExpr = compileExpression(*expr);

        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockOfBool(result.tag(), result.value(), expectedResult);
    }
}

TEST_F(SBEBlockExpressionTest, CellFoldFTest) {
    // For empty position info and a boolean input, FoldF() should act as an identity function,
    // returning the original input.
    {
        value::ViewOfValueAccessor valBlockAccessor;
        value::ViewOfValueAccessor cellBlockAccessor;
        auto valBlockSlot = bindAccessor(&valBlockAccessor);
        auto cellBlockSlot = bindAccessor(&cellBlockAccessor);

        auto materializedCellBlock = std::make_unique<value::MaterializedCellBlock>();
        materializedCellBlock->_deblocked = nullptr;  // This is never read by the test.
        materializedCellBlock->_filterPosInfo = std::vector<int32_t>{};

        auto valBlock =
            std::make_unique<value::BoolBlock>(std::vector<bool>{true, true, false, false, true});

        valBlockAccessor.reset(sbe::value::TypeTags::valueBlock,
                               value::bitcastFrom<value::ValueBlock*>(valBlock.get()));
        cellBlockAccessor.reset(sbe::value::TypeTags::cellBlock,
                                value::bitcastFrom<value::CellBlock*>(materializedCellBlock.get()));

        {
            auto expr = makeE<sbe::EFunction>(
                EFn::kCellFoldValues_F,
                sbe::makeEs(makeE<EVariable>(valBlockSlot), makeE<EVariable>(cellBlockSlot)));

            auto [owned, runTag, runVal] = runExpression(*expr);

            ASSERT_FALSE(owned);
            ASSERT_EQ(runTag, value::TypeTags::valueBlock);
            ASSERT_EQ(runVal, value::bitcastFrom<value::ValueBlock*>(valBlock.get()));
        }
    }

    testFoldF({makeBool(true),
               makeBool(true),
               makeBool(false),
               makeBool(false),
               makeBool(true)},                 // Values.
              {},                               // Position info.
              {true, true, false, false, true}  // Expected result.
    );

    testFoldF({makeBool(true),
               makeBool(true),
               makeBool(false),
               makeBool(false),
               makeBool(true)},          // Values.
              {1, 1, 2, 1},              // Position info.
              {true, true, false, true}  // Expected result.
    );


    testFoldF({makeBool(true),
               makeNothing(),
               makeInt32(123),
               makeBool(false),
               makeBool(true)},                  // Values.
              {},                                // Position info.
              {true, false, false, false, true}  // Expected result.
    );


    //
    // Non-empty position info edge case tests.
    //

    testFoldF({},  // Values.
              {},  // Position info.
              {}   // Expected result.
    );

    testFoldF({makeBool(false)},  // Values.
              {1},                // Position info.
              {false}             // Expected result.
    );

    testFoldF({makeBool(true)},  // Values.
              {1},               // Position info.
              {true}             // Expected result.
    );

    testFoldF({makeNothing()},  // Values.
              {1},              // Position info.
              {false}           // Expected result.
    );

    testFoldF({},      // Values.
              {0},     // Position info.
              {false}  // Expected result.
    );

    testFoldF({makeBool(true),
               makeBool(true),
               makeBool(false),
               makeBool(false),
               makeBool(true)},  // Values.
              {5},               // Position info.
              {true}             // Expected result.
    );
    testFoldF({makeBool(true),
               makeBool(true),
               makeBool(false),
               makeBool(false),
               makeBool(true)},          // Values.
              {1, 1, 1, 2},              // Position info.
              {true, true, false, true}  // Expected result.
    );
    testFoldF({makeBool(false),
               makeBool(false),
               makeBool(false),
               makeBool(false),
               makeBool(false)},  // Values.
              {5},                // Position info.
              {false}             // Expected result.
    );
    testFoldF({makeBool(false),
               makeBool(false),
               makeBool(false),
               makeBool(false),
               makeBool(false)},  // Values.
              {2, 3},             // Position info.
              {false, false}      // Expected result.
    );
    testFoldF({makeBool(false), makeBool(false), makeBool(false), makeBool(true)},  // Values.
              {3, 1},        // Position info.
              {false, true}  // Expected result.
    );

    testFoldF({makeBool(false), makeBool(false), makeBool(false), makeBool(true)},  // Values.
              {0, 0, 0, 0, 3, 1},                        // Position info.
              {false, false, false, false, false, true}  // Expected result.
    );

    testFoldF({makeNothing(), makeBool(false), makeBool(false)},  // Values.
              {0, 1, 2, 0},                                       // Position info.
              {false, false, false, false}                        // Expected result.
    );

    testFoldF({},                    // Values.
              {0, 0, 0},             // Position info.
              {false, false, false}  // Expected result.
    );
}

void SBEBlockExpressionTest::testCmpScalar(EPrimBinary::Op scalarOp,
                                           EFn cmpFunctionName,
                                           value::ValueBlock* valBlock) {
    invariant(valBlock != nullptr);

    value::ViewOfValueAccessor valBlockAccessor;
    value::ViewOfValueAccessor scalarAccessorLhs;
    value::ViewOfValueAccessor scalarAccessorRhs;
    auto valBlockSlot = bindAccessor(&valBlockAccessor);
    auto scalarSlotLhs = bindAccessor(&scalarAccessorLhs);
    auto scalarSlotRhs = bindAccessor(&scalarAccessorRhs);

    auto deblocked = valBlock->extract();

    valBlockAccessor.reset(sbe::value::TypeTags::valueBlock,
                           value::bitcastFrom<value::ValueBlock*>(valBlock));

    auto expr = makeE<sbe::EFunction>(
        cmpFunctionName,
        sbe::makeEs(makeE<EVariable>(valBlockSlot), makeE<EVariable>(scalarSlotRhs)));
    auto compiledExpr = compileExpression(*expr);

    auto scalarExpr = makeE<sbe::EPrimBinary>(
        scalarOp, makeE<EVariable>(scalarSlotLhs), makeE<EVariable>(scalarSlotRhs));
    auto compiledScalarExpr = compileExpression(*scalarExpr);

    for (size_t i = 0; i < deblocked.count(); ++i) {
        scalarAccessorRhs.reset(deblocked.tags()[i], deblocked.vals()[i]);

        // Run the block expression and get the result.
        value::TagValueOwned result =
            value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        ASSERT_EQ(result.tag(), value::TypeTags::valueBlock);
        auto* resultValBlock = value::getValueBlock(result.value());
        auto resultExtracted = resultValBlock->extract();

        ASSERT_EQ(resultExtracted.count(), deblocked.count());

        for (size_t j = 0; j < resultExtracted.count(); ++j) {
            // Determine the expected result.
            scalarAccessorLhs.reset(deblocked.tags()[j], deblocked.vals()[j]);
            value::TagValueOwned expected =
                value::TagValueOwned::fromRaw(runCompiledExpression(compiledScalarExpr.get()));


            auto [gotTag, gotVal] = resultExtracted[j];

            auto [cmpTag, cmpVal] =
                value::compareValue(gotTag, gotVal, expected.tag(), expected.value());
            ASSERT_EQ(cmpTag, value::TypeTags::NumberInt32) << gotTag << " " << expected.tag();
            ASSERT_EQ(value::bitcastTo<int32_t>(cmpVal), 0)
                << "Comparing " << deblocked[i] << " " << deblocked[j] << " and got "
                << std::pair(gotTag, gotVal) << " expected "
                << std::pair(expected.tag(), expected.value());
        }
    }
}

TEST_F(SBEBlockExpressionTest, ValueBlockCmpScalarTest) {
    auto testValues = std::vector<std::pair<value::TypeTags, value::Value>>{
        makeNothing(),
        makeInt32(123),
        makeInt32(456),
        makeInt64(std::numeric_limits<int32_t>::min()),
        makeInt64(std::numeric_limits<int32_t>::max()),
        makeInt64(std::numeric_limits<int64_t>::min()),
        makeInt64(std::numeric_limits<int64_t>::max()),
        value::makeBigString("foobar"),
        value::makeBigString("baz"),
        makeDouble(999.0),
        makeDouble(111.0),
        makeDecimal("123.456"),
        makeDecimal("456.789"),
    };

    std::unique_ptr<value::HeterogeneousBlock> testBlock =
        std::make_unique<value::HeterogeneousBlock>();
    for (auto tv : testValues) {
        testBlock->push_back(tv);
    }

    testCmpScalar(EPrimBinary::greater, EFn::kValueBlockGtScalar, testBlock.get());
    testCmpScalar(EPrimBinary::greaterEq, EFn::kValueBlockGteScalar, testBlock.get());
    testCmpScalar(EPrimBinary::less, EFn::kValueBlockLtScalar, testBlock.get());
    testCmpScalar(EPrimBinary::lessEq, EFn::kValueBlockLteScalar, testBlock.get());
    testCmpScalar(EPrimBinary::eq, EFn::kValueBlockEqScalar, testBlock.get());
    testCmpScalar(EPrimBinary::neq, EFn::kValueBlockNeqScalar, testBlock.get());
    testCmpScalar(EPrimBinary::cmp3w, EFn::kValueBlockCmp3wScalar, testBlock.get());
}

TEST_F(SBEBlockExpressionTest, ValueBlockCmpScalarHomogeneousTest) {
    std::vector<std::unique_ptr<value::ValueBlock>> testBlocks;
    testBlocks.push_back(makeTestHomogeneousBlock<value::Int32Block, int32_t>());
    testBlocks.push_back(makeTestHomogeneousBlock<value::Int64Block, int64_t>());
    testBlocks.push_back(makeTestHomogeneousBlock<value::DateBlock, int64_t>());
    testBlocks.push_back(makeTestHomogeneousBlock<value::DoubleBlock, double>());
    testBlocks.push_back(makeTestNothingBlock(2));

    for (auto& block : testBlocks) {
        testCmpScalar(EPrimBinary::greater, EFn::kValueBlockGtScalar, block.get());
        testCmpScalar(EPrimBinary::greaterEq, EFn::kValueBlockGteScalar, block.get());
        testCmpScalar(EPrimBinary::less, EFn::kValueBlockLtScalar, block.get());
        testCmpScalar(EPrimBinary::lessEq, EFn::kValueBlockLteScalar, block.get());
        testCmpScalar(EPrimBinary::eq, EFn::kValueBlockEqScalar, block.get());
        testCmpScalar(EPrimBinary::neq, EFn::kValueBlockNeqScalar, block.get());
    }
}

void SBEBlockExpressionTest::testBlockBlockArithmeticOp(EPrimBinary::Op scalarOp,
                                                        EFn blockFunctionName,
                                                        value::ValueBlock* bitsetBlock,
                                                        value::ValueBlock* leftBlock,
                                                        value::ValueBlock* rightBlock,
                                                        bool monoBlockExpected) {
    value::ViewOfValueAccessor bitsetBlockAccessor;
    value::ViewOfValueAccessor leftBlockAccessor;
    value::ViewOfValueAccessor rightBlockAccessor;

    auto bitsetSlot = bindAccessor(&bitsetBlockAccessor);
    auto leftBlockSlot = bindAccessor(&leftBlockAccessor);
    auto rightBlockSlot = bindAccessor(&rightBlockAccessor);

    auto blockMathExpr = sbe::makeE<sbe::EFunction>(blockFunctionName,
                                                    sbe::makeEs(makeE<EVariable>(bitsetSlot),
                                                                makeE<EVariable>(leftBlockSlot),
                                                                makeE<EVariable>(rightBlockSlot)));

    auto blockCompiledExpr = compileExpression(*blockMathExpr);

    if (bitsetBlock) {
        bitsetBlockAccessor.reset(sbe::value::TypeTags::valueBlock,
                                  value::bitcastFrom<value::ValueBlock*>(bitsetBlock));
    } else {
        bitsetBlockAccessor.reset(sbe::value::TypeTags::Nothing, 0);
    }
    leftBlockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(leftBlock));
    rightBlockAccessor.reset(sbe::value::TypeTags::valueBlock,
                             value::bitcastFrom<value::ValueBlock*>(rightBlock));

    // run the block operation
    value::TagValueOwned result =
        value::TagValueOwned::fromRaw(runCompiledExpression(blockCompiledExpr.get()));
    auto* resBlock = value::bitcastTo<value::ValueBlock*>(result.value());
    auto resBlockExtractedValues = resBlock->extract();

    ASSERT_EQ(result.tag(), value::TypeTags::valueBlock);
    if (monoBlockExpected) {
        ASSERT_TRUE(resBlock->as<value::MonoBlock>());
    }

    // run the same operations using the scalar version of the operation
    auto leftExtractedValues = leftBlock->extract();
    auto rightExtractedValues = rightBlock->extract();
    auto resNum = leftExtractedValues.count();

    ASSERT_EQ(resBlockExtractedValues.count(), resNum);

    value::ViewOfValueAccessor leftScalarAccessor;
    value::ViewOfValueAccessor rightScalarAccessor;

    auto leftScalarSlot = bindAccessor(&leftScalarAccessor);
    auto rightScalarSlot = bindAccessor(&rightScalarAccessor);

    auto scalarMathExpr = sbe::makeE<sbe::EPrimBinary>(
        scalarOp, makeE<EVariable>(leftScalarSlot), makeE<EVariable>(rightScalarSlot));

    auto scalarCompiledExpr = compileExpression(*scalarMathExpr);

    if (bitsetBlock) {
        auto bitsetExtractedValues = bitsetBlock->extract();
        for (size_t i = 0; i < resNum; ++i) {
            if (bitsetExtractedValues.tags()[i] != value::TypeTags::Boolean ||
                !value::bitcastTo<bool>(bitsetExtractedValues.vals()[i])) {
                // skip
                continue;
            }

            leftScalarAccessor.reset(leftExtractedValues.tags()[i], leftExtractedValues.vals()[i]);
            rightScalarAccessor.reset(rightExtractedValues.tags()[i],
                                      rightExtractedValues.vals()[i]);
            auto [scalarTag, scalarVal] = runCompiledExpression(scalarCompiledExpr.get());

            ASSERT_EQ(scalarTag, resBlockExtractedValues.tags()[i]);
            ASSERT_EQ(scalarVal, resBlockExtractedValues.vals()[i]);
        }
    } else {
        for (size_t i = 0; i < resNum; ++i) {
            leftScalarAccessor.reset(leftExtractedValues.tags()[i], leftExtractedValues.vals()[i]);
            rightScalarAccessor.reset(rightExtractedValues.tags()[i],
                                      rightExtractedValues.vals()[i]);
            auto [scalarTag, scalarVal] = runCompiledExpression(scalarCompiledExpr.get());

            ASSERT_EQ(scalarTag, resBlockExtractedValues.tags()[i]);
            ASSERT_EQ(scalarVal, resBlockExtractedValues.vals()[i]);
        }
    }
}

void SBEBlockExpressionTest::testBlockScalarArithmeticOp(
    EPrimBinary::Op scalarOp,
    EFn blockFunctionName,
    value::ValueBlock* bitsetBlock,
    value::ValueBlock* block,
    std::pair<value::TypeTags, value::Value> scalar) {
    value::ViewOfValueAccessor bitsetBlockAccessor;
    value::ViewOfValueAccessor blockAccessor;
    value::ViewOfValueAccessor scalarAccessor;

    auto bitsetSlot = bindAccessor(&bitsetBlockAccessor);
    auto blockSlot = bindAccessor(&blockAccessor);
    auto scalarSlot = bindAccessor(&scalarAccessor);

    auto scalarBlockMathExpr = sbe::makeE<sbe::EFunction>(blockFunctionName,
                                                          sbe::makeEs(makeE<EVariable>(bitsetSlot),
                                                                      makeE<EVariable>(scalarSlot),
                                                                      makeE<EVariable>(blockSlot)));

    auto blockScalarMathExpr =
        sbe::makeE<sbe::EFunction>(blockFunctionName,
                                   sbe::makeEs(makeE<EVariable>(bitsetSlot),
                                               makeE<EVariable>(blockSlot),
                                               makeE<EVariable>(scalarSlot)));

    auto scalarBlockCompiledExpr = compileExpression(*scalarBlockMathExpr);
    auto blockScalarCompiledExpr = compileExpression(*blockScalarMathExpr);

    if (bitsetBlock) {
        bitsetBlockAccessor.reset(sbe::value::TypeTags::valueBlock,
                                  value::bitcastFrom<value::ValueBlock*>(bitsetBlock));
    } else {
        bitsetBlockAccessor.reset(sbe::value::TypeTags::Nothing, 0);
    }
    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(block));
    scalarAccessor.reset(scalar.first, scalar.second);


    // run the block operations
    value::TagValueOwned scalarBlock =
        value::TagValueOwned::fromRaw(runCompiledExpression(scalarBlockCompiledExpr.get()));
    auto* resScalarBlock = value::bitcastTo<value::ValueBlock*>(scalarBlock.value());
    auto resScalarBlockExtractedValues = resScalarBlock->extract();

    value::TagValueOwned blockScalar =
        value::TagValueOwned::fromRaw(runCompiledExpression(blockScalarCompiledExpr.get()));
    auto* resBlockScalar = value::bitcastTo<value::ValueBlock*>(blockScalar.value());
    auto resBlockScalarExtractedValues = resBlockScalar->extract();

    ASSERT_EQ(scalarBlock.tag(), value::TypeTags::valueBlock);
    ASSERT_EQ(blockScalar.tag(), value::TypeTags::valueBlock);

    if (block->as<value::MonoBlock>()) {
        ASSERT_TRUE(resScalarBlock->as<value::MonoBlock>());
        ASSERT_TRUE(resBlockScalar->as<value::MonoBlock>());
    }

    // verify the results against the scalar operation
    auto extractedValues = block->extract();
    auto resNum = extractedValues.count();

    ASSERT_EQ(resScalarBlockExtractedValues.count(), resNum);
    ASSERT_EQ(resBlockScalarExtractedValues.count(), resNum);

    value::ViewOfValueAccessor leftScalarAccessor;
    value::ViewOfValueAccessor rightScalarAccessor;

    auto leftScalarSlot = bindAccessor(&leftScalarAccessor);
    auto rightScalarSlot = bindAccessor(&rightScalarAccessor);

    auto scalarMathExpr = sbe::makeE<sbe::EPrimBinary>(
        scalarOp, makeE<EVariable>(leftScalarSlot), makeE<EVariable>(rightScalarSlot));

    auto scalarCompiledExpr = compileExpression(*scalarMathExpr);

    if (bitsetBlock) {
        auto bitsetExtractedValues = bitsetBlock->extract();
        for (size_t i = 0; i < resNum; ++i) {
            if (bitsetExtractedValues.tags()[i] != value::TypeTags::Boolean ||
                !value::bitcastTo<bool>(bitsetExtractedValues.vals()[i])) {
                // skip
                continue;
            }

            // scalar - block
            leftScalarAccessor.reset(scalar.first, scalar.second);
            rightScalarAccessor.reset(extractedValues.tags()[i], extractedValues.vals()[i]);
            auto [scalarSBTag, scalarSBVal] = runCompiledExpression(scalarCompiledExpr.get());

            ASSERT_EQ(scalarSBTag, resScalarBlockExtractedValues.tags()[i]);
            ASSERT_EQ(scalarSBVal, resScalarBlockExtractedValues.vals()[i]);

            // block - scalar
            leftScalarAccessor.reset(extractedValues.tags()[i], extractedValues.vals()[i]);
            rightScalarAccessor.reset(scalar.first, scalar.second);
            auto [scalarBSTag, scalarBSVal] = runCompiledExpression(scalarCompiledExpr.get());

            ASSERT_EQ(scalarBSTag, resBlockScalarExtractedValues.tags()[i]);
            ASSERT_EQ(scalarBSVal, resBlockScalarExtractedValues.vals()[i]);
        }
    } else {
        for (size_t i = 0; i < resNum; ++i) {
            // scalar - block
            leftScalarAccessor.reset(scalar.first, scalar.second);
            rightScalarAccessor.reset(extractedValues.tags()[i], extractedValues.vals()[i]);
            auto [scalarSBTag, scalarSBVal] = runCompiledExpression(scalarCompiledExpr.get());

            ASSERT_EQ(scalarSBTag, resScalarBlockExtractedValues.tags()[i]);
            ASSERT_EQ(scalarSBVal, resScalarBlockExtractedValues.vals()[i]);

            // block - scalar
            leftScalarAccessor.reset(extractedValues.tags()[i], extractedValues.vals()[i]);
            rightScalarAccessor.reset(scalar.first, scalar.second);
            auto [scalarBSTag, scalarBSVal] = runCompiledExpression(scalarCompiledExpr.get());

            ASSERT_EQ(scalarBSTag, resBlockScalarExtractedValues.tags()[i]);
            ASSERT_EQ(scalarBSVal, resBlockScalarExtractedValues.vals()[i]);
        }
    }
}  // SBEBlockExpressionTest::testBlockScalarArithmeticOp

void SBEBlockExpressionTest::testBlockSum(sbe::value::OwnedValueAccessor& aggAccessor,
                                          std::vector<TypedValue> blockData,
                                          std::vector<bool> bitsetData,
                                          TypedValue expectedResult) {
    ASSERT_EQ(blockData.size(), bitsetData.size());
    value::TagValueOwned expectedResultOwned = value::TagValueOwned::fromRaw(expectedResult);

    value::ViewOfValueAccessor blockAccessor;
    value::ViewOfValueAccessor bitsetAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);
    auto bitsetSlot = bindAccessor(&bitsetAccessor);

    value::HeterogeneousBlock block;
    for (auto&& p : blockData) {
        block.push_back(p);
    }
    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));

    auto bitset = makeHeterogeneousBoolBlock(bitsetData);
    bitsetAccessor.reset(sbe::value::TypeTags::valueBlock,
                         value::bitcastFrom<value::ValueBlock*>(bitset.get()));

    EFn blockAggFuncName = (expectedResult.first == sbe::value::TypeTags::Array)
        ? EFn::kValueBlockAggDoubleDoubleSum
        : EFn::kValueBlockAggSum;
    auto compiledExpr = sbe::makeE<sbe::EFunction>(
        blockAggFuncName, sbe::makeEs(makeE<EVariable>(bitsetSlot), makeE<EVariable>(blockSlot)));

    auto compiledFinalExpr = compileAggExpression(*compiledExpr, &aggAccessor);

    value::TagValueOwned result =
        value::TagValueOwned::fromRaw(runCompiledExpression(compiledFinalExpr.get()));

    ASSERT_EQ(result.tag(), expectedResult.first);
    if (result.tag() != value::TypeTags::Nothing) {
        auto [compTag, compVal] = value::compareValue(
            result.tag(), result.value(), expectedResult.first, expectedResult.second);

        ASSERT_EQ(compTag, value::TypeTags::NumberInt32);
        ASSERT_EQ(value::bitcastTo<int32_t>(compVal), 0);
    }
}  // SBEBlockExpressionTest::testBlockSum

TEST_F(SBEBlockExpressionTest, ValueBlockAddHeterogeneousTest) {
    EFn fnName{EFn::kValueBlockAdd};
    value::HeterogeneousBlock leftBlock;
    value::HeterogeneousBlock rightBlock;

    // 1 : Integer + Integer -> Integer
    leftBlock.push_back(makeInt32(42));
    rightBlock.push_back(makeInt32(8));
    // 2 : Double + integer -> Double
    leftBlock.push_back(makeDouble(42.5));
    rightBlock.push_back(makeInt32(123));
    // 3 : Overflow -> Promote to int64_t
    leftBlock.push_back(makeInt32(43));
    rightBlock.push_back(makeInt32(std::numeric_limits<int32_t>::max()));
    // 4 : Nothing + Number -> Nothing
    leftBlock.push_back(makeNothing());
    rightBlock.push_back(makeInt64(std::numeric_limits<int64_t>::max()));
    // 5 : String + Number -> Nothing
    leftBlock.push_back(value::makeNewString("45"sv));
    rightBlock.push_back(makeDouble(12.5));
    // 6 : Overflow -> Double
    leftBlock.push_back(makeInt64(std::numeric_limits<int64_t>::max()));
    rightBlock.push_back(makeInt64(10));
    // 7 : Date + Number -> Date
    leftBlock.push_back(
        value::TypeTags::Date,
        value::bitcastFrom<int64_t>(TimeZoneDatabase::utcZone()
                                        .createFromDateParts(2023, 10, 20, 12, 30, 0, 0)
                                        .toMillisSinceEpoch()));
    rightBlock.push_back(makeInt32(std::numeric_limits<int32_t>::max()));

    {
        auto bitsetBlock = makeBoolBlock({true, true, true, true, true, true, true});

        testBlockBlockArithmeticOp(
            EPrimBinary::add, fnName, bitsetBlock.get(), &leftBlock, &rightBlock);
    }

    {
        auto bitsetBlock = makeBoolBlock({true, true, false, true, false, true, true});

        testBlockBlockArithmeticOp(
            EPrimBinary::add, fnName, bitsetBlock.get(), &leftBlock, &rightBlock);
    }

    {
        testBlockBlockArithmeticOp(EPrimBinary::add, fnName, nullptr, &leftBlock, &rightBlock);
    }
}

TEST_F(SBEBlockExpressionTest, ValueBlockAddMonoBlockTest) {
    EFn fnName{EFn::kValueBlockAdd};

    value::Int32Block block;
    block.push_back(1);
    block.push_back(2);
    block.push_back(3);
    block.push_back(4);
    block.push_back(5);
    block.push_back(6);
    block.push_back(7);

    value::MonoBlock monoBlock1(7, value::TypeTags::NumberInt32, value::bitcastFrom<int>(100));
    value::MonoBlock monoBlock2(
        7, value::TypeTags::NumberDouble, value::bitcastFrom<double>(98.67));

    {
        auto bitsetBlock = makeBoolBlock({true, true, true, true, true, true, true});

        testBlockBlockArithmeticOp(
            EPrimBinary::add, fnName, bitsetBlock.get(), &block, &monoBlock2);
        testBlockBlockArithmeticOp(
            EPrimBinary::add, fnName, bitsetBlock.get(), &monoBlock1, &block);
        testBlockBlockArithmeticOp(
            EPrimBinary::add, fnName, bitsetBlock.get(), &monoBlock1, &monoBlock2);
    }

    {
        auto bitsetBlock = makeBoolBlock({true, true, false, true, false, true, true});

        testBlockBlockArithmeticOp(
            EPrimBinary::add, fnName, bitsetBlock.get(), &block, &monoBlock2);
        testBlockBlockArithmeticOp(
            EPrimBinary::add, fnName, bitsetBlock.get(), &monoBlock1, &block);
        testBlockBlockArithmeticOp(
            EPrimBinary::add, fnName, bitsetBlock.get(), &monoBlock1, &monoBlock2);
    }

    {
        testBlockBlockArithmeticOp(EPrimBinary::add, fnName, nullptr, &block, &monoBlock2);
        testBlockBlockArithmeticOp(EPrimBinary::add, fnName, nullptr, &monoBlock1, &block);
        testBlockBlockArithmeticOp(EPrimBinary::add, fnName, nullptr, &monoBlock1, &monoBlock2);
    }
}

TEST_F(SBEBlockExpressionTest, ValueBlockAddScalarTest) {
    EFn fnName{EFn::kValueBlockAdd};

    value::Int32Block block;
    block.push_back(1);
    block.push_back(2);
    block.push_back(3);
    block.push_back(4);
    block.push_back(5);
    block.push_back(6);
    block.push_back(7);

    {
        auto bitsetBlock = makeBoolBlock({true, true, true, true, true, true, true});

        testBlockScalarArithmeticOp(
            EPrimBinary::add, fnName, bitsetBlock.get(), &block, makeInt32(100));
    }

    {
        auto bitsetBlock = makeBoolBlock({true, true, false, true, false, true, true});

        testBlockScalarArithmeticOp(
            EPrimBinary::add, fnName, bitsetBlock.get(), &block, makeInt32(100));
    }

    {
        testBlockScalarArithmeticOp(EPrimBinary::add, fnName, nullptr, &block, makeInt32(100));
    }

    {
        value::MonoBlock monoBlock(7, value::TypeTags::NumberInt32, value::bitcastFrom<int>(100));

        testBlockScalarArithmeticOp(EPrimBinary::add, fnName, nullptr, &monoBlock, makeInt32(50));
    }
}

TEST_F(SBEBlockExpressionTest, ValueBlockSubHeterogeneousTest) {
    EFn fnName{EFn::kValueBlockSub};

    value::HeterogeneousBlock leftBlock;
    value::HeterogeneousBlock rightBlock;

    // 1 : Integer - Integer -> Integer (>0)
    leftBlock.push_back(makeInt32(42));
    rightBlock.push_back(makeInt32(8));
    // 2 : Double - integer -> Double (<0)
    leftBlock.push_back(makeDouble(42.5));
    rightBlock.push_back(makeInt32(123));
    // 3 : Underflow -> promote to int64
    leftBlock.push_back(makeInt32(std::numeric_limits<int32_t>::min()));
    rightBlock.push_back(makeInt32(std::numeric_limits<int32_t>::max()));
    // 4 : Nothing - Number -> Nothing
    leftBlock.push_back(makeNothing());
    rightBlock.push_back(makeInt64(std::numeric_limits<int64_t>::max()));
    // 5 : Number - Nothing -> Nothing
    leftBlock.push_back(makeInt64(std::numeric_limits<int64_t>::max()));
    rightBlock.push_back(makeNothing());
    // 6 : String - Number -> Nothing
    leftBlock.push_back(value::makeNewString("45"sv));
    rightBlock.push_back(makeDouble(12.5));
    // 7 : Number - String -> Nothing
    leftBlock.push_back(makeDouble(12.5));
    rightBlock.push_back(value::makeNewString("45"sv));
    // 8 : Underflow -> promote to Double
    leftBlock.push_back(makeInt64(std::numeric_limits<int64_t>::min()));
    rightBlock.push_back(makeInt64(std::numeric_limits<int64_t>::max()));
    // 9 : Date - Number -> Date
    leftBlock.push_back(
        value::TypeTags::Date,
        value::bitcastFrom<int64_t>(TimeZoneDatabase::utcZone()
                                        .createFromDateParts(2023, 10, 20, 12, 30, 0, 0)
                                        .toMillisSinceEpoch()));
    rightBlock.push_back(makeInt32(std::numeric_limits<int32_t>::min()));

    {
        auto bitsetBlock = makeBoolBlock({true, true, true, true, true, true, true, true, true});

        testBlockBlockArithmeticOp(
            EPrimBinary::sub, fnName, bitsetBlock.get(), &leftBlock, &rightBlock);
    }

    {
        auto bitsetBlock = makeBoolBlock({true, true, false, true, false, true, true, true, false});

        testBlockBlockArithmeticOp(
            EPrimBinary::sub, fnName, bitsetBlock.get(), &leftBlock, &rightBlock);
    }
    {
        testBlockBlockArithmeticOp(EPrimBinary::sub, fnName, nullptr, &leftBlock, &rightBlock);
    }
}

TEST_F(SBEBlockExpressionTest, ValueBlockSubMonoBlockTest) {
    EFn fnName{EFn::kValueBlockSub};

    value::Int32Block block;
    block.push_back(1);
    block.push_back(2);
    block.push_back(3);
    block.push_back(4);
    block.push_back(5);
    block.push_back(6);
    block.push_back(7);

    value::MonoBlock monoBlock1(7, value::TypeTags::NumberInt32, value::bitcastFrom<int>(100));
    value::MonoBlock monoBlock2(
        7, value::TypeTags::NumberDouble, value::bitcastFrom<double>(98.67));

    {
        auto bitsetBlock = makeBoolBlock({true, true, true, true, true, true, true});

        testBlockBlockArithmeticOp(
            EPrimBinary::sub, fnName, bitsetBlock.get(), &block, &monoBlock2);
        testBlockBlockArithmeticOp(
            EPrimBinary::sub, fnName, bitsetBlock.get(), &monoBlock1, &block);
        testBlockBlockArithmeticOp(
            EPrimBinary::sub, fnName, bitsetBlock.get(), &monoBlock1, &monoBlock2);
    }

    {
        auto bitsetBlock = makeBoolBlock({true, true, false, true, false, true, true});

        testBlockBlockArithmeticOp(
            EPrimBinary::sub, fnName, bitsetBlock.get(), &block, &monoBlock2);
        testBlockBlockArithmeticOp(
            EPrimBinary::sub, fnName, bitsetBlock.get(), &monoBlock1, &block);
        testBlockBlockArithmeticOp(
            EPrimBinary::sub, fnName, bitsetBlock.get(), &monoBlock1, &monoBlock2);
    }

    {
        testBlockBlockArithmeticOp(EPrimBinary::sub, fnName, nullptr, &block, &monoBlock2);
        testBlockBlockArithmeticOp(EPrimBinary::sub, fnName, nullptr, &monoBlock1, &block);
        testBlockBlockArithmeticOp(EPrimBinary::sub, fnName, nullptr, &monoBlock1, &monoBlock2);
    }
}

TEST_F(SBEBlockExpressionTest, ValueBlockSubScalarTest) {
    EFn fnName{EFn::kValueBlockSub};

    value::Int32Block block;
    block.push_back(1);
    block.push_back(2);
    block.push_back(3);
    block.push_back(4);
    block.push_back(5);
    block.push_back(6);
    block.push_back(7);

    {
        auto bitsetBlock = makeBoolBlock({true, true, true, true, true, true, true});

        testBlockScalarArithmeticOp(
            EPrimBinary::sub, fnName, bitsetBlock.get(), &block, makeInt32(100));
    }

    {
        auto bitsetBlock = makeBoolBlock({true, true, false, true, false, true, true});

        testBlockScalarArithmeticOp(
            EPrimBinary::sub, fnName, bitsetBlock.get(), &block, makeInt32(100));
    }

    {
        testBlockScalarArithmeticOp(EPrimBinary::sub, fnName, nullptr, &block, makeInt32(100));
    }

    {
        value::MonoBlock monoBlock(7, value::TypeTags::NumberInt32, value::bitcastFrom<int>(100));

        testBlockScalarArithmeticOp(EPrimBinary::sub, fnName, nullptr, &monoBlock, makeInt32(50));
    }
}

TEST_F(SBEBlockExpressionTest, ValueBlockMultHeterogeneousTest) {
    EFn fnName{EFn::kValueBlockMult};

    value::HeterogeneousBlock leftBlock;
    value::HeterogeneousBlock rightBlock;

    // 1 : Integer * Integer -> Integer
    leftBlock.push_back(makeInt32(42));
    rightBlock.push_back(makeInt32(8));
    // 2 : Double * integer -> Double
    leftBlock.push_back(makeDouble(42.5));
    rightBlock.push_back(makeInt32(123));
    // 3 : Overflow -> Promote to int64_t
    leftBlock.push_back(makeInt32(43));
    rightBlock.push_back(makeInt32(std::numeric_limits<int32_t>::max()));
    // 4 : Nothing * Number -> Nothing
    leftBlock.push_back(makeNothing());
    rightBlock.push_back(makeInt64(std::numeric_limits<int64_t>::max()));
    // 5 : String * Number -> Nothing
    leftBlock.push_back(value::makeNewString("45"sv));
    rightBlock.push_back(makeDouble(12.5));
    // 6 : Overflow -> Double
    leftBlock.push_back(makeInt64(std::numeric_limits<int64_t>::max()));
    rightBlock.push_back(makeInt64(10));
    // 7 : Date * Number -> Date
    leftBlock.push_back(
        value::TypeTags::Date,
        value::bitcastFrom<int64_t>(TimeZoneDatabase::utcZone()
                                        .createFromDateParts(2023, 10, 20, 12, 30, 0, 0)
                                        .toMillisSinceEpoch()));
    rightBlock.push_back(makeInt32(5));

    {
        auto bitsetBlock = makeBoolBlock({true, true, true, true, true, true, true});

        testBlockBlockArithmeticOp(
            EPrimBinary::mul, fnName, bitsetBlock.get(), &leftBlock, &rightBlock);
    }

    {
        auto bitsetBlock = makeBoolBlock({true, true, false, true, false, true, true});

        testBlockBlockArithmeticOp(
            EPrimBinary::mul, fnName, bitsetBlock.get(), &leftBlock, &rightBlock);
    }

    {
        testBlockBlockArithmeticOp(EPrimBinary::mul, fnName, nullptr, &leftBlock, &rightBlock);
    }
}

TEST_F(SBEBlockExpressionTest, ValueBlockMultMonoBlockTest) {
    EFn fnName{EFn::kValueBlockMult};

    value::Int32Block block;
    block.push_back(1);
    block.push_back(2);
    block.push_back(3);
    block.push_back(4);
    block.push_back(5);
    block.push_back(6);
    block.push_back(7);

    value::MonoBlock monoBlock1(7, value::TypeTags::NumberInt32, value::bitcastFrom<int>(100));
    value::MonoBlock monoBlock2(
        7, value::TypeTags::NumberDouble, value::bitcastFrom<double>(98.67));

    {
        auto bitsetBlock = makeBoolBlock({true, true, true, true, true, true, true});

        testBlockBlockArithmeticOp(
            EPrimBinary::mul, fnName, bitsetBlock.get(), &block, &monoBlock2);
        testBlockBlockArithmeticOp(
            EPrimBinary::mul, fnName, bitsetBlock.get(), &monoBlock1, &block);
        testBlockBlockArithmeticOp(
            EPrimBinary::mul, fnName, bitsetBlock.get(), &monoBlock1, &monoBlock2);
    }

    {
        auto bitsetBlock = makeBoolBlock({true, true, false, true, false, true, true});

        testBlockBlockArithmeticOp(
            EPrimBinary::mul, fnName, bitsetBlock.get(), &block, &monoBlock2);
        testBlockBlockArithmeticOp(
            EPrimBinary::mul, fnName, bitsetBlock.get(), &monoBlock1, &block);
        testBlockBlockArithmeticOp(
            EPrimBinary::mul, fnName, bitsetBlock.get(), &monoBlock1, &monoBlock2);
    }

    {
        testBlockBlockArithmeticOp(EPrimBinary::mul, fnName, nullptr, &block, &monoBlock2);
        testBlockBlockArithmeticOp(EPrimBinary::mul, fnName, nullptr, &monoBlock1, &block);
        testBlockBlockArithmeticOp(EPrimBinary::mul, fnName, nullptr, &monoBlock1, &monoBlock2);
    }
}

TEST_F(SBEBlockExpressionTest, ValueBlockMultScalarTest) {
    EFn fnName{EFn::kValueBlockMult};

    value::Int32Block block;
    block.push_back(1);
    block.push_back(2);
    block.push_back(3);
    block.push_back(4);
    block.push_back(5);
    block.push_back(6);
    block.push_back(7);

    {
        auto bitsetBlock = makeBoolBlock({true, true, true, true, true, true, true});

        testBlockScalarArithmeticOp(
            EPrimBinary::mul, fnName, bitsetBlock.get(), &block, makeInt32(100));
    }

    {
        auto bitsetBlock = makeBoolBlock({true, true, false, true, false, true, true});

        testBlockScalarArithmeticOp(
            EPrimBinary::mul, fnName, bitsetBlock.get(), &block, makeInt32(100));
    }

    {
        testBlockScalarArithmeticOp(EPrimBinary::mul, fnName, nullptr, &block, makeInt32(100));
    }

    {
        value::MonoBlock monoBlock(7, value::TypeTags::NumberInt32, value::bitcastFrom<int>(100));

        testBlockScalarArithmeticOp(EPrimBinary::mul, fnName, nullptr, &monoBlock, makeInt32(50));
    }
}

TEST_F(SBEBlockExpressionTest, ValueBlockDivHeterogeneousTest) {
    EFn fnName{EFn::kValueBlockDiv};

    value::HeterogeneousBlock leftBlock;
    value::HeterogeneousBlock rightBlock;

    // 1 : Integer / Integer -> Double
    leftBlock.push_back(makeInt32(32));
    rightBlock.push_back(makeInt32(8));
    // 2 : Double / Integer -> Double
    leftBlock.push_back(makeDouble(42.5));
    rightBlock.push_back(makeInt32(123));
    // 3 : Underflow -> promote to Double -1
    leftBlock.push_back(makeInt32(std::numeric_limits<int32_t>::min()));
    rightBlock.push_back(makeInt32(std::numeric_limits<int32_t>::max()));
    // 4 : Nothing / Number -> Nothing
    leftBlock.push_back(makeNothing());
    rightBlock.push_back(makeInt64(std::numeric_limits<int64_t>::max()));
    // 5 : Number / Nothing -> Nothing
    leftBlock.push_back(makeInt64(std::numeric_limits<int64_t>::max()));
    rightBlock.push_back(makeNothing());
    // 6 : String / Number -> Nothing
    leftBlock.push_back(value::makeNewString("45"sv));
    rightBlock.push_back(makeDouble(12.5));
    // 7 : Number / String -> Nothing
    leftBlock.push_back(makeDouble(12.5));
    rightBlock.push_back(value::makeNewString("45"sv));
    // 8 : Underflow -> promote to Double -1
    leftBlock.push_back(makeInt64(std::numeric_limits<int64_t>::min()));
    rightBlock.push_back(makeInt64(std::numeric_limits<int64_t>::max()));
    // 9 : Date / Number -> Nothing
    leftBlock.push_back(
        value::TypeTags::Date,
        value::bitcastFrom<int64_t>(TimeZoneDatabase::utcZone()
                                        .createFromDateParts(2023, 10, 20, 12, 30, 0, 0)
                                        .toMillisSinceEpoch()));
    rightBlock.push_back(makeInt32(2));

    {
        auto bitsetBlock = makeBoolBlock({true, true, true, true, true, true, true, true, true});

        testBlockBlockArithmeticOp(
            EPrimBinary::div, fnName, bitsetBlock.get(), &leftBlock, &rightBlock);
    }

    {
        auto bitsetBlock = makeBoolBlock({true, true, false, true, false, true, true, true, false});

        testBlockBlockArithmeticOp(
            EPrimBinary::div, fnName, bitsetBlock.get(), &leftBlock, &rightBlock);
    }

    {
        testBlockBlockArithmeticOp(EPrimBinary::div, fnName, nullptr, &leftBlock, &rightBlock);
    }
}

TEST_F(SBEBlockExpressionTest, ValueBlockDivMonoBlockTest) {
    EFn fnName{EFn::kValueBlockDiv};

    value::Int32Block block;
    block.push_back(100);
    block.push_back(200);
    block.push_back(300);
    block.push_back(400);
    block.push_back(500);
    block.push_back(600);
    block.push_back(700);
    block.push_back(0);

    value::MonoBlock monoBlock1(8, value::TypeTags::NumberInt32, value::bitcastFrom<int>(10));
    value::MonoBlock monoBlock2(8, value::TypeTags::NumberDouble, value::bitcastFrom<double>(9.67));

    {
        auto bitsetBlock = makeBoolBlock({true, true, true, true, true, true, true, true});

        testBlockBlockArithmeticOp(
            EPrimBinary::div, fnName, bitsetBlock.get(), &block, &monoBlock2);
        ASSERT_THROWS_CODE(testBlockBlockArithmeticOp(
                               EPrimBinary::div, fnName, bitsetBlock.get(), &monoBlock1, &block),
                           DBException,
                           4848401);  // division by zero
        testBlockBlockArithmeticOp(
            EPrimBinary::div, fnName, bitsetBlock.get(), &monoBlock1, &monoBlock2);
    }

    {
        auto bitsetBlock = makeBoolBlock({true, true, false, true, false, true, true, false});

        testBlockBlockArithmeticOp(
            EPrimBinary::div, fnName, bitsetBlock.get(), &block, &monoBlock2);
        testBlockBlockArithmeticOp(
            EPrimBinary::div, fnName, bitsetBlock.get(), &monoBlock1, &block);
        testBlockBlockArithmeticOp(
            EPrimBinary::div, fnName, bitsetBlock.get(), &monoBlock1, &monoBlock2);
    }

    {
        testBlockBlockArithmeticOp(EPrimBinary::div, fnName, nullptr, &block, &monoBlock2);
        ASSERT_THROWS_CODE(
            testBlockBlockArithmeticOp(EPrimBinary::div, fnName, nullptr, &monoBlock1, &block),
            DBException,
            4848401);  // division by zero
        testBlockBlockArithmeticOp(EPrimBinary::div, fnName, nullptr, &monoBlock1, &monoBlock2);
    }

    {
        value::HeterogeneousBlock bitsetBlock;
        bitsetBlock.push_back(makeBool(true));
        bitsetBlock.push_back(makeBool(true));
        bitsetBlock.push_back(makeInt32(100));
        bitsetBlock.push_back(makeNothing());
        bitsetBlock.push_back(makeBool(true));
        bitsetBlock.push_back(makeBool(false));
        bitsetBlock.push_back(makeBool(true));
        bitsetBlock.push_back(makeDouble(2.5));

        testBlockBlockArithmeticOp(EPrimBinary::div, fnName, &bitsetBlock, &block, &monoBlock2);
        testBlockBlockArithmeticOp(EPrimBinary::div, fnName, &bitsetBlock, &monoBlock1, &block);
        testBlockBlockArithmeticOp(
            EPrimBinary::div, fnName, &bitsetBlock, &monoBlock1, &monoBlock2);
    }
}

TEST_F(SBEBlockExpressionTest, ValueBlockDivScalarTest) {
    EFn fnName{EFn::kValueBlockDiv};

    value::Int32Block block;
    block.push_back(100);
    block.push_back(200);
    block.push_back(300);
    block.push_back(400);
    block.push_back(500);
    block.push_back(600);
    block.push_back(700);
    block.push_back(0);

    {
        auto bitsetBlock = makeBoolBlock({true, true, true, true, true, true, true, true});

        ASSERT_THROWS_CODE(testBlockScalarArithmeticOp(
                               EPrimBinary::div, fnName, bitsetBlock.get(), &block, makeInt32(100)),
                           DBException,
                           4848401);  // division by zero
    }

    {
        auto bitsetBlock = makeBoolBlock({true, true, false, true, false, true, true, false});

        testBlockScalarArithmeticOp(
            EPrimBinary::div, fnName, bitsetBlock.get(), &block, makeInt32(100));
    }

    {
        ASSERT_THROWS_CODE(
            testBlockScalarArithmeticOp(EPrimBinary::div, fnName, nullptr, &block, makeInt32(100)),
            DBException,
            4848401);  // division by zero
    }

    {
        value::HeterogeneousBlock bitsetBlock;
        bitsetBlock.push_back(makeBool(true));
        bitsetBlock.push_back(makeBool(true));
        bitsetBlock.push_back(makeInt32(100));
        bitsetBlock.push_back(makeNothing());
        bitsetBlock.push_back(makeBool(true));
        bitsetBlock.push_back(makeBool(false));
        bitsetBlock.push_back(makeBool(true));
        bitsetBlock.push_back(makeDouble(2.5));

        testBlockScalarArithmeticOp(EPrimBinary::div, fnName, &bitsetBlock, &block, makeInt32(100));
    }

    {
        value::MonoBlock monoBlock(8, value::TypeTags::NumberInt32, value::bitcastFrom<int>(100));

        testBlockScalarArithmeticOp(EPrimBinary::div, fnName, nullptr, &monoBlock, makeInt32(50));
    }
}


TEST_F(SBEBlockExpressionTest, BlockNewTest) {
    auto expr = makeE<sbe::EFunction>(EFn::kValueBlockNewFill,
                                      sbe::makeEs(makeC(makeBool(false)), makeC(makeInt32(7))));
    auto compiledExpr = compileExpression(*expr);

    auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    assertBlockOfBool(run.tag(), run.value(), {false, false, false, false, false, false, false});
}

TEST_F(SBEBlockExpressionTest, BlockSizeTest) {
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);

    auto block = makeHeterogeneousBoolBlock({true, false, true, false});
    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(block.get()));

    auto expr =
        makeE<sbe::EFunction>(EFn::kValueBlockSize, sbe::makeEs(makeE<EVariable>(blockSlot)));
    auto compiledExpr = compileExpression(*expr);

    auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    ASSERT_EQ(run.tag(), value::TypeTags::NumberInt32);
    ASSERT_EQ(value::bitcastTo<int32_t>(run.value()), 4);
}

TEST_F(SBEBlockExpressionTest, BitmapNoneTest) {
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);

    auto block1 = makeHeterogeneousBoolBlock({true, false, true, false});
    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(block1.get()));

    auto expr = makeE<sbe::EFunction>(
        EFn::kValueBlockNone, sbe::makeEs(makeE<EVariable>(blockSlot), makeC(makeBool(true))));
    auto compiledExpr = compileExpression(*expr);

    auto [runTag1, runVal1] = runCompiledExpression(compiledExpr.get());

    ASSERT_EQ(runTag1, value::TypeTags::Boolean);
    ASSERT_EQ(value::bitcastTo<bool>(runVal1), false);

    auto block2 = makeHeterogeneousBoolBlock({false, false, false, false});
    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(block2.get()));

    auto [runTag2, runVal2] = runCompiledExpression(compiledExpr.get());

    ASSERT_EQ(runTag2, value::TypeTags::Boolean);
    ASSERT_EQ(value::bitcastTo<bool>(runVal2), true);
}

TEST_F(SBEBlockExpressionTest, BlockLogicNotTest) {
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);

    auto block = makeHeterogeneousBoolBlock({true, false, true, false});
    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(block.get()));

    auto expr =
        makeE<sbe::EFunction>(EFn::kValueBlockLogicalNot, sbe::makeEs(makeE<EVariable>(blockSlot)));
    auto compiledExpr = compileExpression(*expr);

    auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    assertBlockOfBool(run.tag(), run.value(), {false, true, false, true});
}

TEST_F(SBEBlockExpressionTest, BlockCombineTest) {
    value::ViewOfValueAccessor blockAccessorLeft;
    value::ViewOfValueAccessor blockAccessorRight;
    value::ViewOfValueAccessor blockAccessorMask;
    auto blockLeftSlot = bindAccessor(&blockAccessorLeft);
    auto blockRightSlot = bindAccessor(&blockAccessorRight);
    auto blockMaskSlot = bindAccessor(&blockAccessorMask);

    value::HeterogeneousBlock leftBlock;
    leftBlock.push_back(makeInt32(1));
    leftBlock.push_back(makeInt32(2));
    leftBlock.push_back(makeInt32(3));
    leftBlock.push_back(makeNothing());
    leftBlock.push_back(makeInt32(5));
    blockAccessorLeft.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&leftBlock));

    value::HeterogeneousBlock rightBlock;
    rightBlock.push_back(value::makeNewString("This is item #1"sv));
    rightBlock.push_back(makeNothing());
    rightBlock.push_back(value::makeNewString("This is item #3"sv));
    rightBlock.push_back(value::makeNewString("This is item #4"sv));
    rightBlock.push_back(value::makeNewString("This is item #5"sv));
    blockAccessorRight.reset(sbe::value::TypeTags::valueBlock,
                             value::bitcastFrom<value::ValueBlock*>(&rightBlock));

    {
        auto block = makeHeterogeneousBoolBlock({true, false, true, false, true});
        blockAccessorMask.reset(sbe::value::TypeTags::valueBlock,
                                value::bitcastFrom<value::ValueBlock*>(block.get()));

        auto expr = makeE<sbe::EFunction>(EFn::kValueBlockCombine,
                                          sbe::makeEs(makeE<EVariable>(blockLeftSlot),
                                                      makeE<EVariable>(blockRightSlot),
                                                      makeE<EVariable>(blockMaskSlot)));
        auto compiledExpr = compileExpression(*expr);

        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));
        auto str = value::TagValueOwned::fromRaw(value::makeNewString("This is item #4"sv));

        assertBlockEq(run.tag(),
                      run.value(),
                      std::vector<std::pair<value::TypeTags, value::Value>>{
                          makeInt32(1),
                          makeNothing(),
                          makeInt32(3),
                          std::make_pair(str.tag(), str.value()),
                          makeInt32(5)});
    }

    {
        value::HeterogeneousBlock block;
        block.push_back(makeBool(true));
        block.push_back(makeBool(false));
        block.push_back(makeBool(true));
        block.push_back(makeBool(false));
        block.push_back(makeNothing());
        blockAccessorMask.reset(sbe::value::TypeTags::valueBlock,
                                value::bitcastFrom<value::ValueBlock*>(&block));

        auto expr = makeE<sbe::EFunction>(EFn::kValueBlockCombine,
                                          sbe::makeEs(makeE<EVariable>(blockLeftSlot),
                                                      makeE<EVariable>(blockRightSlot),
                                                      makeE<EVariable>(blockMaskSlot)));
        auto compiledExpr = compileExpression(*expr);

        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));
        auto str = value::TagValueOwned::fromRaw(value::makeNewString("This is item #4"sv));

        assertBlockEq(run.tag(),
                      run.value(),
                      std::vector<std::pair<value::TypeTags, value::Value>>{
                          makeInt32(1),
                          makeNothing(),
                          makeInt32(3),
                          std::make_pair(str.tag(), str.value()),
                          makeNothing()});
    }

    // Test optimised path in the cases of all-true and all-false bitmask
    {
        value::HeterogeneousBlock block;
        block.push_back(makeBool(true));
        block.push_back(makeBool(true));
        block.push_back(makeBool(true));
        block.push_back(makeBool(true));
        block.push_back(makeBool(true));
        blockAccessorMask.reset(sbe::value::TypeTags::valueBlock,
                                value::bitcastFrom<value::ValueBlock*>(&block));

        auto expr = makeE<sbe::EFunction>(EFn::kValueBlockCombine,
                                          sbe::makeEs(makeE<EVariable>(blockLeftSlot),
                                                      makeE<EVariable>(blockRightSlot),
                                                      makeE<EVariable>(blockMaskSlot)));
        auto compiledExpr = compileExpression(*expr);

        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        assertBlockEq(run.tag(),
                      run.value(),
                      std::vector<std::pair<value::TypeTags, value::Value>>{
                          makeInt32(1), makeInt32(2), makeInt32(3), makeNothing(), makeInt32(5)});
    }

    {
        value::HeterogeneousBlock block;
        block.push_back(makeBool(false));
        block.push_back(makeBool(false));
        block.push_back(makeBool(false));
        block.push_back(makeBool(false));
        block.push_back(makeBool(false));
        blockAccessorMask.reset(sbe::value::TypeTags::valueBlock,
                                value::bitcastFrom<value::ValueBlock*>(&block));

        auto expr = makeE<sbe::EFunction>(EFn::kValueBlockCombine,
                                          sbe::makeEs(makeE<EVariable>(blockLeftSlot),
                                                      makeE<EVariable>(blockRightSlot),
                                                      makeE<EVariable>(blockMaskSlot)));
        auto compiledExpr = compileExpression(*expr);

        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        auto str1 = value::makeNewString("This is item #1"sv);
        value::TagValueOwned str1Owned = value::TagValueOwned::fromRaw(str1);

        auto str3 = value::makeNewString("This is item #3"sv);
        value::TagValueOwned str3Owned = value::TagValueOwned::fromRaw(str3);

        auto str4 = value::makeNewString("This is item #4"sv);
        value::TagValueOwned str4Owned = value::TagValueOwned::fromRaw(str4);

        auto str5 = value::makeNewString("This is item #5"sv);
        value::TagValueOwned str5Owned = value::TagValueOwned::fromRaw(str5);

        assertBlockEq(run.tag(),
                      run.value(),
                      std::vector<std::pair<value::TypeTags, value::Value>>{
                          str1, makeNothing(), str3, str4, str5});
    }
}

TEST_F(SBEBlockExpressionTest, BlockIsMemberArrayTestNumeric) {
    value::ViewOfValueAccessor blockAccessor;

    auto blockSlot = bindAccessor(&blockAccessor);

    value::HeterogeneousBlock block;
    block.push_back(makeInt32(1));
    block.push_back(makeInt32(2));
    block.push_back(makeInt32(3));
    block.push_back(makeNothing());
    block.push_back(makeInt32(5));
    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));

    auto [arrayTag, arrayVal] = value::makeNewArray();
    auto array = value::getArrayView(arrayVal);
    array->push_back_raw(makeInt32(1));
    array->push_back_raw(makeInt32(5));
    array->push_back_raw(makeInt32(10));

    auto expr = makeE<sbe::EFunction>(
        EFn::kValueBlockIsMember,
        sbe::makeEs(makeE<EVariable>(blockSlot), makeE<EConstant>(arrayTag, arrayVal)));

    auto compiledExpr = compileExpression(*expr);

    auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    assertBlockOfBool(run.tag(), run.value(), {true, false, false, false, true});
}

TEST_F(SBEBlockExpressionTest, BlockIsMemberArrayTestString) {
    value::ViewOfValueAccessor blockAccessor;

    auto blockSlot = bindAccessor(&blockAccessor);

    value::HeterogeneousBlock block;
    block.push_back(value::makeBigString("teststring1"));
    block.push_back(value::makeBigString("teststring2"));
    block.push_back(value::makeBigString("teststring3"));
    block.push_back(makeNothing());
    block.push_back(value::makeBigString("teststring5"));
    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));

    auto [arrayTag, arrayVal] = value::makeNewArray();
    auto array = value::getArrayView(arrayVal);
    array->push_back_raw(value::makeBigString("teststring1"));
    array->push_back_raw(value::makeBigString("teststring5"));
    array->push_back_raw(value::makeBigString("teststring10"));

    auto expr = makeE<sbe::EFunction>(
        EFn::kValueBlockIsMember,
        sbe::makeEs(makeE<EVariable>(blockSlot), makeE<EConstant>(arrayTag, arrayVal)));

    auto compiledExpr = compileExpression(*expr);

    auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    assertBlockOfBool(run.tag(), run.value(), {true, false, false, false, true});
}

TEST_F(SBEBlockExpressionTest, BlockIsMemberOnNothingTest) {
    value::ViewOfValueAccessor blockAccessor;

    auto blockSlot = bindAccessor(&blockAccessor);

    value::HeterogeneousBlock block;
    block.push_back(makeInt32(1));
    block.push_back(makeInt32(2));
    block.push_back(makeInt32(3));
    block.push_back(makeNothing());
    block.push_back(makeInt32(5));
    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));

    auto expr = makeE<sbe::EFunction>(
        EFn::kValueBlockIsMember,
        sbe::makeEs(makeE<EVariable>(blockSlot), makeE<EConstant>(value::TypeTags::Nothing, 0)));

    auto compiledExpr = compileExpression(*expr);

    auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    assertBlockEq(run.tag(),
                  run.value(),
                  std::vector<std::pair<value::TypeTags, value::Value>>{
                      makeNothing(), makeNothing(), makeNothing(), makeNothing(), makeNothing()});
}

TEST_F(SBEBlockExpressionTest, BlockIsMemberWithInternalHashSet) {
    value::ViewOfValueAccessor blockAccessor;

    auto blockSlot = bindAccessor(&blockAccessor);

    value::HeterogeneousBlock block;
    block.push_back(makeInt32(1));
    block.push_back(makeInt32(2));
    block.push_back(makeInt32(3));
    block.push_back(makeNothing());
    block.push_back(makeInt32(5));
    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));

    auto [internalHashSetTag, internalHashSetVal] = value::makeNewInternalHashSet();
    auto internalHashSet = value::getInternalHashSetView(internalHashSetVal);
    internalHashSet->push_back_raw(makeInt32(1));
    internalHashSet->push_back_raw(makeInt32(5));
    internalHashSet->push_back_raw(makeInt32(10));

    auto expr = makeE<sbe::EFunction>(
        EFn::kValueBlockIsMember,
        sbe::makeEs(makeE<EVariable>(blockSlot),
                    makeE<EConstant>(internalHashSetTag, internalHashSetVal)));

    auto compiledExpr = compileExpression(*expr);

    auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    assertBlockOfBool(run.tag(), run.value(), {true, false, false, false, true});
}

TEST_F(SBEBlockExpressionTest, BlockIsMemberWithInList) {
    value::ViewOfValueAccessor blockAccessor;

    auto blockSlot = bindAccessor(&blockAccessor);

    value::HeterogeneousBlock block;
    block.push_back(makeInt32(1));
    block.push_back(makeInt32(2));
    block.push_back(makeInt32(3));
    block.push_back(makeNothing());
    block.push_back(makeInt32(5));
    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));

    auto inListData = std::make_shared<InListData>();
    ASSERT_OK(inListData->setElementsArray(BSON_ARRAY(1 << 5 << 10)));
    inListData->setShared();

    auto inList = std::make_unique<InList>(std::shared_ptr<const InListData>(inListData));

    auto inListConstant =
        makeE<EConstant>(value::TypeTags::inList, value::bitcastFrom<InList*>(inList.release()));

    auto expr =
        makeE<sbe::EFunction>(EFn::kValueBlockIsMember,
                              sbe::makeEs(makeE<EVariable>(blockSlot), std::move(inListConstant)));

    auto compiledExpr = compileExpression(*expr);

    auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    assertBlockOfBool(run.tag(), run.value(), {true, false, false, false, true});
}

TEST_F(SBEBlockExpressionTest, BlockCoerceToBool) {
    value::ViewOfValueAccessor blockAccessor;

    auto blockSlot = bindAccessor(&blockAccessor);

    value::HeterogeneousBlock block;
    block.push_back(value::makeNewString("teststring1"));
    block.push_back(value::makeNewString(""));
    block.push_back(makeInt32(-2));
    block.push_back(makeInt32(0));
    block.push_back(makeBool(false));
    block.push_back(makeBool(true));
    block.push_back(makeDouble(0.0));
    block.push_back(makeDouble(-0.0));
    block.push_back(makeDouble(10.0));
    block.push_back(makeNothing());
    block.push_back(makeNull());

    blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                        value::bitcastFrom<value::ValueBlock*>(&block));

    auto expr = makeE<sbe::EFunction>(EFn::kValueBlockCoerceToBool,
                                      sbe::makeEs(makeE<EVariable>(blockSlot)));

    auto compiledExpr = compileExpression(*expr);

    auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

    assertBlockEq(run.tag(),
                  run.value(),
                  std::vector<std::pair<value::TypeTags, value::Value>>{
                      makeBool(true),   // "teststring1"
                      makeBool(true),   // ""
                      makeBool(true),   // -2
                      makeBool(false),  // 0
                      makeBool(false),  // false
                      makeBool(true),   // true
                      makeBool(false),  // 0.0
                      makeBool(false),  // -0.0
                      makeBool(true),   // 10.0
                      makeNothing(),    // Nothing
                      makeBool(false),  // Null
                  });
}

TEST_F(SBEBlockExpressionTest, BlockRound) {
    value::ViewOfValueAccessor blockAccessor;
    value::ViewOfValueAccessor scalarAccessor;

    auto blockSlot = bindAccessor(&blockAccessor);
    auto scalarSlot = bindAccessor(&scalarAccessor);

    value::HeterogeneousBlock block;
    block.push_back(value::makeNewString("abcd"));
    block.push_back(makeInt32(-2));
    block.push_back(makeInt32(2));
    block.push_back(makeBool(false));
    block.push_back(makeDouble(0.0));
    block.push_back(makeDouble(-1234.987));
    block.push_back(makeDouble(1987.956));
    block.push_back(makeDouble(-1234.1234));
    block.push_back(makeDouble(1987.1234));
    block.push_back(makeDecimal("-1234.987"));
    block.push_back(makeDecimal("1987.956"));
    block.push_back(makeDecimal("1234.1234"));
    block.push_back(makeDecimal("-1987.1234"));
    block.push_back(makeNothing());
    block.push_back(makeNull());

    {
        auto expr = sbe::makeE<sbe::EFunction>(
            EFn::kValueBlockRound,
            sbe::makeEs(makeE<EVariable>(blockSlot), makeE<EVariable>(scalarSlot)));

        auto compiledExpr = compileExpression(*expr);

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        scalarAccessor.reset(value::TypeTags::NumberInt32, value::bitcastFrom<int>(2));

        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        auto expectedResults = std::vector<std::pair<value::TypeTags, value::Value>>{
            makeNothing(),  // string
            makeInt32(-2),
            makeInt32(2),
            makeNothing(),  // bool
            makeDouble(0.0),
            makeDouble(-1234.99),
            makeDouble(1987.96),
            makeDouble(-1234.12),
            makeDouble(1987.12),
            makeDecimal("-1234.99"),
            makeDecimal("1987.96"),
            makeDecimal("1234.12"),
            makeDecimal("-1987.12"),
            makeNothing(),  // Nothing
            makeNothing(),  // Null
        };

        assertBlockEq(run.tag(), run.value(), expectedResults);

        for (size_t i = 0; i < expectedResults.size(); ++i) {
            releaseValue(expectedResults[i].first, expectedResults[i].second);
        }
    }

    {
        auto expr = sbe::makeE<sbe::EFunction>(
            EFn::kValueBlockRound,
            sbe::makeEs(makeE<EVariable>(blockSlot), makeE<EVariable>(scalarSlot)));

        auto compiledExpr = compileExpression(*expr);

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        scalarAccessor.reset(value::TypeTags::NumberInt32, value::bitcastFrom<int>(-2));

        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        auto expectedResults = std::vector<std::pair<value::TypeTags, value::Value>>{
            makeNothing(),  // string
            makeInt32(0),
            makeInt32(0),
            makeNothing(),  // bool
            makeDouble(0.0),
            makeDouble(-1200),
            makeDouble(2000),
            makeDouble(-1200),
            makeDouble(2000),
            makeDecimal("-1200"),
            makeDecimal("2000"),
            makeDecimal("1200"),
            makeDecimal("-2000"),
            makeNothing(),  // Nothing
            makeNothing(),  // Null
        };

        assertBlockEq(run.tag(), run.value(), expectedResults);

        for (size_t i = 0; i < expectedResults.size(); ++i) {
            releaseValue(expectedResults[i].first, expectedResults[i].second);
        }
    }

    {
        auto expr = sbe::makeE<sbe::EFunction>(EFn::kValueBlockRound,
                                               sbe::makeEs(makeE<EVariable>(blockSlot)));

        auto compiledExpr = compileExpression(*expr);

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));

        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        auto expectedResults = std::vector<std::pair<value::TypeTags, value::Value>>{
            makeNothing(),  // string
            makeInt32(-2),
            makeInt32(2),
            makeNothing(),  // bool
            makeDouble(0.0),
            makeDouble(-1235),
            makeDouble(1988),
            makeDouble(-1234),
            makeDouble(1987),
            makeDecimal("-1235"),
            makeDecimal("1988"),
            makeDecimal("1234"),
            makeDecimal("-1987"),
            makeNothing(),  // Nothing
            makeNothing(),  // Null
        };

        assertBlockEq(run.tag(), run.value(), expectedResults);

        for (size_t i = 0; i < expectedResults.size(); ++i) {
            releaseValue(expectedResults[i].first, expectedResults[i].second);
        }
    }
}

TEST_F(SBEBlockExpressionTest, BlockTrunc) {
    value::ViewOfValueAccessor blockAccessor;
    value::ViewOfValueAccessor scalarAccessor;

    auto blockSlot = bindAccessor(&blockAccessor);
    auto scalarSlot = bindAccessor(&scalarAccessor);

    value::HeterogeneousBlock block;
    block.push_back(value::makeNewString("abcd"));
    block.push_back(makeInt32(-2));
    block.push_back(makeInt32(2));
    block.push_back(makeBool(false));
    block.push_back(makeDouble(0.0));
    block.push_back(makeDouble(-1234.987));
    block.push_back(makeDouble(1987.956));
    block.push_back(makeDouble(-1234.1234));
    block.push_back(makeDouble(1987.1234));
    block.push_back(makeDecimal("-1234.987"));
    block.push_back(makeDecimal("1987.956"));
    block.push_back(makeDecimal("1234.1234"));
    block.push_back(makeDecimal("-1987.1234"));
    block.push_back(makeNothing());
    block.push_back(makeNull());

    {
        auto expr = sbe::makeE<sbe::EFunction>(
            EFn::kValueBlockTrunc,
            sbe::makeEs(makeE<EVariable>(blockSlot), makeE<EVariable>(scalarSlot)));

        auto compiledExpr = compileExpression(*expr);

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        scalarAccessor.reset(value::TypeTags::NumberInt32, value::bitcastFrom<int>(2));

        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        auto expectedResults = std::vector<std::pair<value::TypeTags, value::Value>>{
            makeNothing(),  // string
            makeInt32(-2),
            makeInt32(2),
            makeNothing(),  // bool
            makeDouble(0.0),
            makeDouble(-1234.98),
            makeDouble(1987.95),
            makeDouble(-1234.12),
            makeDouble(1987.12),
            makeDecimal("-1234.98"),
            makeDecimal("1987.95"),
            makeDecimal("1234.12"),
            makeDecimal("-1987.12"),
            makeNothing(),  // Nothing
            makeNothing(),  // Null
        };

        assertBlockEq(run.tag(), run.value(), expectedResults);

        for (size_t i = 0; i < expectedResults.size(); ++i) {
            releaseValue(expectedResults[i].first, expectedResults[i].second);
        }
    }

    {
        auto expr = sbe::makeE<sbe::EFunction>(
            EFn::kValueBlockTrunc,
            sbe::makeEs(makeE<EVariable>(blockSlot), makeE<EVariable>(scalarSlot)));

        auto compiledExpr = compileExpression(*expr);

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        scalarAccessor.reset(value::TypeTags::NumberInt32, value::bitcastFrom<int>(-2));

        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        auto expectedResults = std::vector<std::pair<value::TypeTags, value::Value>>{
            makeNothing(),  // string
            makeInt32(0),
            makeInt32(0),
            makeNothing(),  // bool
            makeDouble(0.0),
            makeDouble(-1200),
            makeDouble(1900),
            makeDouble(-1200),
            makeDouble(1900),
            makeDecimal("-1200"),
            makeDecimal("1900"),
            makeDecimal("1200"),
            makeDecimal("-1900"),
            makeNothing(),  // Nothing
            makeNothing(),  // Null
        };

        assertBlockEq(run.tag(), run.value(), expectedResults);

        for (size_t i = 0; i < expectedResults.size(); ++i) {
            releaseValue(expectedResults[i].first, expectedResults[i].second);
        }
    }

    {
        auto expr = sbe::makeE<sbe::EFunction>(EFn::kValueBlockTrunc,
                                               sbe::makeEs(makeE<EVariable>(blockSlot)));

        auto compiledExpr = compileExpression(*expr);

        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        auto expectedResults = std::vector<std::pair<value::TypeTags, value::Value>>{
            makeNothing(),  // string
            makeInt32(-2),
            makeInt32(2),
            makeNothing(),  // bool
            makeDouble(0.0),
            makeDouble(-1234),
            makeDouble(1987),
            makeDouble(-1234),
            makeDouble(1987),
            makeDecimal("-1234"),
            makeDecimal("1987"),
            makeDecimal("1234"),
            makeDecimal("-1987"),
            makeNothing(),  // Nothing
            makeNothing(),  // Null
        };

        assertBlockEq(run.tag(), run.value(), expectedResults);

        for (size_t i = 0; i < expectedResults.size(); ++i) {
            releaseValue(expectedResults[i].first, expectedResults[i].second);
        }
    }
}

TEST_F(SBEBlockExpressionTest, BlockMod) {
    value::ViewOfValueAccessor blockAccessor;
    value::ViewOfValueAccessor scalarAccessor;

    auto blockSlot = bindAccessor(&blockAccessor);
    auto scalarSlot = bindAccessor(&scalarAccessor);

    value::HeterogeneousBlock block;
    block.push_back(value::makeNewString("abcd"));
    block.push_back(makeInt32(-2));
    block.push_back(makeInt32(2));
    block.push_back(makeBool(false));
    block.push_back(makeDouble(0.0));
    block.push_back(makeDouble(-1234.987));
    block.push_back(makeDouble(1987.956));
    block.push_back(makeDecimal("-1234.987"));
    block.push_back(makeDecimal("1987.956"));
    block.push_back(makeInt64(-54687));
    block.push_back(makeInt64(25166));
    block.push_back(makeNothing());
    block.push_back(makeNull());

    auto expr = sbe::makeE<sbe::EFunction>(
        EFn::kValueBlockMod,
        sbe::makeEs(makeE<EVariable>(blockSlot), makeE<EVariable>(scalarSlot)));

    auto compiledExpr = compileExpression(*expr);

    // mod is positive int32
    {
        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        scalarAccessor.reset(value::TypeTags::NumberInt32, value::bitcastFrom<int>(5));

        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        auto expectedResults = std::vector<std::pair<value::TypeTags, value::Value>>{
            makeNothing(),  // string
            makeInt32(-2),
            makeInt32(2),
            makeNothing(),  // bool
            makeDouble(0.0),
            makeDouble(fmod(
                numericCast<double>(value::TypeTags::NumberDouble,
                                    value::bitcastFrom<double>(-1234.987)),
                numericCast<double>(value::TypeTags::NumberInt32, value::bitcastFrom<int>(5)))),
            makeDouble(fmod(
                numericCast<double>(value::TypeTags::NumberDouble,
                                    value::bitcastFrom<double>(1987.956)),
                numericCast<double>(value::TypeTags::NumberInt32, value::bitcastFrom<int>(5)))),
            makeDecimal("-4.987"),
            makeDecimal("2.956"),
            makeInt64(-2),
            makeInt64(1),
            makeNothing(),  // Nothing
            makeNothing(),  // Null
        };

        assertBlockEq(run.tag(), run.value(), expectedResults);

        for (size_t i = 0; i < expectedResults.size(); ++i) {
            releaseValue(expectedResults[i].first, expectedResults[i].second);
        }
    }

    // mod is negative int32
    {
        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        scalarAccessor.reset(value::TypeTags::NumberInt32, value::bitcastFrom<int>(-5));

        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        auto expectedResults = std::vector<std::pair<value::TypeTags, value::Value>>{
            makeNothing(),  // string
            makeInt32(-2),
            makeInt32(2),
            makeNothing(),  // bool
            makeDouble(0.0),
            makeDouble(fmod(
                numericCast<double>(value::TypeTags::NumberDouble,
                                    value::bitcastFrom<double>(-1234.987)),
                numericCast<double>(value::TypeTags::NumberInt32, value::bitcastFrom<int>(-5)))),
            makeDouble(fmod(
                numericCast<double>(value::TypeTags::NumberDouble,
                                    value::bitcastFrom<double>(1987.956)),
                numericCast<double>(value::TypeTags::NumberInt32, value::bitcastFrom<int>(-5)))),
            makeDecimal("-4.987"),
            makeDecimal("2.956"),
            makeInt64(-2),
            makeInt64(1),
            makeNothing(),  // Nothing
            makeNothing(),  // Null
        };

        assertBlockEq(run.tag(), run.value(), expectedResults);

        for (size_t i = 0; i < expectedResults.size(); ++i) {
            releaseValue(expectedResults[i].first, expectedResults[i].second);
        }
    }

    // mod is positive double
    {
        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        scalarAccessor.reset(value::TypeTags::NumberDouble, value::bitcastFrom<double>(1.2));

        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        auto expectedResults = std::vector<std::pair<value::TypeTags, value::Value>>{
            makeNothing(),  // string
            makeDouble(
                fmod(numericCast<double>(value::TypeTags::NumberInt32, value::bitcastFrom<int>(-2)),
                     numericCast<double>(value::TypeTags::NumberDouble,
                                         value::bitcastFrom<double>(1.2)))),
            makeDouble(
                fmod(numericCast<double>(value::TypeTags::NumberInt32, value::bitcastFrom<int>(2)),
                     numericCast<double>(value::TypeTags::NumberDouble,
                                         value::bitcastFrom<double>(1.2)))),
            makeNothing(),  // bool
            makeDouble(0.0),
            makeDouble(fmod(numericCast<double>(value::TypeTags::NumberDouble,
                                                value::bitcastFrom<double>(-1234.987)),
                            numericCast<double>(value::TypeTags::NumberDouble,
                                                value::bitcastFrom<double>(1.2)))),
            makeDouble(fmod(numericCast<double>(value::TypeTags::NumberDouble,
                                                value::bitcastFrom<double>(1987.956)),
                            numericCast<double>(value::TypeTags::NumberDouble,
                                                value::bitcastFrom<double>(1.2)))),
            makeDecimal("-0.187"),
            makeDecimal("0.756"),
            makeDouble(fmod(
                numericCast<double>(value::TypeTags::NumberInt64, value::bitcastFrom<int>(-54687)),
                numericCast<double>(value::TypeTags::NumberDouble,
                                    value::bitcastFrom<double>(1.2)))),
            makeDouble(fmod(
                numericCast<double>(value::TypeTags::NumberInt64, value::bitcastFrom<int>(25166)),
                numericCast<double>(value::TypeTags::NumberDouble,
                                    value::bitcastFrom<double>(1.2)))),
            makeNothing(),  // Nothing
            makeNothing(),  // Null
        };

        for (size_t i = 0; i < expectedResults.size(); ++i) {
            releaseValue(expectedResults[i].first, expectedResults[i].second);
        }
    }

    // mod is negative double
    {
        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        scalarAccessor.reset(value::TypeTags::NumberDouble, value::bitcastFrom<double>(-1.2));

        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        auto expectedResults = std::vector<std::pair<value::TypeTags, value::Value>>{
            makeNothing(),  // string
            makeDouble(
                fmod(numericCast<double>(value::TypeTags::NumberInt32, value::bitcastFrom<int>(-2)),
                     numericCast<double>(value::TypeTags::NumberDouble,
                                         value::bitcastFrom<double>(-1.2)))),
            makeDouble(
                fmod(numericCast<double>(value::TypeTags::NumberInt32, value::bitcastFrom<int>(2)),
                     numericCast<double>(value::TypeTags::NumberDouble,
                                         value::bitcastFrom<double>(-1.2)))),
            makeNothing(),  // bool
            makeDouble(0.0),
            makeDouble(fmod(numericCast<double>(value::TypeTags::NumberDouble,
                                                value::bitcastFrom<double>(-1234.987)),
                            numericCast<double>(value::TypeTags::NumberDouble,
                                                value::bitcastFrom<double>(-1.2)))),
            makeDouble(fmod(numericCast<double>(value::TypeTags::NumberDouble,
                                                value::bitcastFrom<double>(1987.956)),
                            numericCast<double>(value::TypeTags::NumberDouble,
                                                value::bitcastFrom<double>(-1.2)))),
            makeDecimal("-0.187"),
            makeDecimal("0.756"),
            makeDouble(fmod(
                numericCast<double>(value::TypeTags::NumberInt64, value::bitcastFrom<int>(-54687)),
                numericCast<double>(value::TypeTags::NumberDouble,
                                    value::bitcastFrom<double>(-1.2)))),
            makeDouble(fmod(
                numericCast<double>(value::TypeTags::NumberInt64, value::bitcastFrom<int>(25166)),
                numericCast<double>(value::TypeTags::NumberDouble,
                                    value::bitcastFrom<double>(-1.2)))),
            makeNothing(),  // Nothing
            makeNothing(),  // Null
        };

        assertBlockEq(run.tag(), run.value(), expectedResults);

        for (size_t i = 0; i < expectedResults.size(); ++i) {
            releaseValue(expectedResults[i].first, expectedResults[i].second);
        }
    }

    // mod is positive decimal
    {
        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        auto dec = value::TagValueOwned::fromRaw(makeDecimal("8.56"));
        scalarAccessor.reset(dec.tag(), dec.value());

        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        auto expectedResults = std::vector<std::pair<value::TypeTags, value::Value>>{
            makeNothing(),  // string
            makeDecimal("-2.00"),
            makeDecimal("2.00"),
            makeNothing(),  // bool
            makeDecimal("0.00"),
            makeDecimal("-2.347"),
            makeDecimal("2.036"),
            makeDecimal("-2.347"),
            makeDecimal("2.036"),
            makeDecimal("-5.72"),
            makeDecimal("8.16"),
            makeNothing(),  // Nothing
            makeNothing(),  // Null
        };

        assertBlockEq(run.tag(), run.value(), expectedResults);

        for (size_t i = 0; i < expectedResults.size(); ++i) {
            releaseValue(expectedResults[i].first, expectedResults[i].second);
        }
    }

    // mod is negative decimal
    {
        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        auto dec = value::TagValueOwned::fromRaw(makeDecimal("-8.56"));
        scalarAccessor.reset(dec.tag(), dec.value());

        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        auto expectedResults = std::vector<std::pair<value::TypeTags, value::Value>>{
            makeNothing(),  // string
            makeDecimal("-2.00"),
            makeDecimal("2.00"),
            makeNothing(),  // bool
            makeDecimal("0.00"),
            makeDecimal("-2.347"),
            makeDecimal("2.036"),
            makeDecimal("-2.347"),
            makeDecimal("2.036"),
            makeDecimal("-5.72"),
            makeDecimal("8.16"),
            makeNothing(),  // Nothing
            makeNothing(),  // Null
        };

        assertBlockEq(run.tag(), run.value(), expectedResults);

        for (size_t i = 0; i < expectedResults.size(); ++i) {
            releaseValue(expectedResults[i].first, expectedResults[i].second);
        }
    }

    // mod is string
    {
        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        auto md = value::TagValueOwned::fromRaw(value::makeSmallString("abc"sv));
        scalarAccessor.reset(md.tag(), md.value());

        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        auto expectedResults =
            std::vector<std::pair<value::TypeTags, value::Value>>(13, makeNothing());

        assertBlockEq(run.tag(), run.value(), expectedResults);

        for (size_t i = 0; i < expectedResults.size(); ++i) {
            releaseValue(expectedResults[i].first, expectedResults[i].second);
        }
    }

    {
        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        scalarAccessor.reset(value::TypeTags::NumberInt32, value::bitcastFrom<int>(0));

        ASSERT_THROWS_CODE(runCompiledExpression(compiledExpr.get()),
                           DBException,
                           4848403);  // mod with zero
    }

    {
        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        scalarAccessor.reset(value::TypeTags::NumberInt64, value::bitcastFrom<int>(0));

        ASSERT_THROWS_CODE(runCompiledExpression(compiledExpr.get()),
                           DBException,
                           4848403);  // mod with zero
    }

    {
        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        scalarAccessor.reset(value::TypeTags::NumberDouble, value::bitcastFrom<double>(0));

        ASSERT_THROWS_CODE(runCompiledExpression(compiledExpr.get()),
                           DBException,
                           4848403);  // mod with zero
    }

    {
        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        auto md = value::TagValueOwned::fromRaw(makeDecimal("0"));
        scalarAccessor.reset(md.tag(), md.value());

        ASSERT_THROWS_CODE(runCompiledExpression(compiledExpr.get()),
                           DBException,
                           4848403);  // mod with zero
    }
}

TEST_F(SBEBlockExpressionTest, BlockDateAdd) {
    value::ViewOfValueAccessor blockAccessor;
    value::ViewOfValueAccessor bitsetAccessor;

    auto blockSlot = bindAccessor(&blockAccessor);
    auto bitsetSlot = bindAccessor(&bitsetAccessor);

    auto block = makeTestHomogeneousBlock<value::DateBlock, int64_t>();

    auto tzdb = std::make_unique<TimeZoneDatabase>();

    auto expr = sbe::makeE<sbe::EFunction>(
        EFn::kValueBlockDateAdd,
        sbe::makeEs(makeE<EVariable>(bitsetSlot),
                    makeE<EVariable>(blockSlot),
                    makeE<EConstant>(value::TypeTags::timeZoneDB,
                                     value::bitcastFrom<TimeZoneDatabase*>(tzdb.get())),
                    makeE<EConstant>("millisecond"sv),
                    makeE<EConstant>(value::TypeTags::NumberInt64, value::bitcastFrom<int>(1)),
                    makeE<EConstant>("UTC"sv)));

    auto compiledExpr = compileExpression(*expr);

    {
        // empty bitset
        bitsetAccessor.reset(value::TypeTags::Nothing, 0);
        blockAccessor.reset(value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(block.get()));

        ASSERT_THROWS_CODE(
            runCompiledExpression(compiledExpr.get()), DBException, ErrorCodes::DurationOverflow);
    }
    {
        // bitset masking the value that would overflow
        auto bitset = makeHeterogeneousBoolBlock({true, true, true, true, false, true});
        bitsetAccessor.reset(value::TypeTags::valueBlock,
                             value::bitcastFrom<value::ValueBlock*>(bitset.get()));
        blockAccessor.reset(value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(block.get()));

        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        auto expectedResults = std::vector<std::pair<value::TypeTags, value::Value>>{
            {value::TypeTags::Date, value::bitcastFrom<int64_t>(0)},
            {value::TypeTags::Date, value::bitcastFrom<int64_t>(1)},
            {value::TypeTags::Date, value::bitcastFrom<int64_t>(2)},
            {value::TypeTags::Date,
             value::bitcastFrom<int64_t>(std::numeric_limits<int64_t>::min() + 1)},
            makeNothing(),
            makeNothing(),
        };

        assertBlockEq(run.tag(), run.value(), expectedResults);
    }
}

TEST_F(SBEBlockExpressionTest, BlockNumConvert) {
    value::ViewOfValueAccessor blockAccessor;
    value::ViewOfValueAccessor scalarAccessor;

    auto blockSlot = bindAccessor(&blockAccessor);
    auto scalarSlot = bindAccessor(&scalarAccessor);

    value::HeterogeneousBlock block;
    block.push_back(value::makeNewString("abcd"));
    block.push_back(makeInt32(-2));
    block.push_back(makeInt32(2));
    block.push_back(makeBool(false));
    block.push_back(makeDouble(0.0));
    block.push_back(makeDouble(-1234.987));
    block.push_back(makeDouble(1987.956));
    block.push_back(makeDecimal("-1234.987"));
    block.push_back(makeDecimal("1987.956"));
    block.push_back(makeInt64(-54687));
    block.push_back(makeInt64(25166));
    block.push_back(makeNothing());
    block.push_back(makeNull());

    auto expr = sbe::makeE<sbe::EFunction>(
        EFn::kValueBlockConvert,
        sbe::makeEs(makeE<EVariable>(blockSlot), makeE<EVariable>(scalarSlot)));

    auto compiledExpr = compileExpression(*expr);

    // convert to int32
    {
        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        scalarAccessor.reset(
            value::TypeTags::NumberInt32,
            value::bitcastFrom<int32_t>(static_cast<int32_t>(value::TypeTags::NumberInt32)));

        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        auto expectedResults = std::vector<std::pair<value::TypeTags, value::Value>>{
            makeNothing(),  // string
            makeInt32(-2),
            makeInt32(2),
            makeNothing(),  // bool
            makeInt32(0),
            makeNothing(),
            makeNothing(),
            makeNothing(),
            makeNothing(),
            makeInt32(-54687),
            makeInt32(25166),
            makeNothing(),  // Nothing
            makeNothing(),  // Null
        };

        assertBlockEq(run.tag(), run.value(), expectedResults);

        for (size_t i = 0; i < expectedResults.size(); ++i) {
            releaseValue(expectedResults[i].first, expectedResults[i].second);
        }
    }

    // convert to int64
    {
        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        scalarAccessor.reset(
            value::TypeTags::NumberInt32,
            value::bitcastFrom<int32_t>(static_cast<int32_t>(value::TypeTags::NumberInt64)));

        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        auto expectedResults = std::vector<std::pair<value::TypeTags, value::Value>>{
            makeNothing(),  // string
            makeInt64(-2),
            makeInt64(2),
            makeNothing(),  // bool
            makeInt64(0),
            makeNothing(),
            makeNothing(),
            makeNothing(),
            makeNothing(),
            makeInt64(-54687),
            makeInt64(25166),
            makeNothing(),  // Nothing
            makeNothing(),  // Null
        };

        assertBlockEq(run.tag(), run.value(), expectedResults);

        for (size_t i = 0; i < expectedResults.size(); ++i) {
            releaseValue(expectedResults[i].first, expectedResults[i].second);
        }
    }

    // convert to double
    {
        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        scalarAccessor.reset(
            value::TypeTags::NumberInt32,
            value::bitcastFrom<int32_t>(static_cast<int32_t>(value::TypeTags::NumberDouble)));

        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        auto expectedResults = std::vector<std::pair<value::TypeTags, value::Value>>{
            makeNothing(),  // string
            makeDouble(-2.0),
            makeDouble(2.0),
            makeNothing(),  // bool
            makeDouble(0.0),
            makeDouble(-1234.987),
            makeDouble(1987.956),
            makeDouble(-1234.987),
            makeDouble(1987.956),
            makeDouble(-54687.0),
            makeDouble(25166.0),
            makeNothing(),  // Nothing
            makeNothing(),  // Null
        };

        assertBlockEq(run.tag(), run.value(), expectedResults);

        for (size_t i = 0; i < expectedResults.size(); ++i) {
            releaseValue(expectedResults[i].first, expectedResults[i].second);
        }
    }

    // convert to decimal
    {
        blockAccessor.reset(sbe::value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(&block));
        scalarAccessor.reset(
            value::TypeTags::NumberInt32,
            value::bitcastFrom<int32_t>(static_cast<int32_t>(value::TypeTags::NumberDecimal)));

        auto run = value::TagValueOwned::fromRaw(runCompiledExpression(compiledExpr.get()));

        auto expectedResults = std::vector<std::pair<value::TypeTags, value::Value>>{
            makeNothing(),  // string
            makeDecimal("-2.0"),
            makeDecimal("2.0"),
            makeNothing(),  // bool
            makeDecimal("0.0"),
            makeDecimal("-1234.987"),
            makeDecimal("1987.956"),
            makeDecimal("-1234.987"),
            makeDecimal("1987.956"),
            makeDecimal("-54687.0"),
            makeDecimal("25166.0"),
            makeNothing(),  // Nothing
            makeNothing(),  // Null
        };

        assertBlockEq(run.tag(), run.value(), expectedResults);

        for (size_t i = 0; i < expectedResults.size(); ++i) {
            releaseValue(expectedResults[i].first, expectedResults[i].second);
        }
    }
}

TEST_F(SBEBlockExpressionTest, CellFoldPTest) {
    value::ViewOfValueAccessor valBlockAccessor;
    value::ViewOfValueAccessor cellBlockAccessor;
    auto valBlockSlot = bindAccessor(&valBlockAccessor);
    auto cellBlockSlot = bindAccessor(&cellBlockAccessor);

    auto materializedCellBlock = std::make_unique<value::MaterializedCellBlock>();
    materializedCellBlock->_deblocked = nullptr;

    auto valBlock =
        std::make_unique<value::BoolBlock>(std::vector<bool>{true, true, false, false, true});

    valBlockAccessor.reset(sbe::value::TypeTags::valueBlock,
                           value::bitcastFrom<value::ValueBlock*>(valBlock.get()));
    cellBlockAccessor.reset(sbe::value::TypeTags::cellBlock,
                            value::bitcastFrom<value::CellBlock*>(materializedCellBlock.get()));

    auto expr = makeE<sbe::EFunction>(
        EFn::kCellFoldValues_P,
        sbe::makeEs(makeE<EVariable>(valBlockSlot), makeE<EVariable>(cellBlockSlot)));

    {
        materializedCellBlock->_filterPosInfo = std::vector<int32_t>{};
        auto [owned, runTag, runVal] = runExpression(*expr);

        ASSERT_FALSE(owned);
        ASSERT_EQ(runTag, value::TypeTags::valueBlock);
        ASSERT_EQ(runVal, value::bitcastFrom<value::ValueBlock*>(valBlock.get()));
    }
    {
        materializedCellBlock->_filterPosInfo = std::vector<int32_t>{1, 1, 1, 1, 1};
        auto [owned, runTag, runVal] = runExpression(*expr);

        ASSERT_FALSE(owned);
        ASSERT_EQ(runTag, value::TypeTags::valueBlock);
        ASSERT_EQ(runVal, value::bitcastFrom<value::ValueBlock*>(valBlock.get()));
    }
    {
        materializedCellBlock->_filterPosInfo = std::vector<int32_t>{1, 1, 2, 0, 1};
        ASSERT_THROWS_CODE(runExpression(*expr), DBException, 7953901);
    }
}

TEST_F(SBEBlockExpressionTest, CellBlockGetFlatValuesBlockTest) {
    value::ViewOfValueAccessor cellBlockAccessor;
    auto cellBlockSlot = bindAccessor(&cellBlockAccessor);

    auto materializedCellBlock = std::make_unique<value::MaterializedCellBlock>();

    auto block = std::make_unique<value::HeterogeneousBlock>();
    block->push_back(makeInt32(42));
    block->push_back(makeDouble(42.5));
    block->push_back(value::makeNewString("45"sv));
    block->push_back(makeDecimal("1234.5678"));
    block->push_back(makeInt64(100));
    materializedCellBlock->_deblocked = std::move(block);
    materializedCellBlock->_filterPosInfo = std::vector<int32_t>{1, 2, 0, 1, 1};

    cellBlockAccessor.reset(sbe::value::TypeTags::cellBlock,
                            value::bitcastFrom<value::CellBlock*>(materializedCellBlock.get()));

    auto expr = makeE<sbe::EFunction>(EFn::kCellBlockGetFlatValuesBlock,
                                      sbe::makeEs(makeE<EVariable>(cellBlockSlot)));

    auto [owned, runTag, runVal] = runExpression(*expr);

    ASSERT_FALSE(owned);
    ASSERT_EQ(runTag, value::TypeTags::valueBlock);
    ASSERT_EQ(runVal,
              value::bitcastFrom<value::ValueBlock*>(materializedCellBlock->_deblocked.get()));
}

// A custom ValueBlock derived class to test tryHasArray() fast path is exercised in GetSortKey
class NoArrayTestBlock : public value::ValueBlock {
public:
    NoArrayTestBlock() = default;

    NoArrayTestBlock(value::ValueBlock* filledBlock) : filledBlock(filledBlock) {}

    NoArrayTestBlock(const NoArrayTestBlock& o) = default;

    value::DeblockedTagVals deblock(
        boost::optional<value::DeblockedTagValStorage>& storage) override {
        MONGO_UNREACHABLE_TASSERT(8884800);
    }

    std::unique_ptr<value::ValueBlock> clone() const override {
        return std::make_unique<NoArrayTestBlock>(*this);
    }

    boost::optional<bool> tryHasArray() const override {
        return false;
    }

    std::unique_ptr<value::ValueBlock> fillEmpty(value::TypeTags fillTag,
                                                 value::Value fillVal) override {
        return std::unique_ptr<value::ValueBlock>(filledBlock);
    }

    size_t count() override {
        return 0;
    }

    int getApproximateSize() const final {
        return sizeof(*this);
    }

private:
    value::ValueBlock* filledBlock;
};

TEST_F(SBEBlockExpressionTest, BlockGetSortKey) {
    value::ViewOfValueAccessor blockAccessor;
    auto blockSlot = bindAccessor(&blockAccessor);

    auto ascSortKeyExpr = sbe::makeE<sbe::EFunction>(EFn::kValueBlockGetSortKeyAsc,
                                                     sbe::makeEs(makeE<EVariable>(blockSlot)));


    auto descSortKeyExpr = sbe::makeE<sbe::EFunction>(EFn::kValueBlockGetSortKeyDesc,
                                                      sbe::makeEs(makeE<EVariable>(blockSlot)));

    {
        auto block = std::make_unique<value::HeterogeneousBlock>();

        for (int i = 0; i < 5; ++i) {
            auto [arrTag, arrVal] = value::makeNewArray();
            auto arr = value::getArrayView(arrVal);

            arr->push_back_raw(makeInt32(i));
            arr->push_back_raw(makeInt32(i + 1));
            arr->push_back_raw(makeInt32(i + 2));

            block->push_back(arrTag, arrVal);
        }

        blockAccessor.reset(value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(block.get()));

        {
            value::TagValueMaybeOwned result =
                value::TagValueMaybeOwned::fromRaw(runExpression(*ascSortKeyExpr));

            auto expectedResults = std::vector<std::pair<value::TypeTags, value::Value>>{
                makeInt32(0), makeInt32(1), makeInt32(2), makeInt32(3), makeInt32(4)};
            assertBlockEq(result.tag(), result.value(), expectedResults);
        }

        {
            value::TagValueMaybeOwned result =
                value::TagValueMaybeOwned::fromRaw(runExpression(*descSortKeyExpr));

            auto expectedResults = std::vector<std::pair<value::TypeTags, value::Value>>{
                makeInt32(2), makeInt32(3), makeInt32(4), makeInt32(5), makeInt32(6)};
            assertBlockEq(result.tag(), result.value(), expectedResults);
        }
    }

    {
        auto block = std::make_unique<value::HeterogeneousBlock>();

        for (int i = 0; i < 5; ++i) {
            block->push_back(makeInt32(i));
        }
        blockAccessor.reset(value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(block.get()));

        {
            value::TagValueMaybeOwned result =
                value::TagValueMaybeOwned::fromRaw(runExpression(*ascSortKeyExpr));

            auto expectedResults = std::vector<std::pair<value::TypeTags, value::Value>>{
                makeInt32(0), makeInt32(1), makeInt32(2), makeInt32(3), makeInt32(4)};
            assertBlockEq(result.tag(), result.value(), expectedResults);
        }

        {
            value::TagValueMaybeOwned result =
                value::TagValueMaybeOwned::fromRaw(runExpression(*descSortKeyExpr));

            auto expectedResults = std::vector<std::pair<value::TypeTags, value::Value>>{
                makeInt32(0), makeInt32(1), makeInt32(2), makeInt32(3), makeInt32(4)};
            assertBlockEq(result.tag(), result.value(), expectedResults);
        }
    }

    // Test with collation
    {
        value::ViewOfValueAccessor collatorAccessor;
        auto collatorSlot = bindAccessor(&collatorAccessor);

        auto ascSortKeyCollatorExpr = sbe::makeE<sbe::EFunction>(
            EFn::kValueBlockGetSortKeyAsc,
            sbe::makeEs(makeE<EVariable>(blockSlot), makeE<EVariable>(collatorSlot)));


        auto descSortKeyCollatorExpr = sbe::makeE<sbe::EFunction>(
            EFn::kValueBlockGetSortKeyDesc,
            sbe::makeEs(makeE<EVariable>(blockSlot), makeE<EVariable>(collatorSlot)));


        auto block = std::make_unique<value::HeterogeneousBlock>();
        block->push_back(makeArray(BSON_ARRAY("19" << "28"
                                                   << "37")));
        block->push_back(makeArray(BSON_ARRAY("42" << "26"
                                                   << "35")));
        block->push_back(makeArray(BSON_ARRAY("35" << "51"
                                                   << "44")));

        blockAccessor.reset(value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(block.get()));

        auto collator = std::make_unique<CollatorInterfaceMock>(
            CollatorInterfaceMock::MockType::kReverseString);
        collatorAccessor.reset(value::TypeTags::collator,
                               value::bitcastFrom<CollatorInterfaceMock*>(collator.get()));

        {
            value::TagValueMaybeOwned result =
                value::TagValueMaybeOwned::fromRaw(runExpression(*ascSortKeyCollatorExpr));

            auto expectedResults =
                std::vector<std::pair<value::TypeTags, value::Value>>{value::makeSmallString("37"),
                                                                      value::makeSmallString("42"),
                                                                      value::makeSmallString("51")};
            assertBlockEq(result.tag(), result.value(), expectedResults);
        }

        {
            value::TagValueMaybeOwned result =
                value::TagValueMaybeOwned::fromRaw(runExpression(*descSortKeyCollatorExpr));

            auto expectedResults =
                std::vector<std::pair<value::TypeTags, value::Value>>{value::makeSmallString("19"),
                                                                      value::makeSmallString("26"),
                                                                      value::makeSmallString("35")};
            assertBlockEq(result.tag(), result.value(), expectedResults);
        }
    }

    // Test tryHasArray fastpath
    {
        auto filledTestBlock = std::make_unique<value::Int32Block>();
        auto inputBlock = std::make_unique<NoArrayTestBlock>(filledTestBlock.get());

        blockAccessor.reset(value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(inputBlock.get()));

        {
            auto [runOwned, runTag, runVal] = runExpression(*ascSortKeyExpr);
            // we won't release it since filledTestBlock has actual ownership of the block

            ASSERT_TRUE(runOwned);
            ASSERT_EQ(runTag, value::TypeTags::valueBlock);
            ASSERT_EQ(value::bitcastTo<value::ValueBlock*>(runVal), filledTestBlock.get());
        }

        {
            auto [runOwned, runTag, runVal] = runExpression(*descSortKeyExpr);

            ASSERT_TRUE(runOwned);
            ASSERT_EQ(runTag, value::TypeTags::valueBlock);
            ASSERT_EQ(value::bitcastTo<value::ValueBlock*>(runVal), filledTestBlock.get());
        }
    }

    // Test tryHasArray fastpath with already filledBlock. If inputBlock doesnt contain arrays and
    // is dense (doesn't contain Nothing) the vm builtin will return the original block
    {

        // fillEmpty will return nullptr when block is dense
        auto inputBlock = std::make_unique<NoArrayTestBlock>(nullptr);

        blockAccessor.reset(value::TypeTags::valueBlock,
                            value::bitcastFrom<value::ValueBlock*>(inputBlock.get()));

        {
            auto [runOwned, runTag, runVal] = runExpression(*ascSortKeyExpr);

            ASSERT_FALSE(runOwned);  // False since original unowned block is returned.
            ASSERT_EQ(runTag, value::TypeTags::valueBlock);
            // return input block
            ASSERT_EQ(value::bitcastTo<value::ValueBlock*>(runVal), inputBlock.get());
        }

        {
            auto [runOwned, runTag, runVal] = runExpression(*descSortKeyExpr);

            ASSERT_FALSE(runOwned);  // False since original unowned block is returned.
            ASSERT_EQ(runTag, value::TypeTags::valueBlock);
            // return input block
            ASSERT_EQ(value::bitcastTo<value::ValueBlock*>(runVal), inputBlock.get());
        }
    }
}
}  // namespace mongo::sbe
