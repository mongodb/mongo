// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/stage_builder/sbe/expression_const_eval.h"

#include "mongo/db/exec/docval_to_sbeval.h"
#include "mongo/db/exec/sbe/expression_test_base.h"
#include "mongo/db/query/collation/collator_interface_mock.h"
#include "mongo/db/query/stage_builder/sbe/abt/comparison_op.h"
#include "mongo/db/query/stage_builder/sbe/abt_lower.h"
#include "mongo/db/query/stage_builder/sbe/abt_lower_defs.h"
#include "mongo/db/query/stage_builder/sbe/tests/abt_unit_test_literals.h"
#include "mongo/db/query/stage_builder/sbe/tests/abt_unit_test_utils.h"
#include "mongo/db/query/stage_builder/sbe/type_checker.h"
#include "mongo/unittest/unittest.h"

#include <cstdint>
#include <string_view>

namespace mongo::stage_builder {
namespace {
using namespace std::literals::string_view_literals;

using namespace abt;
using namespace abt_lower::unit_test_abt_literals;
using namespace mongo::stage_builder::abt_lower;

class AbtToSbeExpression : public sbe::EExpressionTestFixture {
public:
    ABT constFold(ABT tree) {
        stage_builder::ExpressionConstEval{nullptr /* collator */}.optimize(tree);
        return tree;
    }

    // Helper that lowers and compiles an ABT expression and returns the evaluated result.
    // If the expression contains a variable, it will be bound to a slot along with its
    // definition before lowering.
    std::pair<sbe::value::TypeTags, sbe::value::Value> evalExpr(
        const ABT& tree,
        boost::optional<
            std::pair<ProjectionName, std::pair<sbe::value::TypeTags, sbe::value::Value>>> var) {
        auto env = VariableEnvironment::build(tree);

        SlotVarMap map;
        sbe::value::OwnedValueAccessor accessor;
        auto slotId = bindAccessor(&accessor);
        if (var) {
            auto& projName = var.get().first;
            map[projName] = slotId;

            auto [tag, val] = var.get().second;
            accessor.reset(tag, val);
        }

        sbe::InputParamToSlotMap inputParamToSlotMap;
        auto expr =
            SBEExpressionLowering{env, map, *runtimeEnv(), slotIdGenerator(), inputParamToSlotMap}
                .optimize(tree);

        auto compiledExpr = compileExpression(*expr);
        return runCompiledExpression(compiledExpr.get());
    }

