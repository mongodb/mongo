// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/stage_builder/sbe/sbe_stage_blueprint_makeobj.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/exec/sbe/expressions/sbe_fn_names.h"
#include "mongo/db/exec/sbe/makeobj_spec.h"
#include "mongo/db/exec/sbe/util/debug_print.h"
#include "mongo/db/exec/sbe/values/bson.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/exec/sbe/vm/vm.h"
#include "mongo/db/query/stage_builder/sbe/abt/syntax/expr.h"
#include "mongo/db/query/stage_builder/sbe/gen_helpers.h"
#include "mongo/db/query/stage_builder/sbe/sbe_stage_blueprint_dead_slot_elimination.h"
#include "mongo/db/query/stage_builder/sbe/sbe_stage_lowering.h"
#include "mongo/db/query/stage_builder/sbe/sbexpr.h"
#include "mongo/db/query/stage_builder/sbe/sbexpr_helpers.h"
#include "mongo/db/query/stage_builder/sbe/tests/makeobj_test_helpers.h"
#include "mongo/db/query/stage_builder/sbe/tests/sbe_builder_test_fixture.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/overloaded_visitor.h"
#include "mongo/util/str.h"
#include "mongo/util/uuid.h"

#include <functional>
#include <string>
#include <variant>
#include <vector>

namespace mongo::stage_builder {
namespace {
using makeobj_test::fuse;
using sbe::MakeObjSpec;
using AddArg = MakeObjSpec::AddArg;
using Drop = MakeObjSpec::Drop;
using FieldAction = MakeObjSpec::FieldAction;
using Keep = MakeObjSpec::Keep;
using LambdaArg = MakeObjSpec::LambdaArg;
using SetArg = MakeObjSpec::SetArg;
using Scope = MakeObjSpec::FieldListScope;
using NonObj = MakeObjSpec::NonObjInputBehavior;
using sbe::value::TypeTags;

// Returns 'as' as a vector of actions. FieldAction is move-only, so it can't be listed in an
// initializer list.
template <typename... As>
std::vector<FieldAction> acts(As&&... as) {
    std::vector<FieldAction> v;
    (v.push_back(FieldAction{std::forward<As>(as)}), ...);
    return v;
}

std::unique_ptr<MakeObjSpec> makeSpec(Scope scope,
                                      std::vector<std::string> fields,
                                      std::vector<FieldAction> actions,
                                      NonObj nonObj = NonObj::kNewObj,
                                      boost::optional<int32_t> traversalDepth = 0) {
    return std::make_unique<MakeObjSpec>(
        scope, std::move(fields), std::move(actions), nonObj, traversalDepth);
}

// A SetArg or AddArg action and the expression it writes.
struct WriteSpec {
    enum class Mode { kSet, kAdd };
    Mode mode;
    abt::ABT arg;
};

WriteSpec setArg(abt::ABT arg) {
    return {WriteSpec::Mode::kSet, std::move(arg)};
}

WriteSpec addArg(abt::ABT arg) {
    return {WriteSpec::Mode::kAdd, std::move(arg)};
}

using ActionSpec = std::variant<Keep, Drop, WriteSpec>;

struct FieldSpec {
    std::string name;
    ActionSpec action;
};

// Builds a call listing 'fields' in order.
abt::ABT makeCall(Scope scope,
                  const std::vector<FieldSpec>& fields,
                  const abt::ABT& input,
                  sbe::EFn fn = sbe::EFn::kMakeObj,
                  NonObj nonObj = NonObj::kNewObj,
                  boost::optional<int32_t> traversalDepth = 0) {
    std::vector<std::string> names;
    std::vector<FieldAction> actions;
    abt::ABTVector args;
    for (const auto& field : fields) {
        names.push_back(field.name);
        actions.push_back(std::visit(OverloadedVisitor{[](Keep keep) { return FieldAction{keep}; },
                                                       [](Drop drop) { return FieldAction{drop}; },
                                                       [&](const WriteSpec& write) {
                                                           const size_t argIdx = args.size();
                                                           args.push_back(write.arg);
                                                           return write.mode ==
                                                                   WriteSpec::Mode::kSet
                                                               ? FieldAction{SetArg{argIdx}}
                                                               : FieldAction{AddArg{argIdx}};
                                                       }},
                                     field.action));
    }
    auto spec = makeSpec(scope, std::move(names), std::move(actions), nonObj, traversalDepth);
    auto nodes = abt::makeSeq(
        abt::make<abt::Constant>(TypeTags::makeObjSpec,
                                 sbe::value::bitcastFrom<MakeObjSpec*>(spec.release())),
        input);
    for (auto& arg : args) {
        nodes.push_back(std::move(arg));
    }
    return abt::make<abt::FunctionCall>(fn, std::move(nodes));
}

bool isSlotVariable(const abt::ABT& expr) {
    const auto* var = expr.cast<abt::Variable>();
    return var && SbSlot::fromProjectionName(var->name());
}

// Whether reading 'expr' costs no more than the getField() it replaces: a slot, a constant or a
// field of a slot.
bool isExprCheapToRepeat(const abt::ABT& expr) {
    if (isSlotVariable(expr) || expr.is<abt::Constant>()) {
        return true;
    }
    const auto* call = expr.cast<abt::FunctionCall>();
    return call && call->fn() == sbe::EFn::kGetField && isSlotVariable(call->nodes()[0]) &&
        call->nodes()[1].is<abt::Constant>();
}

// Returns 'v' as the only field of a BSON object, or an empty object if 'v' is Nothing.
BSONObj toBson(const sbe::value::TagValueMaybeOwned& v) {
    BSONObjBuilder bob;
    sbe::bson::appendValueToBsonObj(bob, "", v.tag(), v.value());
    return bob.obj();
}

/**
 * Each case builds a call over slots holding real values and says whether the helper should read
 * 'field' through it.
 *
 * When the helper reads the field, the test shows that the expression it returns is equivalent to
 * getField(<call>, field) by running both. The call's input and arguments are slots registered in
 * the runtime environment with concrete values, so both expressions read exactly the same inputs.
 * The test lowers each expression to an EExpression, compiles it and runs it in the VM, then
 * requires the two results to be the same MQL value: converted to BSON, they must be identical
 * byte for byte. That ignores how SBE represents a value, such as an SBE array versus a BSON
 * array, but not its BSON type or, for an object, the order of its fields.
 */
class SbBlueprintReadFieldThroughMakeObjTest : public GoldenSbeExprBuilderTestFixture {
protected:
    // Whether the helper should read the field through the call.
    enum class Expect { kReads, kDeclines };