    void assertEqualValues(std::pair<sbe::value::TypeTags, sbe::value::Value> res,
                           std::pair<sbe::value::TypeTags, sbe::value::Value> resConstFold) {
        auto [tag, val] = sbe::value::compareValue(
            res.first, res.second, resConstFold.first, resConstFold.second);
        ASSERT_EQ(tag, sbe::value::TypeTags::NumberInt32);
        ASSERT_EQ(val, 0);
    }
};

Constant* constEval(ABT& tree, const CollatorInterface* collator = nullptr) {
    ExpressionConstEval evaluator{collator};
    evaluator.optimize(tree);

    // The result must be Constant.
    Constant* result = tree.cast<Constant>();
    ASSERT(result != nullptr);

    ASSERT_NE(ABT::tagOf<Constant>(), ABT::tagOf<BinaryOp>());
    ASSERT_EQ(tree.tagOf(), ABT::tagOf<Constant>());
    return result;
}

ABT makeStringArray(std::initializer_list<std::string_view> strings) {
    auto [tag, val] = sbe::value::makeNewArray();
    auto array = sbe::value::getArrayView(val);
    for (auto str : strings) {
        array->push_back_raw(sbe::value::makeNewString(str));
    }
    return make<Constant>(tag, val);
}

TEST(SbeStageBuilderConstEvalTest, ConstEval) {
    // 1 + 2
    ABT tree = _binary("Add", "1"_cint64, "2"_cint64)._n;
    Constant* result = constEval(tree);
    ASSERT_EQ(result->getValueInt64(), 3);

    // 1 + 2 + 3
    tree = _nary("Add", "1"_cint64, "2"_cint64, "3"_cint64)._n;
    result = constEval(tree);
    ASSERT_EQ(result->getValueInt64(), 6);

    // 2 * 3 * 4
    tree = _nary("Mult", "2"_cint64, "3"_cint64, "4"_cint64)._n;
    result = constEval(tree);
    ASSERT_EQ(result->getValueInt64(), 24);
}


TEST(SbeStageBuilderConstEvalTest, ConstEvalCompose) {
    // (1 + 2) + 3
    ABT tree = _binary("Add", _binary("Add", "1"_cint64, "2"_cint64), "3"_cint64)._n;
    Constant* result = constEval(tree);
    ASSERT_EQ(result->getValueInt64(), 6);
}


TEST(SbeStageBuilderConstEvalTest, ConstEvalCompose2) {
    // 3 - (5 - 4)
    auto tree = _binary("Sub", "3"_cint64, _binary("Sub", "5"_cint64, "4"_cint64))._n;
    Constant* result = constEval(tree);
    ASSERT_EQ(result->getValueInt64(), 2);
}

TEST(SbeStageBuilderConstEvalTest, ConstEval3) {
    // 1.5 + 0.5
    auto tree = _binary("Add", "1.5"_cdouble, "0.5"_cdouble)._n;
    Constant* result = constEval(tree);
    ASSERT_EQ(result->getValueDouble(), 2.0);

    // 1.5 + 0.5 + 1.0
    tree = _nary("Add", "1.5"_cdouble, "0.5"_cdouble, "1.0"_cdouble)._n;
    result = constEval(tree);
    ASSERT_EQ(result->getValueDouble(), 3.0);

    // 1.5 * 0.5 * 1.0
    tree = _nary("Mult", "1.5"_cdouble, "0.5"_cdouble, "1.0"_cdouble)._n;
    result = constEval(tree);
    ASSERT_EQ(result->getValueDouble(), 0.75);
}

TEST(SbeStageBuilderConstEvalTest, ConstEval4) {
    // INT32_MAX (as int) + 0 (as double) => INT32_MAX (as double)
    auto tree =
        make<BinaryOp>(Operations::Add, Constant::int32(INT32_MAX), Constant::fromDouble(0));
    Constant* result = constEval(tree);
    ASSERT_EQ(result->getValueDouble(), INT32_MAX);
}

TEST(SbeStageBuilderConstEvalTest, ConstEval5) {
    // -1 + -2
    ABT tree1 = make<BinaryOp>(Operations::Add, Constant::int32(-1), Constant::int32(-2));
    ASSERT_EQ(constEval(tree1)->getValueInt32(), -3);
    // 1 + -1
    ABT tree2 = make<BinaryOp>(Operations::Add, Constant::int32(1), Constant::int32(-1));
    ASSERT_EQ(constEval(tree2)->getValueInt32(), 0);
    // 1 + INT32_MIN
    ABT tree3 = make<BinaryOp>(Operations::Add, Constant::int32(1), Constant::int32(INT32_MIN));
    ASSERT_EQ(constEval(tree3)->getValueInt32(), -2147483647);
}

TEST(SbeStageBuilderConstEvalTest, ConstEval6) {
    // -1 * -2
    ABT tree1 = make<BinaryOp>(Operations::Mult, Constant::int32(-1), Constant::int32(-2));
    ASSERT_EQ(constEval(tree1)->getValueInt32(), 2);
    // 1 * -1
    ABT tree2 = make<BinaryOp>(Operations::Mult, Constant::int32(1), Constant::int32(-1));
    ASSERT_EQ(constEval(tree2)->getValueInt32(), -1);
    // 2 * INT32_MAX
    ABT tree3 = make<BinaryOp>(Operations::Mult, Constant::int32(2), Constant::int32(INT32_MAX));
    ASSERT_EQ(constEval(tree3)->getValueInt64(), 4294967294);
}

TEST(SbeStageBuilderConstEvalTest, IntegerOverflow) {
    auto int32tree =
        make<BinaryOp>(Operations::Add, Constant::int32(INT32_MAX), Constant::int32(1));
    ASSERT_EQ(constEval(int32tree)->getValueInt64(), 2147483648);
}

TEST(SbeStageBuilderConstEvalTest, IntegerUnderflow) {
    auto int32tree =
        make<BinaryOp>(Operations::Add, Constant::int32(INT32_MIN), Constant::int32(-1));
    ASSERT_EQ(constEval(int32tree)->getValueInt64(), -2147483649);

    auto tree =
        make<BinaryOp>(Operations::Add, Constant::int32(INT32_MAX), Constant::int64(INT64_MIN));
    ASSERT_EQ(constEval(tree)->getValueInt64(), -9223372034707292161);
}

TEST(SbeStageBuilderConstEvalTest, ConstVariableInlining) {
    ABT tree = make<Let>("x",
                         Constant::int32(4),
                         make<BinaryOp>(Operations::Add, make<Variable>("x"), make<Variable>("x")));
    ASSERT_EQ(constEval(tree)->getValueInt32(), 8);
}

TEST(SbeStageBuilderConstEvalTest, ConstVariableInliningWithMultiLet) {
    ABT tree =
        make<MultiLet>(std::vector<std::pair<ProjectionName, ABT>>{{"x", Constant::int32(4)},
                                                                   {"y", Constant::int32(5)}},
                       make<BinaryOp>(Operations::Add, make<Variable>("x"), make<Variable>("y")));
    ASSERT_EQ(constEval(tree)->getValueInt32(), 9);
}

TEST(SbeStageBuilderConstEvalTest, IfSimplification) {
    ABT trueTree = make<If>(Constant::boolean(true), Constant::int32(1), Constant::int32(2));
    ABT falseTree = make<If>(Constant::boolean(false), Constant::int32(1), Constant::int32(2));
    ASSERT_EQ(constEval(trueTree)->getValueInt32(), 1);
    ASSERT_EQ(constEval(falseTree)->getValueInt32(), 2);
}

TEST(SbeStageBuilderConstEvalTest, EqualSimplification) {
    ABT falseTree = _binary("Eq", "A"_cstr, "B"_cstr)._n;
    ASSERT_FALSE(constEval(falseTree)->getValueBool());
    ABT trueTree = _binary("Eq", "A"_cstr, "A"_cstr)._n;
    ASSERT_TRUE(constEval(trueTree)->getValueBool());
}

TEST(SbeStageBuilderConstEvalTest, EqualSimplificationCollation) {
    const CollatorInterfaceMock collator{CollatorInterfaceMock::MockType::kToLowerString};
    ABT falseTree = _binary("Eq", "A"_cstr, "b"_cstr)._n;
    ASSERT_FALSE(constEval(falseTree, &collator)->getValueBool());
    ABT trueTree = _binary("Eq", "A"_cstr, "a"_cstr)._n;
    ASSERT_TRUE(constEval(trueTree, &collator)->getValueBool());
}

TEST(SbeStageBuilderConstEvalTest, CompareSimplification) {
    ABT tree = _binary("Lt", "A"_cstr, "B"_cstr)._n;
    ASSERT_TRUE(constEval(tree)->getValueBool());
}

TEST(SbeStageBuilderConstEvalTest, CompareSimplificationCollation) {
    const CollatorInterfaceMock collator{CollatorInterfaceMock::MockType::kToLowerString};
    ABT tree = _binary("Lt", "a"_cstr, "B"_cstr)._n;
    ASSERT_TRUE(constEval(tree, &collator)->getValueBool());
}

TEST(SbeStageBuilderConstEvalTest, ConstEvalNotNegate) {
    // !true = false
    ABT tree1 = make<UnaryOp>(Operations::Not, Constant::boolean(true));
    ASSERT_EQ(constEval(tree1)->getValueBool(), false);
    // !false = true
    ABT tree2 = make<UnaryOp>(Operations::Not, Constant::boolean(false));
    ASSERT_EQ(constEval(tree2)->getValueBool(), true);
}

TEST(ConstEvalTest, FoldRedundantExists) {
    ABT exists = make<FunctionCall>("exists", makeSeq(Constant::int32(1)));

    // Eliminates the exists call in favor of a boolean true.
    ASSERT_EQ(constEval(exists)->getValueBool(), true);
}

TEST(ConstEvalTest, FoldMqlComparisonRank) {
    // MinKey ranks below a missing value, which ranks below every other value. Note that a Nothing
    // argument folds to a rank of 1 rather than to Nothing.
    ABT minKey = make<FunctionCall>(
        "mqlComparisonRank",
        makeSeq(make<Constant>(sbe::value::TypeTags::MinKey, sbe::value::Value{0u})));
    ASSERT_EQ(constEval(minKey)->getValueInt32(), 0);

    ABT nothing = make<FunctionCall>("mqlComparisonRank", makeSeq(Constant::nothing()));
    ASSERT_EQ(constEval(nothing)->getValueInt32(), 1);

    ABT undefined = make<FunctionCall>(
        "mqlComparisonRank",
        makeSeq(make<Constant>(sbe::value::TypeTags::bsonUndefined, sbe::value::Value{0u})));
    ASSERT_EQ(constEval(undefined)->getValueInt32(), 1);

    ABT null = make<FunctionCall>("mqlComparisonRank", makeSeq(Constant::null()));
    ASSERT_EQ(constEval(null)->getValueInt32(), 2);

    ABT number = make<FunctionCall>("mqlComparisonRank", makeSeq(Constant::int32(29336)));
    ASSERT_EQ(constEval(number)->getValueInt32(), 2);

    ABT maxKey = make<FunctionCall>(
        "mqlComparisonRank",
        makeSeq(make<Constant>(sbe::value::TypeTags::MaxKey, sbe::value::Value{0u})));
    ASSERT_EQ(constEval(maxKey)->getValueInt32(), 2);
}

TEST(ConstEvalTest, AndOrFoldNonNothingLhs) {
    ExpressionConstEval evaluator{nullptr};

    /* OR */
    // nullable lhs (variable) || false -> lhs.
    ABT abt = _binary("Or", _binary("Lte", "x"_var, "2"_cint64), _cbool(false))._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "BinaryOp [Lte]\n"
        "|   Const [2]\n"
        "Variable [x]\n",
        abt);

    // nullable lhs (variable) || true -> no change.
    abt = _binary("Or", _binary("Lte", "x"_var, "2"_cint64), _cbool(true))._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "BinaryOp [Or]\n"
        "|   Const [true]\n"
        "BinaryOp [Lte]\n"
        "|   Const [2]\n"
        "Variable [x]\n",
        abt);

    // nothing lhs (const) || true -> no change.
    abt = _binary("Or", _cnothing(), _cbool(true))._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "BinaryOp [Or]\n"
        "|   Const [true]\n"
        "Const [Nothing]\n",
        abt);

    /* AND */
    // nullable lhs (if) && true -> lhs.
    abt = _binary("And", _if("x"_var, "y"_var, "z"_var), _cbool(true))._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "If []\n"
        "|   |   Variable [z]\n"
        "|   Variable [y]\n"
        "Variable [x]\n",
        abt);

    // nullable lhs (if) && false -> no change.
    abt = _binary("And", _if("x"_var, "y"_var, "z"_var), _cbool(false))._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "BinaryOp [And]\n"
        "|   Const [false]\n"
        "If []\n"
        "|   |   Variable [z]\n"
        "|   Variable [y]\n"
        "Variable [x]\n",
        abt);
}

TEST(ConstEvalTest, NaryAndOrFoldNonNothingLhs) {
    ExpressionConstEval evaluator{nullptr};

    /* OR */
    // nullable lhs (variable) || false -> lhs.
    ABT abt = _nary("Or", _binary("Lte", "x"_var, "2"_cint64), _cbool(false))._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "BinaryOp [Lte]\n"
        "|   Const [2]\n"
        "Variable [x]\n",
        abt);

    // nullable lhs (variable) || true -> no change.
    abt = _nary("Or", _binary("Lte", "x"_var, "2"_cint64), _cbool(true))._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "NaryOp [Or]\n"
        "|   Const [true]\n"
        "BinaryOp [Lte]\n"
        "|   Const [2]\n"
        "Variable [x]\n",
        abt);

    // nothing lhs (const) || true -> no change.
    abt = _nary("Or", _cnothing(), _cbool(true))._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "NaryOp [Or]\n"
        "|   Const [true]\n"
        "Const [Nothing]\n",
        abt);

    // nullable lhs (variable) || false || nullable -> nullable || nullable
    abt = _nary("Or", _binary("Lte", "x"_var, "2"_cint64), _cbool(false), "w"_var)._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "NaryOp [Or]\n"
        "|   Variable [w]\n"
        "BinaryOp [Lte]\n"
        "|   Const [2]\n"
        "Variable [x]\n",
        abt);

    // nullable lhs (variable) || true || nullable -> trim after 'true'.
    abt = _nary("Or", _binary("Lte", "x"_var, "2"_cint64), _cbool(true), "w"_var)._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "NaryOp [Or]\n"
        "|   Const [true]\n"
        "BinaryOp [Lte]\n"
        "|   Const [2]\n"
        "Variable [x]\n",
        abt);

    // nothing lhs (const) || true -> trim after 'true'.
    abt = _nary("Or", _cnothing(), _cbool(true), "w"_var)._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "NaryOp [Or]\n"
        "|   Const [true]\n"
        "Const [Nothing]\n",
        abt);

    /* AND */
    // nullable lhs (if) && true -> lhs.
    abt = _nary("And", _if("x"_var, "y"_var, "z"_var), _cbool(true))._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "If []\n"
        "|   |   Variable [z]\n"
        "|   Variable [y]\n"
        "Variable [x]\n",
        abt);

    // nullable lhs (if) && false -> no change.
    abt = _nary("And", _if("x"_var, "y"_var, "z"_var), _cbool(false))._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "NaryOp [And]\n"
        "|   Const [false]\n"
        "If []\n"
        "|   |   Variable [z]\n"
        "|   Variable [y]\n"
        "Variable [x]\n",
        abt);

    // nullable lhs (if) && true && nullable -> ignore 'true': nullable && nullable.
    abt = _nary("And", _if("x"_var, "y"_var, "z"_var), _cbool(true), "w"_var)._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "NaryOp [And]\n"
        "|   Variable [w]\n"
        "If []\n"
        "|   |   Variable [z]\n"
        "|   Variable [y]\n"
        "Variable [x]\n",
        abt);

    // nullable lhs (if) && false && nullable -> truncate tail: nullable && false.
    abt = _nary("And", _if("x"_var, "y"_var, "z"_var), _cbool(false), "w"_var)._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "NaryOp [And]\n"
        "|   Const [false]\n"
        "If []\n"
        "|   |   Variable [z]\n"
        "|   Variable [y]\n"
        "Variable [x]\n",
        abt);
}