    struct Case {
        std::string name;
        std::function<SbExpr()> call;
        std::string field;
        Expect expect;
    };

    SbExprBuilder b() {
        return SbExprBuilder{*_state};
    }

    // Returns a variable reading a new slot that holds 'value'.
    SbExpr slot(sbe::value::TagValueOwned value) {
        auto [tag, val] = value.releaseToRaw();
        return b().makeVariable(_env->registerSlot(tag, val, /*owned=*/true, &_slotIdGenerator));
    }

    SbExpr slot(const BSONObj& obj) {
        return slot(sbe::value::TagValueOwned::fromRaw(makeValue(obj)));
    }

    SbExpr slot(const BSONArray& arr) {
        return slot(sbe::value::TagValueOwned::fromRaw(makeValue(arr)));
    }

    SbExpr slot(int32_t n) {
        return slot(sbe::value::TagValueOwned::numberInt32(n));
    }

    SbExpr spec(std::unique_ptr<MakeObjSpec> s) {
        return b().makeConstant(sbe::value::TagValueOwned::fromRaw(
            TypeTags::makeObjSpec, sbe::value::bitcastFrom<MakeObjSpec*>(s.release())));
    }

    SbExpr getField(SbExpr obj, std::string_view field) {
        return b().makeFunction(sbe::EFn::kGetField, std::move(obj), b().makeStrConstant(field));
    }

    sbe::value::TagValueMaybeOwned evaluate(SbExpr expr) {
        auto eexpr = expr.lower(*_state);
        sbe::vm::CodeFragment code = eexpr->compileDirect(_env.ctx);
        sbe::vm::ByteCode vm;
        return vm.run(&code);
    }

    void run(std::vector<Case> cases, bool legacySets = false) {
        for (auto fn : {sbe::EFn::kMakeObj, sbe::EFn::kMakeBsonObj}) {
            if (legacySets && fn == sbe::EFn::kMakeBsonObj) {
                continue;
            }
            _makeObjFn = fn;
            for (auto& c : cases) {
                auto call = c.call().extractABT();
                auto read = readFieldThroughMakeObj(call, c.field);
                ASSERT_EQ(read.has_value(), c.expect == Expect::kReads) << c.name;
                if (!read) {
                    continue;
                }
                ASSERT_TRUE(isExprCheapToRepeat(*read)) << c.name;

                auto expected = toBson(evaluate(getField(SbExpr{abt::ABT{call}}, c.field)));
                auto actual = toBson(evaluate(SbExpr{std::move(*read)}));
                ASSERT_TRUE(expected.binaryEqual(actual))
                    << c.name << ": expected " << expected << ", got " << actual;
            }
        }
    }

    SbExpr makeObj(std::unique_ptr<MakeObjSpec> s, SbExpr input) {
        return b().makeFunction(_makeObjFn, spec(std::move(s)), std::move(input));
    }