TEST(ConstEvalTest, NaryAddMultFold) {
    ExpressionConstEval evaluator{nullptr};

    ABT abt = _nary("Add", "1"_cint64, "x"_var, "y"_var, "z"_var)._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "NaryOp [Add]\n"
        "|   |   |   Variable [z]\n"
        "|   |   Variable [y]\n"
        "|   Variable [x]\n"
        "Const [1]\n",
        abt);

    abt = _nary("Add", "1"_cint64, "2"_cint64, "y"_var, "z"_var)._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "NaryOp [Add]\n"
        "|   |   Variable [z]\n"
        "|   Variable [y]\n"
        "Const [3]\n",
        abt);

    abt = _nary("Add", "1"_cint64, "2"_cint64, "3"_cint64, "z"_var)._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "NaryOp [Add]\n"
        "|   Variable [z]\n"
        "Const [6]\n",
        abt);

    abt = _nary("Add", "1"_cint64, "2"_cint64, "3"_cint64, "4"_cint64)._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "Const [10]\n",
        abt);

    abt = _nary("Add", "1"_cint64, "2"_cint64, "x"_var, "3"_cint64, "4"_cint64)._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "NaryOp [Add]\n"
        "|   |   |   Const [4]\n"
        "|   |   Const [3]\n"
        "|   Variable [x]\n"
        "Const [3]\n",
        abt);

    abt = _nary("Add", "x"_var)._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "Variable [x]\n",
        abt);

    abt = _nary("Mult", "1"_cint64, "x"_var, "y"_var, "z"_var)._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "NaryOp [Mult]\n"
        "|   |   |   Variable [z]\n"
        "|   |   Variable [y]\n"
        "|   Variable [x]\n"
        "Const [1]\n",
        abt);

    abt = _nary("Mult", "1"_cint64, "2"_cint64, "y"_var, "z"_var)._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "NaryOp [Mult]\n"
        "|   |   Variable [z]\n"
        "|   Variable [y]\n"
        "Const [2]\n",
        abt);

    abt = _nary("Mult", "1"_cint64, "2"_cint64, "3"_cint64, "z"_var)._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "NaryOp [Mult]\n"
        "|   Variable [z]\n"
        "Const [6]\n",
        abt);

    abt = _nary("Mult", "1"_cint64, "2"_cint64, "3"_cint64, "4"_cint64)._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "Const [24]\n",
        abt);

    abt = _nary("Mult", "1"_cint64, "2"_cint64, "x"_var, "3"_cint64, "4"_cint64)._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "NaryOp [Mult]\n"
        "|   |   |   Const [4]\n"
        "|   |   Const [3]\n"
        "|   Variable [x]\n"
        "Const [2]\n",
        abt);

    abt = _nary("Mult", "2"_cint64)._n;
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "Const [2]\n",
        abt);
}

TEST(ConstEvalTest, ConstantEquality) {
    ExpressionConstEval evaluator{nullptr};
    auto tree = make<If>(make<BinaryOp>(Operations::Eq, Constant::int32(9), Constant::nothing()),
                         Constant::boolean(true),
                         Constant::boolean(false));
    evaluator.optimize(tree);
    ASSERT_TRUE(tree.is<Constant>());
}

TEST(ConstEvalTest, FoldIsInListForConstants) {
    ExpressionConstEval evaluator{nullptr};
    ABT abt = make<FunctionCall>("isInList", makeSeq(Constant::int32(1)));
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "Const [false]\n",
        abt);

    sbe::InList* inList = nullptr;
    abt = make<FunctionCall>(
        "isInList",
        makeSeq(make<Constant>(TypeTags::inList, sbe::value::bitcastFrom<sbe::InList*>(inList))));
    evaluator.optimize(abt);
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "Const [true]\n",
        abt);
}

TEST(ConstEvalTest, CollSetFunctionsBuildCollatedSets) {
    const CollatorInterfaceMock collator{CollatorInterfaceMock::MockType::kToLowerString};
    ExpressionConstEval evaluator{&collator};

    for (const char* fnName : {"collSetIsSubset", "collSetDifference", "collSetEquals"}) {
        sbe::value::Array array;
        auto [lowerTag, lowerVal] = sbe::value::makeNewString("a");
        array.push_back_raw(lowerTag, lowerVal);
        auto [upperTag, upperVal] = sbe::value::makeNewString("A");
        array.push_back_raw(upperTag, upperVal);
        auto [arrayTag, arrayVal] = sbe::value::makeCopyArray(array);

        CollatorInterface* collatorCopy = collator.clone().release();
        ABT abt = make<FunctionCall>(
            fnName,
            makeSeq(make<Constant>(TypeTags::collator,
                                   sbe::value::bitcastFrom<CollatorInterface*>(collatorCopy)),
                    make<Constant>(arrayTag, arrayVal),
                    Constant::null()));
        evaluator.optimize(abt);

        auto [setTag, setVal] = abt.cast<FunctionCall>()->nodes()[1].cast<Constant>()->get();
        ASSERT_EQ(setTag, TypeTags::InternalHashSet) << fnName;
        ASSERT_EQ(sbe::value::getInternalHashSetView(setVal)->size(), 1) << fnName;
    }
}