    SbExpr makeObj(std::unique_ptr<MakeObjSpec> s, SbExpr input, SbExpr arg) {
        return b().makeFunction(_makeObjFn, spec(std::move(s)), std::move(input), std::move(arg));
    }

    const BSONObj doc = BSON("a" << 1 << "b" << BSON_ARRAY(1 << 2));
    sbe::EFn _makeObjFn = sbe::EFn::kMakeObj;
};

TEST_F(SbBlueprintReadFieldThroughMakeObjTest, KeptAndDroppedFields) {
    auto keepA = [] {
        return makeSpec(Scope::kOpen, {"a"}, acts(Keep{}));
    };
    run({
        {"kept field", [&] { return makeObj(keepA(), slot(doc)); }, "a", Expect::kReads},
        {"unlisted field of an open spec",
         [&] { return makeObj(keepA(), slot(doc)); },
         "b",
         Expect::kReads},
        {"kept field the input lacks",
         [&] { return makeObj(keepA(), slot(doc)); },
         "z",
         Expect::kReads},
        {"dropped field",
         [&] { return makeObj(makeSpec(Scope::kOpen, {"a"}, acts(Drop{})), slot(doc)); },
         "a",
         Expect::kReads},
        {"unlisted field of a closed spec",
         [&] { return makeObj(makeSpec(Scope::kClosed, {"a"}, acts(Keep{})), slot(doc)); },
         "b",
         Expect::kReads},
        // Reading the field from the input would evaluate the input again.
        {"kept field of an input that isn't a slot",
         [&] { return makeObj(keepA(), getField(slot(BSON("sub" << doc)), "sub")); },
         "a",
         Expect::kDeclines},
    });
}

TEST_F(SbBlueprintReadFieldThroughMakeObjTest, SetAndAddedFields) {
    auto setC = [](NonObj nonObj = NonObj::kNewObj, boost::optional<int32_t> depth = 0) {
        return makeSpec(Scope::kOpen, {"c"}, acts(SetArg{0}), nonObj, depth);
    };
    run({
        {"set field", [&] { return makeObj(setC(), slot(doc), slot(7)); }, "c", Expect::kReads},
        {"added field",
         [&] {
             return makeObj(makeSpec(Scope::kClosed, {"c"}, acts(AddArg{0})),
                            slot(doc),
                            b().makeInt32Constant(7));
         },
         "c",
         Expect::kReads},
        {"set field over a scalar input",
         [&] { return makeObj(setC(), slot(5), slot(7)); },
         "c",
         Expect::kReads},
        {"added field over an array input",
         [&] {
             return makeObj(makeSpec(Scope::kOpen, {"c"}, acts(MakeObjSpec::AddArg{0})),
                            slot(BSON_ARRAY(doc)),
                            slot(7));
         },
         "c",
         Expect::kReads},
        {"set field over a missing input",
         [&] { return makeObj(setC(), slot(sbe::value::TagValueOwned::nothing()), slot(7)); },
         "c",
         Expect::kReads},
        {"set field with a missing argument",
         [&] { return makeObj(setC(), slot(BSON("c" << 5)), b().makeNothingConstant()); },
         "c",
         Expect::kReads},
        {"non-object input that makes the result Nothing",
         [&] { return makeObj(setC(NonObj::kReturnNothing), slot(5), slot(7)); },
         "c",
         Expect::kDeclines},
        {"spec that returns the non-object input unchanged",
         [&] { return makeObj(setC(NonObj::kReturnInput), slot(5), slot(7)); },
         "c",
         Expect::kDeclines},
        // A spec that traverses arrays turns an array input into an array of objects.
        {"array input with positive traversal depth",
         [&] { return makeObj(setC(NonObj::kNewObj, 1), slot(BSON_ARRAY(doc)), slot(7)); },
         "c",
         Expect::kDeclines},
        {"array input with unlimited traversal depth",
         [&] {
             return makeObj(setC(NonObj::kNewObj, boost::none), slot(BSON_ARRAY(doc)), slot(7));
         },
         "c",
         Expect::kDeclines},
        // Reading the argument would evaluate it again.
        {"argument that isn't a slot or a constant",
         [&] { return makeObj(setC(), slot(doc), getField(slot(doc), "a")); },
         "c",
         Expect::kDeclines},
    });
}

TEST_F(SbBlueprintReadFieldThroughMakeObjTest, ArrayValues) {
    run({
        {"array-valued argument",
         [&] {
             return makeObj(makeSpec(Scope::kOpen, {"c"}, acts(MakeObjSpec::SetArg{0})),
                            slot(doc),
                            slot(BSON_ARRAY(1 << BSON("a" << 2))));
         },
         "c",
         Expect::kReads},
        {"kept array field of an SBE object",
         [&] {
             auto array = sbe::value::TagValueOwned::array();
             sbe::value::getArrayView(array.value())
                 ->push_back(sbe::value::TagValueOwned::numberInt32(1));
             auto obj = sbe::value::TagValueOwned::fromRaw(sbe::value::makeNewObject());
             sbe::value::getObjectView(obj.value())->push_back("a", std::move(array));
             return makeObj(makeSpec(Scope::kOpen, {"a"}, acts(MakeObjSpec::Keep{})),
                            slot(std::move(obj)));
         },
         "a",
         Expect::kReads},
    });
}

TEST_F(SbBlueprintReadFieldThroughMakeObjTest, SetValues) {
    // Legacy makeObj() preserves ArraySet values. makeBsonObj() cannot be rewritten in this mode.
    unittest::ServerParameterGuard flag("featureFlagSbeArraySetExpressions", false);
    auto arraySetOf = [](int32_t n) {
        auto set = sbe::value::TagValueOwned::fromRaw(sbe::value::makeNewArraySet());
        sbe::value::getArraySetView(set.value())
            ->push_back(sbe::value::TagValueOwned::numberInt32(n));
        return set;
    };
    run(
        {
            {"set-valued argument",
             [&] {
                 return makeObj(makeSpec(Scope::kOpen, {"c"}, acts(MakeObjSpec::SetArg{0})),
                                slot(doc),
                                slot(arraySetOf(1)));
             },
             "c",
             Expect::kReads},
            {"kept set field of an SBE object",
             [&] {
                 auto obj = sbe::value::TagValueOwned::fromRaw(sbe::value::makeNewObject());
                 sbe::value::getObjectView(obj.value())->push_back("a", arraySetOf(1));
                 return makeObj(makeSpec(Scope::kOpen, {"a"}, acts(MakeObjSpec::Keep{})),
                                slot(std::move(obj)));
             },
             "a",
             Expect::kReads},
        },
        true);
}

// The helper gives up on anything it would have to evaluate or interpret itself to read the field:
// LambdaArg actions, which run a lambda over the input's field; nested MakeObj actions, which build
// a sub-object from it; and calls that aren't object builders at all.
// A rewrite then leaves getField() of the call as it is.
TEST_F(SbBlueprintReadFieldThroughMakeObjTest, CallsThatAreNotRead) {
    run({
        {"lambda field",
         [&] {
             auto frameId = _state->frameId();
             return makeObj(makeSpec(Scope::kOpen, {"a"}, acts(LambdaArg{0, false})),
                            slot(doc),
                            b().makeLocalLambda(frameId, b().makeVariable(SbVar{frameId, 0})));
         },
         "a",
         Expect::kDeclines},
        {"nested object field",
         [&] {
             return makeObj(
                 makeSpec(Scope::kOpen, {"a"}, acts(makeSpec(Scope::kClosed, {"b"}, acts(Keep{})))),
                 slot(doc));
         },
         "a",
         Expect::kDeclines},
        {"not a makeObj() call", [&] { return getField(slot(doc), "a"); }, "a", Expect::kDeclines},
        {"newObj() call",
         [&] { return b().makeFunction(sbe::EFn::kNewObj, b().makeStrConstant("a"), slot(7)); },
         "a",
         Expect::kDeclines},
    });
}

TEST_F(SbBlueprintReadFieldThroughMakeObjTest, DeclinesBsonWithoutArraySetExpressions) {
    unittest::ServerParameterGuard flag("featureFlagSbeArraySetExpressions", false);
    _makeObjFn = sbe::EFn::kMakeBsonObj;
    auto call =
        makeObj(makeSpec(Scope::kOpen, {"c"}, acts(MakeObjSpec::SetArg{0})), slot(doc), slot(1))
            .extractABT();
    ASSERT_FALSE(readFieldThroughMakeObj(call, "c"));
}

class SbBlueprintMakeObjRewriteTest : public SbBlueprintReadFieldThroughMakeObjTest {
protected:
    struct Plan {
        SbStage root;
        sbe::value::SlotVector liveSlots;
    };