TEST(ConstEvalTest, InternalHashSetFunctionsPrepareConstants) {
    using sbe::EFn;
    const CollatorInterfaceMock collator{CollatorInterfaceMock::MockType::kToLowerString};

    // Constant folds fn(collatorArg, ["a", "A"], ["a", "A"]).
    auto optimize = [&](EFn fn, ABT collatorArg) {
        auto tree = make<FunctionCall>(fn,
                                       makeSeq(std::move(collatorArg),
                                               makeStringArray({"a", "A"}),
                                               makeStringArray({"a", "A"})));
        ExpressionConstEval{&collator, ProjectionName{"collator"}}.optimize(tree);
        return tree;
    };
    auto assertArray = [](const ABT& tree, size_t idx) {
        auto tag = tree.cast<FunctionCall>()->nodes()[idx].cast<Constant>()->get().tag;
        ASSERT_EQ(tag, TypeTags::Array);
    };
    // Prepared sets must only reference the query-owned collator, which outlives the ABT.
    auto assertSet = [](const ABT& tree, size_t idx, const CollatorInterface* expectedCollator) {
        auto [tag, val] = tree.cast<FunctionCall>()->nodes()[idx].cast<Constant>()->get();
        ASSERT_EQ(tag, TypeTags::InternalHashSet);
        ASSERT_EQ(sbe::value::getInternalHashSetView(val)->getCollator(), expectedCollator);
    };

    // Difference and subset only prepare the RHS, keeping the LHS in its original order. Nothing
    // means binary comparison.
    for (auto fn : {EFn::kSetDifferenceArray, EFn::kSetIsSubsetArray}) {
        auto binary = optimize(fn, Constant::nothing());
        assertArray(binary, 1);
        assertSet(binary, 2, nullptr);

        auto collated = optimize(fn, make<Variable>("collator"));
        assertArray(collated, 1);
        assertSet(collated, 2, &collator);
    }

    // Equals prepares every operand.
    auto binary = optimize(EFn::kSetEqualsArray, Constant::nothing());
    assertSet(binary, 1, nullptr);
    assertSet(binary, 2, nullptr);

    auto collated = optimize(EFn::kSetEqualsArray, make<Variable>("collator"));
    assertSet(collated, 1, &collator);
    assertSet(collated, 2, &collator);

    // Like the legacy builtins, union and intersection don't use prepared sets.
    for (auto fn : {EFn::kSetUnionArray, EFn::kSetIntersectionArray}) {
        auto tree = optimize(fn, make<Variable>("collator"));
        assertArray(tree, 1);
        assertArray(tree, 2);
    }

    // We can't tell which collator any other expression evaluates to, so leave the operands
    // alone. This includes constant collators, which the ABT owns.
    for (auto fn : {EFn::kSetDifferenceArray, EFn::kSetEqualsArray, EFn::kSetIsSubsetArray}) {
        auto otherVar = optimize(fn, make<Variable>("other"));
        assertArray(otherVar, 1);
        assertArray(otherVar, 2);

        auto constant = optimize(fn,
                                 make<Constant>(TypeTags::collator,
                                                sbe::value::bitcastFrom<CollatorInterface*>(
                                                    collator.clone().release())));
        assertArray(constant, 1);
        assertArray(constant, 2);
    }
}

TEST(Optimizer, ConstFoldIf) {
    ExpressionConstEval evaluator{nullptr};
    auto tree = _if("x"_var, _cbool(true), _cbool(false))._n;
    evaluator.optimize(tree);

    // Simplify "if (x) then true else false" -> x.
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "Variable [x]\n",
        tree);
}

TEST(Optimizer, ConstFoldIf1) {
    ExpressionConstEval evaluator{nullptr};
    auto tree = _if("x"_var, _cbool(false), _cbool(true))._n;
    evaluator.optimize(tree);

    // Simplify "if (x) then false else true" -> NOT x.
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "UnaryOp [Not]\n"
        "Variable [x]\n",
        tree);
}

TEST(Optimizer, ConstFoldIf2) {
    ExpressionConstEval evaluator{nullptr};
    auto tree = _if(_unary("Not", "x"_var), "y"_var, "z"_var)._n;
    evaluator.optimize(tree);

    // Simplify "if (not (x)) then y else z" -> "if (x) then z else y"
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "If []\n"
        "|   |   Variable [y]\n"
        "|   Variable [z]\n"
        "Variable [x]\n",
        tree);
}

TEST(Optimizer, ConstFoldSwitch) {
    ExpressionConstEval evaluator{nullptr};
    auto tree = _switch("x"_var, _cbool(true), _cbool(false))._n;
    evaluator.optimize(tree);

    // Simplify "switch (case x then true) else false" -> x.
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "Variable [x]\n",
        tree);
}

TEST(Optimizer, ConstFoldSwitch1) {
    ExpressionConstEval evaluator{nullptr};
    auto tree = _switch("x"_var, _cbool(false), _cbool(true))._n;
    evaluator.optimize(tree);

    // Simplify "switch (case x: then false) else true" -> NOT x.
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "UnaryOp [Not]\n"
        "Variable [x]\n",
        tree);
}

TEST(Optimizer, ConstFoldSwitch2) {
    ExpressionConstEval evaluator{nullptr};
    auto tree = _switch(_unary("Not", "x"_var), "y"_var, "z"_var)._n;
    evaluator.optimize(tree);

    // Simplify "switch (case not (x): then y) else z" -> "if (x) then z else y"
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "If []\n"
        "|   |   Variable [y]\n"
        "|   Variable [z]\n"
        "Variable [x]\n",
        tree);
}

TEST(Optimizer, ConstFoldSwitch3) {
    ExpressionConstEval evaluator{nullptr};
    auto tree = _switch(_cbool(true), "q"_var, _unary("Not", "x"_var), "y"_var, "z"_var)._n;
    evaluator.optimize(tree);

    // Simplify "switch (case true: then q) (case not (x): then y) else z" -> "q"
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "Variable [q]\n",
        tree);
}

TEST(Optimizer, ConstFoldSwitch4) {
    ExpressionConstEval evaluator{nullptr};
    auto tree = _switch(_cbool(false), "q"_var, _unary("Not", "x"_var), "y"_var, "z"_var)._n;
    evaluator.optimize(tree);

    // Simplify "switch (case false: then q) (case not (x): then y) else z"
    // -> "if (x) then z else y"
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "If []\n"
        "|   |   Variable [y]\n"
        "|   Variable [z]\n"
        "Variable [x]\n",
        tree);
}

TEST(Optimizer, ConstFoldSwitch5) {
    ExpressionConstEval evaluator{nullptr};
    auto tree = _switch(_cbool(false),
                        "impossible"_var,
                        _unary("Not", "x"_var),
                        "y"_var,
                        _cbool(true),
                        "q"_var,
                        "z"_var)
                    ._n;
    evaluator.optimize(tree);

    // Simplify "switch (case false: then impossible) (case not (x): then y) (case true: then q)
    // else z"
    // -> "if (x) then q else y"
    // "q" takes the place of the "else" branch as it is always true
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "If []\n"
        "|   |   Variable [y]\n"
        "|   Variable [q]\n"
        "Variable [x]\n",
        tree);
}

TEST(Optimizer, ConstFoldSwitch6) {
    ExpressionConstEval evaluator{nullptr};
    auto tree = _switch(_binary("Eq", "x"_var, "A"_cstr),
                        "k"_var,
                        _unary("Not", "x"_var),
                        "y"_var,
                        _cbool(false),
                        "q"_var,
                        "z"_var)
                    ._n;
    evaluator.optimize(tree);

    // Simplify "switch (case x=A: then k) (case not (x): then y) (case false: then q)
    // else z"
    // -> "switch (case x=A: then k) (case x: then z) else y"
    // the third branch is removed, and "z" takes the place of the "else" branch
    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "Switch []\n"
        "|   |   |   |   Variable [y]\n"
        "|   |   |   Variable [z]\n"
        "|   |   Variable [x]\n"
        "|   Variable [k]\n"
        "BinaryOp [Eq]\n"
        "|   Const [\"A\"]\n"
        "Variable [x]\n",
        tree);
}

TEST(Optimizer, ConstFoldSwitchAnd) {
    // Complex query that stresses the constant folder (__l4.0 and __l10.0 are single-use variables,
    // lots of isString and isArray on constants)
    auto tree =
        _binary(
            "FillEmpty",
            _switch(
                _binary(
                    "FillEmpty",
                    _fn("coerceToBool",
                        _binary(
                            "And",
                            _binary(
                                "FillEmpty",
                                _fn("coerceToBool",
                                    _let(
                                        "__l6_0",
                                        _let(
                                            "__l4_0",
                                            _let(
                                                "__l1_0",
                                                "action-items mobile"_cstr,
                                                _let(
                                                    "__l2_0",
                                                    "M(?:assachusett|etric)s|Fresh|Shoes"_cstr,
                                                    _if(_binary(
                                                            "FillEmpty",
                                                            _fn("typeMatch",
                                                                "__l1_0"_var,
                                                                "1088"_cint32),
                                                            _cbool(true)),
                                                        _cbool(false),
                                                        _if(_unary(
                                                                "Not",
                                                                _fn("isString", "__l1_0"_var)),
                                                            _fn("fail",
                                                                "5073401"_cint32,
                                                                "$regexMatch: input must be of type string"_cstr),
                                                            _let(
                                                                "__l3_0",
                                                                _fn("regexMatch",
                                                                    "M(?:assachusett|etric)s|Fresh|Shoes"_cstr,
                                                                    "__l1_0"_var),
                                                                _if(_fn("exists", "__l3_0"_var),
                                                                    "__l3_0"_var,
                                                                    _fn("fail",
                                                                        "5073403"_cint32,
                                                                        "$regexMatch: error occurred while executing the regular expression"_cstr))))))),
                                            _let(
                                                "__l5_0",
                                                _carray(),
                                                _if(_binary("FillEmpty",
                                                            _fn("isArray", "__l5_0"_var),
                                                            _cbool(false)),
                                                    _fn("isMember", "__l4_0"_var, "__l5_0"_var),
                                                    _fn("fail",
                                                        "5153700"_cint32,
                                                        "$in requires an array as a second argument"_cstr)))),
                                        _let("__l6_1",
                                             _cbool(false),
                                             _binary(
                                                 "FillEmpty",
                                                 _binary(
                                                     "Gte",
                                                     _binary("Cmp3w", "__l6_0"_var, "__l6_1"_var),
                                                     "0"_cint32),
                                                 _binary("Gte",
                                                         _binary("And",
                                                                 _fn("exists", "__l6_0"_var),
                                                                 _fn("typeMatch",
                                                                     "__l6_0"_var,
                                                                     "-65"_cint32)),
                                                         _binary("And",
                                                                 _fn("exists", "__l6_1"_var),
                                                                 _fn("typeMatch",
                                                                     "__l6_1"_var,
                                                                     "-65"_cint32))))))),
                                _cbool(true)),
                            _binary(
                                "FillEmpty",
                                _fn("coerceToBool",
                                    _let(
                                        "__l12_0",
                                        _let(
                                            "__l10_0",
                                            _let(
                                                "__l7_0",
                                                "action-items mobile"_cstr,
                                                _let(
                                                    "__l8_0",
                                                    "M(?:assachusett|etric)s|Fresh|Shoes"_cstr,
                                                    _if(_binary(
                                                            "FillEmpty",
                                                            _fn("typeMatch",
                                                                "__l7_0"_var,
                                                                "1088"_cint32),
                                                            _cbool(true)),
                                                        _cbool(false),
                                                        _if(_unary(
                                                                "Not",
                                                                _fn("isString", "__l7_0"_var)),
                                                            _fn("fail",
                                                                "5073401"_cint32,
                                                                "$regexMatch: input must be of type string"_cstr),
                                                            _let(
                                                                "__l9_0",
                                                                _fn("regexMatch",
                                                                    "M(?:assachusett|etric)s|Fresh|Shoes"_cstr,
                                                                    "__l7_0"_var),
                                                                _if(_fn("exists", "__l9_0"_var),
                                                                    "__l9_0"_var,
                                                                    _fn("fail",
                                                                        "5073403"_cint32,
                                                                        "$regexMatch: error occurred while executing the regular expression"_cstr))))))),
                                            _let(
                                                "__l11_0",
                                                _carray(),
                                                _if(_binary("FillEmpty",
                                                            _fn("isArray", "__l11_0"_var),
                                                            _cbool(false)),
                                                    _fn("isMember", "__l10_0"_var, "__l11_0"_var),
                                                    _fn("fail",
                                                        "5153700"_cint32,
                                                        "$in requires an array as a second argument"_cstr)))),
                                        _let("__l12_1",
                                             _cbool(true),
                                             _binary(
                                                 "FillEmpty",
                                                 _binary(
                                                     "Lt",
                                                     _binary("Cmp3w", "__l12_0"_var, "__l12_1"_var),
                                                     "0"_cint32),
                                                 _binary("Lt",
                                                         _binary("And",
                                                                 _fn("exists", "__l12_0"_var),
                                                                 _fn("typeMatch",
                                                                     "__l12_0"_var,
                                                                     "-65"_cint32)),
                                                         _binary("And",
                                                                 _fn("exists", "__l12_1"_var),
                                                                 _fn("typeMatch",
                                                                     "__l12_1"_var,
                                                                     "-65"_cint32))))))),
                                _cbool(false)))),
                    _cbool(false)),
                _cbool(false),
                "157036"_cint32),
            _cnull())

            ._n;

    TypeChecker{}.typeCheck(tree);
    ExpressionConstEval{nullptr}.optimize(tree);

    ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
        "If []\n"
        "|   |   Const [157036]\n"
        "|   Const [false]\n"
        "BinaryOp [And]\n"
        "|   Let [__l12_0]\n"
        "|   |   BinaryOp [FillEmpty]\n"
        "|   |   |   BinaryOp [Lt]\n"
        "|   |   |   |   Const [true]\n"
        "|   |   |   BinaryOp [And]\n"
        "|   |   |   |   FunctionCall [typeMatch]\n"
        "|   |   |   |   |   Const [-65]\n"
        "|   |   |   |   Variable [__l12_0]\n"
        "|   |   |   FunctionCall [exists]\n"
        "|   |   |   Variable [__l12_0]\n"
        "|   |   BinaryOp [Lt]\n"
        "|   |   |   Const [0]\n"
        "|   |   BinaryOp [Cmp3w]\n"
        "|   |   |   Const [true]\n"
        "|   |   Variable [__l12_0]\n"
        "|   FunctionCall [isMember]\n"
        "|   |   Const [[]]\n"
        "|   Let [__l9_0]\n"
        "|   |   If []\n"
        "|   |   |   |   FunctionCall [fail]\n"
        "|   |   |   |   |   Const [\"$regexMatch: error occurred while executing the regular "
        "expression\"]\n"
        "|   |   |   |   Const [5073403]\n"
        "|   |   |   Variable [__l9_0]\n"
        "|   |   FunctionCall [exists]\n"
        "|   |   Variable [__l9_0]\n"
        "|   FunctionCall [regexMatch]\n"
        "|   |   Const [\"action-items mobile\"]\n"
        "|   Const [\"M(?:assachusett|etric)s|Fresh|Shoes\"]\n"
        "Let [__l6_0]\n"
        "|   BinaryOp [FillEmpty]\n"
        "|   |   BinaryOp [Gte]\n"
        "|   |   |   Const [true]\n"
        "|   |   BinaryOp [And]\n"
        "|   |   |   FunctionCall [typeMatch]\n"
        "|   |   |   |   Const [-65]\n"
        "|   |   |   Variable [__l6_0]\n"
        "|   |   FunctionCall [exists]\n"
        "|   |   Variable [__l6_0]\n"
        "|   BinaryOp [Gte]\n"
        "|   |   Const [0]\n"
        "|   BinaryOp [Cmp3w]\n"
        "|   |   Const [false]\n"
        "|   Variable [__l6_0]\n"
        "FunctionCall [isMember]\n"
        "|   Const [[]]\n"
        "Let [__l3_0]\n"
        "|   If []\n"
        "|   |   |   FunctionCall [fail]\n"
        "|   |   |   |   Const [\"$regexMatch: error occurred while executing the regular "
        "expression\"]\n"
        "|   |   |   Const [5073403]\n"
        "|   |   Variable [__l3_0]\n"
        "|   FunctionCall [exists]\n"
        "|   Variable [__l3_0]\n"
        "FunctionCall [regexMatch]\n"
        "|   Const [\"action-items mobile\"]\n"
        "Const [\"M(?:assachusett|etric)s|Fresh|Shoes\"]\n",
        tree);
}