    SbBlueprintRewriteResult rewrite(SbStage root,
                                     const sbe::value::SlotVector& liveSlots,
                                     boost::optional<size_t> budget = boost::none) {
        auto& blueprint = _state->blueprint();
        auto usage = SbBlueprintSlotUsage::build(blueprint, root.idx(), liveSlots);
        SbBlueprintRewriteRules rules;
        rules.push_back(makeDeadSlotEliminationRule());
        rules.push_back(makeReadFieldThroughMakeObjRule());
        auto result = runSbeBlueprintRewrites(
            _state->opCtx, &blueprint, &usage, root.release(), rules, budget.value_or(100));
        if (budget) {
            ASSERT_EQ(result.firings, *budget);
        } else {
            ASSERT_TRUE(result.converged);
        }
        ASSERT_TRUE(usage == SbBlueprintSlotUsage::build(blueprint, result.root, liveSlots));
        return result;
    }

    const SbBlueprintProject& projectAt(SbBlueprintNodeIdx idx) {
        return std::get<SbBlueprintProject>(_state->blueprint()[idx]);
    }

    void runGoldenTest(const std::function<Plan(SbBuilder&)>& build) {
        auto buildPlan = [&] {
            _slotIdGenerator = sbe::value::SlotIdGenerator{};
            _frameIdGenerator = sbe::value::FrameIdGenerator{};
            SbBuilder builder{*_state, 1};
            return build(builder);
        };

        _gctx->printTestHeader(unittest::GoldenTestContext::HeaderFormat::Text);
        auto& out = _gctx->outStream();
        auto before = buildPlan();
        out << "Live slots:";
        for (auto slotId : before.liveSlots) {
            out << " s" << slotId;
        }
        out << "\n\nBefore:\n" << printPlan(before.root.release()) << '\n';

        auto plan = buildPlan();
        auto full = rewrite(std::move(plan.root), plan.liveSlots);
        ASSERT_GT(full.firings, 0U);
        auto finalPlan = printPlan(full.root);
        for (size_t budget = 1; budget < full.firings; ++budget) {
            auto partialPlan = buildPlan();
            auto partial = rewrite(std::move(partialPlan.root), partialPlan.liveSlots, budget);
            out << "\nAfter firing " << budget << ":\n" << printPlan(partial.root) << '\n';
        }
        out << "\nAfter firing " << full.firings << ":\n" << finalPlan << '\n';
        _gctx->verifyOutput();
    }