TEST(Optimizer, ConstFoldMultiLet) {
    {
        ExpressionConstEval evaluator{nullptr};
        auto tree = _multiLet("x"sv, "A"_cstr, "y"sv, "B"_cstr, "z"_var)._n;
        evaluator.optimize(tree);


        ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
            "Variable [z]\n",
            tree);
    }
    {
        ExpressionConstEval evaluator{nullptr};
        auto tree = _multiLet("x"sv, "A"_cstr, "y"sv, "B"_cstr, _binary("Eq", "x"_var, "y"_var))._n;
        evaluator.optimize(tree);

        ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
            "Const [false]\n",
            tree);
    }
    {
        // inline variables with single references
        ExpressionConstEval evaluator{nullptr};
        auto tree = _multiLet("x"sv,
                              _fn("floor", "v1"_var),
                              "y"sv,
                              _fn("floor", "v2"_var),
                              _binary("Mult", "x"_var, "y"_var))
                        ._n;
        evaluator.optimize(tree);

        ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
            "BinaryOp [Mult]\n"
            "|   FunctionCall [floor]\n"
            "|   Variable [v2]\n"
            "FunctionCall [floor]\n"
            "Variable [v1]\n",
            tree);
    }
    {
        ExpressionConstEval evaluator{nullptr};
        auto tree = _multiLet("x"sv,
                              _fn("floor", "v1"_var),
                              "y"sv,
                              _fn("floor", "v2"_var),
                              "z"sv,
                              _fn("floor", "v3"_var),
                              _binary("Mult", "z"_var, "5"_cint32))
                        ._n;
        evaluator.optimize(tree);

        ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
            "BinaryOp [Mult]\n"
            "|   Const [5]\n"
            "FunctionCall [floor]\n"
            "Variable [v3]\n",
            tree);
    }
    {
        ExpressionConstEval evaluator{nullptr};
        auto tree = _multiLet("x"sv,
                              _fn("floor", "v1"_var),
                              "y"sv,
                              _fn("floor", "v2"_var),
                              "z"sv,
                              _fn("floor", "v3"_var),
                              _binary("Mult", "z"_var, "z"_var))
                        ._n;
        evaluator.optimize(tree);

        ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
            "MultiLet [z]\n"
            "|   BinaryOp [Mult]\n"
            "|   |   Variable [z]\n"
            "|   Variable [z]\n"
            "FunctionCall [floor]\n"
            "Variable [v3]\n",
            tree);
    }
    {
        ExpressionConstEval evaluator{nullptr};
        auto tree = _multiLet("x"sv,
                              _fn("floor", "v1"_var),
                              "y"sv,
                              _fn("floor", "v2"_var),
                              "z"sv,
                              _fn("floor", "v3"_var),
                              _binary("Add",
                                      _binary("Mult", "x"_var, "x"_var),
                                      _binary("Mult", "z"_var, "z"_var)))
                        ._n;
        evaluator.optimize(tree);

        ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
            "MultiLet [x, z]\n"
            "|   |   BinaryOp [Add]\n"
            "|   |   |   BinaryOp [Mult]\n"
            "|   |   |   |   Variable [z]\n"
            "|   |   |   Variable [z]\n"
            "|   |   BinaryOp [Mult]\n"
            "|   |   |   Variable [x]\n"
            "|   |   Variable [x]\n"
            "|   FunctionCall [floor]\n"
            "|   Variable [v3]\n"
            "FunctionCall [floor]\n"
            "Variable [v1]\n",
            tree);
    }
    {
        ExpressionConstEval evaluator{nullptr};
        auto tree =
            _multiLet(
                "x"sv,
                _fn("floor", "v1"_var),
                _multiLet("y"sv, _fn("floor", "v2"_var), _binary("Mult", "1"_cint64, "y"_var)))
                ._n;

        evaluator.optimize(tree);

        ASSERT_EXPLAIN_V2_AUTO(  // NOLINT
            "BinaryOp [Mult]\n"
            "|   FunctionCall [floor]\n"
            "|   Variable [v2]\n"
            "Const [1]\n",
            tree);
    }
}