    const UUID _uuid = UUID::gen();

private:
    std::string printPlan(SbBlueprintNodeIdx root) {
        auto stage = lowerSbeBlueprint(_state->blueprint(), root, *_state);
        sbe::DebugPrintInfo info{};
        return replaceUuid(sbe::DebugPrinter().print(*stage, info), _uuid);
    }
};

TEST_F(SbBlueprintMakeObjRewriteTest, RemovesObjectAfterRewritingNestedReads) {
    SbBuilder builder{*_state, 1};
    auto scan = builder.makeCoScan(1);
    auto scanIdx = scan.idx();
    auto input = slot(doc).toSlot();
    auto [producer, objects] = builder.makeProject(
        std::move(scan), makeObj(makeSpec(Scope::kOpen, {"b"}, acts(MakeObjSpec::Drop{})), input));
    auto producerIdx = producer.idx();
    auto [consumer, outputs] = builder.makeProject(std::move(producer),
                                                   b().makeBinaryOp(abt::Operations::Add,
                                                                    getField(objects[0], "a"),
                                                                    getField(objects[0], "a")),
                                                   getField(objects[0], "b"));

    const auto result = rewrite(std::move(consumer), {outputs[0].getId(), outputs[1].getId()});
    ASSERT_TRUE(std::holds_alternative<SbBlueprintLowered>(_state->blueprint()[producerIdx]));
    ASSERT_EQ(projectAt(result.root).child.value, scanIdx.value);

    auto lowered = lowerSbeBlueprint(_state->blueprint(), result.root, *_state);
    auto accessors =
        prepareTree(&_env.ctx, lowered.get(), {outputs[0].getId(), outputs[1].getId()});
    lowered->open(false);
    ASSERT_EQ(lowered->getNext(), sbe::PlanState::ADVANCED);
    auto [sumTag, sumVal] = accessors[0]->getViewOfValue();
    ASSERT_EQ(sumTag, TypeTags::NumberInt32);
    ASSERT_EQ(sbe::value::bitcastTo<int32_t>(sumVal), 2);
    ASSERT_EQ(accessors[1]->getViewOfValue().tag, TypeTags::Nothing);
    ASSERT_EQ(lowered->getNext(), sbe::PlanState::IS_EOF);
    lowered->close();
}

TEST_F(SbBlueprintMakeObjRewriteTest, DoesNotRewriteFiltersOrSkipThem) {
    SbBuilder builder{*_state, 1};
    auto [producer, objects] = builder.makeProject(
        builder.makeCoScan(1),
        makeObj(makeSpec(Scope::kOpen, {"a"}, acts(MakeObjSpec::Keep{})), slot(doc)));
    auto filter = builder.makeFilter(
        std::move(producer), b().makeFunction(sbe::EFn::kExists, getField(objects[0], "a")));
    auto [consumer, outputs] = builder.makeProject(std::move(filter), getField(objects[0], "a"));

    ASSERT_EQ(rewrite(std::move(consumer), {outputs[0].getId()}).firings, 0U);
}

TEST_F(SbBlueprintMakeObjRewriteTest, StackedObjectsAreRemovedOneAtATime) {
    runGoldenTest([&](SbBuilder& builder) {
        auto [scan, record, recordId, scanFields] = builder.makeScan(_uuid, DatabaseName::kAdmin);
        auto drop = [&](SbSlot input, std::string field) {
            return makeObj(makeSpec(Scope::kOpen, {std::move(field)}, acts(MakeObjSpec::Drop{})),
                           input);
        };
        auto [inner, innerObjects] = builder.makeProject(std::move(scan), drop(record, "x"));
        auto [outer, outerObjects] =
            builder.makeProject(std::move(inner), drop(innerObjects[0], "y"));
        auto [root, outputs] = builder.makeProject(
            std::move(outer), getField(outerObjects[0], "a"), getField(outerObjects[0], "x"));
        return Plan{std::move(root), {outputs[0].getId(), outputs[1].getId()}};
    });
}

TEST_F(SbBlueprintMakeObjRewriteTest, NewObjAllowsArgumentSubstitution) {
    runGoldenTest([&](SbBuilder& builder) {
        auto [scan, record, recordId, fields] =
            builder.makeScan(_uuid, DatabaseName::kAdmin, true, {"input", "replacement"});
        auto set = [&](SbSlot input) {
            return makeObj(
                makeSpec(Scope::kOpen, {"a"}, acts(MakeObjSpec::SetArg{0})), input, fields[1]);
        };
        auto [producer, objects] =
            builder.makeProject(std::move(scan), set(record), set(fields[0]));
        auto [root, outputs] = builder.makeProject(
            std::move(producer), getField(objects[0], "a"), getField(objects[1], "a"));
        return Plan{std::move(root), {outputs[0].getId(), outputs[1].getId()}};
    });
}

using SbBlueprintReadFieldThroughMakeObjDeathTest = SbBlueprintReadFieldThroughMakeObjTest;

DEATH_TEST_F(SbBlueprintReadFieldThroughMakeObjDeathTest,
             CallMissingAnArgumentItsSpecRefersTo,
             "13888800") {
    auto call = makeObj(makeSpec(Scope::kOpen, {"c"}, acts(SetArg{0})), slot(doc)).extractABT();
    readFieldThroughMakeObj(call, "c");
}

// Reuse the existing slot registration and VM evaluation helpers.
class SbBlueprintFuseMakeObjTest : public SbBlueprintReadFieldThroughMakeObjTest {
protected:
    abt::ABT call(std::unique_ptr<MakeObjSpec> s,
                  SbExpr input,
                  SbExpr::Vector args = {},
                  sbe::EFn fn = sbe::EFn::kMakeObj) {
        auto nodes = SbExpr::makeSeq(spec(std::move(s)), std::move(input));
        for (auto& arg : args) {
            nodes.push_back(std::move(arg));
        }
        return b().makeFunction(fn, std::move(nodes)).extractABT();
    }