// The following nullability tests verify that ExpressionConstEval, which performs rewrites and
// simplifications based on the nullability value of expressions, does not change the result of
// the evaluation of And and Or. eval(E) == eval(ExpressionConstEval(E))

TEST_F(AbtToSbeExpression, NonNullableLhsOrTrueConstFold) {
    // E = non-nullable lhs (resolvable variable) || true
    // eval(E) == eval(ExpressionConstEval(E))
    auto tree = _binary("Or", _binary("Gt", "x"_var, "5"_cint32), _cbool(true))._n;
    auto treeConstFold = constFold(tree);

    auto var =
        std::make_pair(ProjectionName{"x"sv}, sbe::value::makeValue(mongo::Value((int32_t)1)));

    auto res = evalExpr(tree, var);
    auto resConstFold = evalExpr(treeConstFold, var);

    assertEqualValues(res, resConstFold);
}

TEST_F(AbtToSbeExpression, NonNullableLhsOrFalseConstFold) {
    // E = non-nullable lhs (resolvable variable) || false
    // eval(E) == eval(ExpressionConstEval(E))
    auto tree = _binary("Or", _binary("Gt", "x"_var, "5"_cint32), _cbool(false))._n;
    auto treeConstFold = constFold(tree);

    auto var =
        std::make_pair(ProjectionName{"x"sv}, sbe::value::makeValue(mongo::Value((int32_t)1)));

    auto res = evalExpr(tree, var);
    auto resConstFold = evalExpr(treeConstFold, var);

    assertEqualValues(res, resConstFold);
}

TEST_F(AbtToSbeExpression, NullableLhsOrTrueConstFold) {
    // E = nullable lhs (Nothing) || true
    // eval(E) == eval(ExpressionConstEval(E))
    auto tree = _binary("Or", _cnothing(), _cbool(true))._n;
    auto treeConstFold = constFold(tree);

    auto var = boost::none;
    auto res = evalExpr(tree, var);
    auto resConstFold = evalExpr(treeConstFold, var);

    assertEqualValues(res, resConstFold);
}

TEST_F(AbtToSbeExpression, NullableLhsOrFalseConstFold) {
    // E = nullable lhs (Nothing) || false
    // eval(E) == eval(ExpressionConstEval(E))
    auto tree = _binary("Or", _cnothing(), _cbool(false))._n;
    auto treeConstFold = constFold(tree);

    auto var = boost::none;
    auto res = evalExpr(tree, var);
    auto resConstFold = evalExpr(treeConstFold, var);

    assertEqualValues(res, resConstFold);
}

TEST_F(AbtToSbeExpression, NonNullableLhsAndFalseConstFold) {
    // E = non-nullable lhs (resolvable variable) && false
    // eval(E) == eval(ExpressionConstEval(E))
    auto tree = _binary("And", _binary("Gt", "x"_var, "5"_cint32), _cbool(false))._n;
    auto treeConstFold = constFold(tree);

    auto var =
        std::make_pair(ProjectionName{"x"sv}, sbe::value::makeValue(mongo::Value((int32_t)1)));
    auto res = evalExpr(tree, var);
    auto resConstFold = evalExpr(treeConstFold, var);

    assertEqualValues(res, resConstFold);
}

TEST_F(AbtToSbeExpression, NonNullableLhsAndTrueConstFold) {
    // E = non-nullable lhs (resolvable variable) && true
    // eval(E) == eval(ExpressionConstEval(E))
    auto tree = _binary("And", _binary("Gt", "x"_var, "5"_cint32), _cbool(true))._n;
    auto treeConstFold = constFold(tree);

    auto var =
        std::make_pair(ProjectionName{"x"sv}, sbe::value::makeValue(mongo::Value((int32_t)1)));
    auto res = evalExpr(tree, var);
    auto resConstFold = evalExpr(treeConstFold, var);

    assertEqualValues(res, resConstFold);
}

TEST_F(AbtToSbeExpression, NullableLhsAndFalseConstFold) {
    // E = nullable lhs (Nothing) && false
    // eval(E) == eval(ExpressionConstEval(E))
    auto tree = _binary("And", _cnothing(), _cbool(false))._n;
    auto treeConstFold = constFold(tree);

    auto var = boost::none;
    auto res = evalExpr(tree, var);
    auto resConstFold = evalExpr(treeConstFold, var);

    assertEqualValues(res, resConstFold);
}

TEST_F(AbtToSbeExpression, NullableLhsAndTrueConstFold) {
    // E = nullable lhs (Nothing) && true
    // eval(E) == eval(ExpressionConstEval(E))
    auto tree = _binary("And", _cnothing(), _cbool(true))._n;
    auto treeConstFold = constFold(tree);

    auto var = boost::none;
    auto res = evalExpr(tree, var);
    auto resConstFold = evalExpr(treeConstFold, var);

    assertEqualValues(res, resConstFold);
}

}  // namespace
}  // namespace mongo::stage_builder