    abt::ABT constant(int32_t value) {
        return b().makeInt32Constant(value).extractABT();
    }

    template <typename T>
    abt::ABT slotExpr(const T& value) {
        return slot(value).extractABT();
    }

    void checkFuses(const std::vector<abt::ABT>& calls) {
        auto fused = fuse(calls);
        ASSERT_TRUE(fused);
        const auto* fusedCall = fused->cast<abt::FunctionCall>();
        ASSERT_TRUE(fusedCall);
        ASSERT_EQ(fusedCall->fn(), calls.back().cast<abt::FunctionCall>()->fn());
        ASSERT_TRUE(fusedCall->nodes()[MakeObjSpec::kInputArgPos] ==
                    calls.front().cast<abt::FunctionCall>()->nodes()[MakeObjSpec::kInputArgPos]);
        const auto [tag, val] = fusedCall->nodes()[0].cast<abt::Constant>()->get();
        ASSERT_EQ(tag, TypeTags::makeObjSpec);
        ASSERT_EQ(fusedCall->nodes().size(),
                  MakeObjSpec::actionArgPos(sbe::value::getMakeObjSpecView(val)->totalNumArgs));

        auto expected = toBson(evaluate(SbExpr{makeobj_test::nestCalls(calls)}));
        auto actual = toBson(evaluate(SbExpr{std::move(*fused)}));
        ASSERT_TRUE(expected.binaryEqual(actual)) << "expected " << expected << ", got " << actual;
    }

    void checkDeclines(const std::vector<abt::ABT>& calls) {
        ASSERT_FALSE(fuse(calls));
    }
};

TEST_F(SbBlueprintFuseMakeObjTest, ExhaustiveOneFieldPairs) {
    // Each entry lists f with one action, or leaves it unlisted.
    auto fieldLists = [&](int32_t value) {
        return std::vector<std::vector<FieldSpec>>{{{"f", Keep{}}},
                                                   {{"f", Drop{}}},
                                                   {{"f", setArg(constant(value))}},
                                                   {{"f", addArg(constant(value))}},
                                                   {}};
    };
    for (auto beforeScope : {Scope::kOpen, Scope::kClosed}) {
        for (auto afterScope : {Scope::kOpen, Scope::kClosed}) {
            for (const auto& before : fieldLists(10)) {
                for (const auto& after : fieldLists(20)) {
                    for (const auto& doc : {BSON("before" << 1 << "f" << 2 << "after" << 3),
                                            BSON("before" << 1 << "after" << 3)}) {
                        auto input = slotExpr(doc);
                        checkFuses({makeCall(beforeScope, before, input),
                                    makeCall(afterScope, after, input, sbe::EFn::kMakeBsonObj)});
                    }
                }
            }
        }
    }
}

TEST_F(SbBlueprintFuseMakeObjTest, SurvivingWritesAreRenumbered) {
    // a, b and c use permuted argument indexes. The closed projection drops b, so the fused call
    // passes only the arguments for a and c, renumbered.
    auto input = slot(BSONObj{});
    std::vector<abt::ABT> calls;
    calls.push_back(
        call(makeSpec(Scope::kOpen, {"a", "b", "c"}, acts(SetArg{2}, SetArg{0}, AddArg{1})),
             input.clone(),
             SbExpr::makeSeq(slot(10), slot(20), slot(30))));
    calls.push_back(call(makeSpec(Scope::kClosed, {"c", "a"}, acts(Keep{}, Keep{})),
                         input.clone(),
                         {},
                         sbe::EFn::kMakeBsonObj));
    checkFuses(calls);
}

TEST_F(SbBlueprintFuseMakeObjTest, SetKeepsPlaceAndAddMovesToEnd) {
    auto writes = [&](int32_t value) {
        return std::vector<ActionSpec>{setArg(constant(value)), addArg(constant(value))};
    };
    for (const auto& before : writes(10)) {
        for (const auto& after : writes(30)) {
            for (const auto& doc : {BSON("a" << 0 << "input" << 1), BSON("input" << 1)}) {
                auto input = slotExpr(doc);
                // Set retains a's earlier position before b. Add moves a after b, then c appends.
                checkFuses(
                    {makeCall(Scope::kOpen, {{"a", before}, {"b", setArg(constant(20))}}, input),
                     makeCall(Scope::kOpen,
                              {{"a", after}, {"c", setArg(constant(40))}},
                              input,
                              sbe::EFn::kMakeBsonObj)});
            }
        }
    }
}

TEST_F(SbBlueprintFuseMakeObjTest, FusedCallWithDroppedWriteCanBeReadThrough) {
    auto input = slotExpr(BSON("input" << 1));
    auto fused = fuse({makeCall(Scope::kOpen,
                                {{"dead", setArg(constant(10))}, {"kept", setArg(constant(20))}},
                                input),
                       makeCall(Scope::kOpen, {{"dead", Drop{}}}, input)});
    ASSERT_TRUE(fused);
    // Read-through requires exactly the argument count described by the fused spec.
    auto read = readFieldThroughMakeObj(*fused, "kept");
    ASSERT_TRUE(read);
    ASSERT_EQ(read->cast<abt::Constant>()->getValueInt32(), 20);
}

TEST_F(SbBlueprintFuseMakeObjTest, SharedAndUnusedArgumentIndexes) {
    // a and b share argument 0, and argument 1 is unused.
    auto input = slot(BSONObj{});
    std::vector<abt::ABT> calls;
    calls.push_back(call(makeSpec(Scope::kOpen, {"a", "b"}, acts(SetArg{0}, AddArg{0})),
                         input.clone(),
                         SbExpr::makeSeq(b().makeInt32Constant(10), b().makeInt32Constant(999))));
    calls.push_back(makeCall(Scope::kOpen, {}, input.extractABT()));
    checkFuses(calls);
}

TEST_F(SbBlueprintFuseMakeObjTest, DefaultActionsAreNotListed) {
    // Leaving out default actions only makes the fused spec easier to read.
    // The closed call drops b, and Drop is the closed scope's default, so nothing is listed.
    auto input = slotExpr(BSONObj{});
    auto fused = fuse({makeCall(Scope::kOpen, {{"b", setArg(constant(1))}}, input),
                       makeCall(Scope::kClosed, {}, input)});
    ASSERT_TRUE(fused);
    const auto [tag, val] = fused->cast<abt::FunctionCall>()
                                ->nodes()[MakeObjSpec::kSpecArgPos]
                                .cast<abt::Constant>()
                                ->get();
    ASSERT_EQ(sbe::value::getMakeObjSpecView(val)->fields.size(), 0u);
}

TEST_F(SbBlueprintFuseMakeObjTest, SetOrAddNothingBecomesDrop) {
    auto input = slotExpr(BSON("f" << 1 << "after" << 2));
    auto nothing = b().makeNothingConstant().extractABT();
    for (const auto& write : {setArg(nothing), addArg(nothing)}) {
        checkFuses(
            {makeCall(Scope::kOpen, {{"f", write}}, input),
             makeCall(Scope::kOpen, {{"f", setArg(slotExpr(7))}}, input, sbe::EFn::kMakeBsonObj)});
    }
}

TEST_F(SbBlueprintFuseMakeObjTest, SetAfterSlotWriteIsDeclined) {
    // If the slot held Nothing, the earlier write would remove f and the later Set would append it.
    auto input = slotExpr(BSON("f" << 1 << "after" << 2));
    auto value = slotExpr(3);
    for (const auto& write : {setArg(value), addArg(value)}) {
        checkDeclines({makeCall(Scope::kOpen, {{"f", write}}, input),
                       makeCall(Scope::kOpen, {{"f", setArg(constant(7))}}, input)});
    }
}

TEST_F(SbBlueprintFuseMakeObjTest, UnsupportedCallsAreDeclined) {
    struct Unsupported {
        std::string reason;
        std::function<abt::ABT()> call;
    };
    std::vector<Unsupported> unsupported = {
        {"an earlier call may return Nothing instead of an object",
         [&] {
             return makeCall(
                 Scope::kOpen, {}, slotExpr(doc), sbe::EFn::kMakeObj, NonObj::kReturnNothing);
         }},
        {"an earlier call may pass through a non-object input",
         [&] {
             return makeCall(
                 Scope::kOpen, {}, slotExpr(doc), sbe::EFn::kMakeObj, NonObj::kReturnInput);
         }},
        {"traversing an input array can produce an array rather than an object",
         [&] {
             return makeCall(
                 Scope::kOpen, {}, slotExpr(doc), sbe::EFn::kMakeObj, NonObj::kNewObj, 1);
         }},
        {"unlimited traversal can produce an array rather than an object",
         [&] {
             return makeCall(
                 Scope::kOpen, {}, slotExpr(doc), sbe::EFn::kMakeObj, NonObj::kNewObj, boost::none);
         }},
        {"removing an earlier BSON conversion can change the values stored in the result",
         [&] {
             return makeCall(Scope::kOpen, {}, slotExpr(doc), sbe::EFn::kMakeBsonObj);
         }},
        {"LambdaArg requires composing lambda evaluation",
         [&] {
             auto frame = _state->frameId();
             return call(
                 makeSpec(Scope::kOpen, {"f"}, acts(LambdaArg{0, false})),
                 slot(doc),
                 SbExpr::makeSeq(b().makeLocalLambda(frame, b().makeVariable(SbVar{frame, 0}))));
         }},
        {"nested MakeObj actions are not flat",
         [&] {
             return call(makeSpec(Scope::kOpen, {"f"}, acts(makeSpec(Scope::kClosed, {}, {}))),
                         slot(doc));
         }},
        {"fusion would move the evaluation of an expression argument",
         [&] {
             return makeCall(Scope::kOpen,
                             {{"f", setArg(getField(slot(doc), "a").extractABT())}},
                             slotExpr(doc));
         }},
        {"a slot-valued spec cannot be composed at compile time",
         [&] {
             return b().makeFunction(sbe::EFn::kMakeObj, slot(1), slot(doc)).extractABT();
         }},
        {"a getField call is not an object-building call",
         [&] {
             return getField(slot(doc), "a").extractABT();
         }},
    };
    for (const auto& c : unsupported) {
        ASSERT_FALSE(fuse({c.call(), makeCall(Scope::kOpen, {}, slotExpr(doc))})) << c.reason;
    }
    ASSERT_FALSE(fuse({})) << "an empty chain has no call to fuse";
    ASSERT_FALSE(fuse({makeCall(Scope::kOpen, {}, slotExpr(doc))}))
        << "a single call has nothing to fuse";
}

using SbBlueprintFuseMakeObjDeathTest = SbBlueprintFuseMakeObjTest;

DEATH_TEST_F(SbBlueprintFuseMakeObjDeathTest, MissingArgument, "13888801") {
    fuse({call(makeSpec(Scope::kOpen, {"f"}, acts(SetArg{0})), slot(doc)),
          makeCall(Scope::kOpen, {}, slotExpr(doc))});
}

#if defined(MONGO_CONFIG_DEBUG_BUILD)
DEATH_TEST_F(SbBlueprintFuseMakeObjDeathTest, InvalidArgumentIndex, "spec->validate()") {
    fuse({call(makeSpec(Scope::kOpen, {"f"}, acts(SetArg{1})), slot(doc), SbExpr::makeSeq(slot(1))),
          makeCall(Scope::kOpen, {}, slotExpr(doc))});
}
#endif
}  // namespace
}  // namespace mongo::stage_builder
