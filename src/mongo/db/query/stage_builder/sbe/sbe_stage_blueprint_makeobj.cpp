// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/stage_builder/sbe/sbe_stage_blueprint_makeobj.h"

#include "mongo/db/exec/sbe/expressions/sbe_fn_names.h"
#include "mongo/db/exec/sbe/makeobj_spec.h"
#include "mongo/db/query/algebra/operator.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/query/stage_builder/sbe/abt/reference_tracker.h"
#include "mongo/db/query/stage_builder/sbe/abt/syntax/expr.h"
#include "mongo/db/query/stage_builder/sbe/sbexpr.h"
#include "mongo/db/query/stage_builder/sbe/value_lifetime.h"
#include "mongo/util/string_map.h"

#include <algorithm>
#include <memory>
#include <utility>
#include <variant>
#include <vector>

#include <absl/container/flat_hash_map.h>

namespace mongo::stage_builder {
namespace {
using sbe::MakeObjSpec;

// Recognize runtime slot variables, excluding local variables and other projection names.
boost::optional<SbSlot> asSlotVariable(const abt::ABT& expr) {
    const auto* var = expr.cast<abt::Variable>();
    return var ? SbSlot::fromProjectionName(var->name()) : boost::none;
}

// Identify arguments that can move to the fused call without moving expression evaluation.
bool isSlotOrConstant(const abt::ABT& expr) {
    return asSlotVariable(expr) || expr.is<abt::Constant>();
}

struct MakeObjCallView {
    const abt::FunctionCall* call;
    const MakeObjSpec* spec;
};

// Extract a call and constant spec when fusion supports their function, actions and arguments.
// Calls before the last must produce objects without traversal.
boost::optional<MakeObjCallView> getFusableMakeObjCall(const abt::ABT* expr, bool isLast) {
    const auto* call = expr ? expr->cast<abt::FunctionCall>() : nullptr;
    // Only the last call may be makeBsonObj(). For now, earlier makeBsonObj() calls are declined
    // because their conversion can change ArraySet values (TODO SERVER-139018).
    if (!call ||
        (call->fn() != sbe::EFn::kMakeObj && !(isLast && call->fn() == sbe::EFn::kMakeBsonObj)) ||
        call->nodes().size() < MakeObjSpec::kFirstActionArgPos) {
        return boost::none;
    }
    const auto* constant = call->nodes()[MakeObjSpec::kSpecArgPos].cast<abt::Constant>();
    if (!constant) {
        return boost::none;
    }
    const auto [tag, val] = constant->get();
    if (tag != sbe::value::TypeTags::makeObjSpec) {
        return boost::none;
    }
    const auto* spec = sbe::value::getMakeObjSpecView(val);
    dassert(spec->validate());
    tassert(13888801,
            "Expected a makeObj() call to pass exactly the arguments described by its spec",
            call->nodes().size() == MakeObjSpec::actionArgPos(spec->totalNumArgs));
    if (!isLast &&
        (spec->nonObjInputBehavior != MakeObjSpec::NonObjInputBehavior::kNewObj ||
         spec->traversalDepth != 0)) {
        return boost::none;
    }
    for (const auto& action : spec->actions) {
        if (action.isLambdaArg() || action.isMakeObj()) {
            return boost::none;
        }
    }
    for (size_t i = MakeObjSpec::kFirstActionArgPos; i < call->nodes().size(); ++i) {
        if (!isSlotOrConstant(call->nodes()[i])) {
            return boost::none;
        }
    }
    return MakeObjCallView{call, spec};
}

/**
 * Accumulates a chain of flat makeObj transformations.
 * Callers should call apply() on each call in execution order, then finish() if every call was
 * accepted.
 */
class MakeObjFusion {
    using ActionType = MakeObjSpec::ActionType;
    using FieldAction = MakeObjSpec::FieldAction;
    using Scope = MakeObjSpec::FieldListScope;

    // A field action with a borrowed argument expression for writes.
    struct AccumulatedAction {
        ActionType type;
        const abt::ABT* argument = nullptr;
    };

    // The effect on append order. SetArg still replaces present input fields in place.
    enum class PositionEffect { kKeepPlace, kMoveToEnd };

    // A composed action and its effect on field order.
    struct ComposedAction {
        AccumulatedAction action;
        PositionEffect positionEffect;
    };

    // An accumulated field action and its append-order key.
    struct Field {
        AccumulatedAction action;
        size_t order;
    };

public:
    /**
     * Composes the next call in the chain. Returns false if fusion is unsupported.
     */
    bool apply(const MakeObjCallView& call);

    /**
     * Builds one fused call from the accepted chain.
     */
    abt::ABT finish(const abt::ABT& input, sbe::EFn fn);

private:
    static AccumulatedAction resolveAction(const FieldAction& action,
                                           const abt::FunctionCall& call);

    static ComposedAction composeActionTypes(ActionType current, ActionType incoming);

    static boost::optional<ComposedAction> composeAction(const AccumulatedAction& current,
                                                         AccumulatedAction incoming);

    FieldAction buildAction(const AccumulatedAction& action, abt::ABTVector& args) const;

    // Accumulated actions and append-order keys indexed by field name.
    StringMap<Field> _fields;
    // The next key for a new field or a field moved to the end.
    size_t _nextOrder = 0;
    // The scope governing fields absent from _fields.
    Scope _scope = Scope::kOpen;
};

bool MakeObjFusion::apply(const MakeObjCallView& call) {
    const auto& spec = *call.spec;
    const bool closed = spec.fieldsScopeIsClosed();
    // A closed call drops every field it doesn't list, so its result starts from an empty table.
    // Fields it drops are left out too, since Drop is the closed scope's default.
    StringMap<Field> closedFields;
    auto& result = closed ? closedFields : _fields;
    for (size_t i = 0; i < spec.fields.size(); ++i) {
        const auto& name = spec.fields[i];
        auto it = _fields.find(name);
        auto field = it != _fields.end()
            ? it->second
            : Field{AccumulatedAction{MakeObjSpec::getDefaultAction(_scope).type()}, _nextOrder++};
        const auto incoming = resolveAction(spec.getAction(i), *call.call);
        auto composed = composeAction(field.action, incoming);
        if (!composed) {
            return false;
        }
        if (closed && composed->action.type == ActionType::kDrop) {
            continue;
        }
        if (composed->positionEffect == PositionEffect::kMoveToEnd) {
            field.order = _nextOrder++;
        }
        field.action = composed->action;
        result[name] = field;
    }
    if (closed) {
        _fields = std::move(closedFields);
        _scope = Scope::kClosed;
    }
    return true;
}

abt::ABT MakeObjFusion::finish(const abt::ABT& input, sbe::EFn fn) {
    // A named field ready for ordering and emission.
    struct OrderedField {
        std::string name;
        AccumulatedAction action;
        size_t order;
    };
    std::vector<OrderedField> ordered;
    ordered.reserve(_fields.size());
    const auto defaultType = MakeObjSpec::getDefaultAction(_scope).type();
    for (const auto& [name, field] : _fields) {
        // An unlisted field already gets the scope's default action.
        if (field.action.type != defaultType) {
            ordered.push_back({name, field.action, field.order});
        }
    }
    // Mandatory fields append in spec order. The keys capture their positions after all
    // compositions.
    std::sort(ordered.begin(), ordered.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.order < rhs.order;
    });

    std::vector<std::string> names;
    std::vector<FieldAction> actions;
    abt::ABTVector args;
    names.reserve(ordered.size());
    actions.reserve(ordered.size());
    for (auto& field : ordered) {
        names.push_back(std::move(field.name));
        actions.push_back(buildAction(field.action, args));
    }
    auto spec = std::make_unique<MakeObjSpec>(_scope,
                                              std::move(names),
                                              std::move(actions),
                                              MakeObjSpec::NonObjInputBehavior::kNewObj,
                                              0 /* traversalDepth */);
    auto nodes = abt::makeSeq(
        abt::make<abt::Constant>(sbe::value::TypeTags::makeObjSpec,
                                 sbe::value::bitcastFrom<MakeObjSpec*>(spec.release())),
        input);
    nodes.reserve(MakeObjSpec::actionArgPos(args.size()));
    for (auto& arg : args) {
        nodes.push_back(std::move(arg));
    }
    return abt::make<abt::FunctionCall>(fn, std::move(nodes));
}

// Resolve SetArg/AddArg indexes to their argument expressions in the original call.
MakeObjFusion::AccumulatedAction MakeObjFusion::resolveAction(const FieldAction& action,
                                                              const abt::FunctionCall& call) {
    const auto* argument = action.isSetArg() || action.isAddArg()
        ? &call.nodes()[MakeObjSpec::actionArgPos(action.getArgIdx())]
        : nullptr;
    return {action.type(), argument};
}

/**
 * The flat composition table, independent of argument expressions and their values.
 * Each cell gives the resulting action and append-order effect. "place" retains its key
 * and "end" moves it after earlier writes. A dropped field's retained key is unused.
 *
 *                       After action
 *   Before action  Keep           Drop          Set(b)          Add(b)
 *   --------------------------------------------------------------------
 *   Keep           Keep/place     Drop/place    Set(b)/end      Add(b)/end
 *   Drop           Drop/place     Drop/place    Add(b)/end      Add(b)/end
 *   Set(a)         Set(a)/place   Drop/place    Set(b)/place*   Add(b)/end
 *   Add(a)         Add(a)/place   Drop/place    Add(b)/place*   Add(b)/end
 *
 * Starred cells assume the field is still there after the earlier write. composeAction() handles
 * the cases where it might not be. It also handles the Keep column directly, since a later Keep
 * leaves the earlier action unchanged.
 */
MakeObjFusion::ComposedAction MakeObjFusion::composeActionTypes(ActionType current,
                                                                ActionType incoming) {
    switch (incoming) {
        case ActionType::kDrop:
            return {{ActionType::kDrop}, PositionEffect::kKeepPlace};
        case ActionType::kAddArg:
            return {{ActionType::kAddArg}, PositionEffect::kMoveToEnd};
        case ActionType::kSetArg:
            switch (current) {
                case ActionType::kKeep:
                    // We have two cases.
                    // (1) The field is missing from the input, so Keep did nothing. Set appends
                    //     the field after anything earlier calls appended, so it needs the next
                    //     order key.
                    // (2) The field is present in the input. Set replaces it in place, so the
                    //     order key does not matter.
                    return {{ActionType::kSetArg}, PositionEffect::kMoveToEnd};
                case ActionType::kDrop:
                    // Set after Drop must append at the end. SetArg would put the field back
                    // at the original input's position, so the composed action is Add.
                    return {{ActionType::kAddArg}, PositionEffect::kMoveToEnd};
                case ActionType::kSetArg:
                case ActionType::kAddArg:
                    return {{current}, PositionEffect::kKeepPlace};
                default:
                    MONGO_UNREACHABLE;
            }
        default:
            MONGO_UNREACHABLE;
    }
}

// Composes an earlier and a later action on the same field, or returns none if we can't.
boost::optional<MakeObjFusion::ComposedAction> MakeObjFusion::composeAction(
    const AccumulatedAction& current, AccumulatedAction incoming) {
    // A later Keep leaves the earlier action unchanged.
    if (incoming.type == ActionType::kKeep) {
        return ComposedAction{current, PositionEffect::kKeepPlace};
    }
    // Set(Nothing)/Add(Nothing) removes the field, so we treat it as Drop.
    if (incoming.argument) {
        const auto* constant = incoming.argument->cast<abt::Constant>();
        if (constant && constant->get().tag == sbe::value::TypeTags::Nothing) {
            incoming = AccumulatedAction{ActionType::kDrop};
        }
    }
    // After Set(slot)/Add(slot), the slot might hold Nothing and remove the field. A later Set
    // would then append the field instead of replacing it in place. We can't tell which will
    // happen until runtime, so we give up.
    if (incoming.type == ActionType::kSetArg && current.argument &&
        !current.argument->is<abt::Constant>()) {
        return boost::none;
    }
    auto composed = composeActionTypes(current.type, incoming.type);
    composed.action.argument = incoming.argument;
    return composed;
}

// Materialize a final indexed action, emitting exactly one argument for each surviving write.
MakeObjFusion::FieldAction MakeObjFusion::buildAction(const AccumulatedAction& action,
                                                      abt::ABTVector& args) const {
    switch (action.type) {
        case ActionType::kKeep:
            return MakeObjSpec::Keep{};
        case ActionType::kDrop:
            return MakeObjSpec::Drop{};
        case ActionType::kSetArg:
        case ActionType::kAddArg: {
            tassert(13888802, "Expected a fused field write to have an argument", action.argument);
            const size_t index = args.size();
            args.push_back(*action.argument);
            return action.type == ActionType::kSetArg ? FieldAction{MakeObjSpec::SetArg{index}}
                                                      : FieldAction{MakeObjSpec::AddArg{index}};
        }
        default:
            MONGO_UNREACHABLE;
    }
}

bool canRewriteBson() {
    return feature_flags::gFeatureFlagSbeArraySetExpressions.isEnabled();
}

const abt::FunctionCall* getMakeObjCall(const abt::ABT& expr) {
    const auto* call = expr.cast<abt::FunctionCall>();
    if (!call ||
        (call->fn() != sbe::EFn::kMakeObj &&
         (call->fn() != sbe::EFn::kMakeBsonObj || !canRewriteBson())) ||
        call->nodes().size() <= MakeObjSpec::kInputArgPos) {
        return nullptr;
    }
    return call;
}

using MakeObjProjections = absl::flat_hash_map<sbe::value::SlotId, const abt::ABT*>;

struct GetFieldRewriter {
    SbBlueprintRewriteContext& ctx;
    SbBlueprintNodeIdx makeObjProjectIdx;
    const MakeObjProjections& makeObjForSlot;
    bool changed = false;

    void transport(abt::ABT&, const auto&, const auto&...) {}

    void transport(abt::ABT& expr, const abt::FunctionCall& call, const abt::ABTVector& args) {
        if (call.fn() != sbe::EFn::kGetField || args.size() != 2) {
            return;
        }
        const auto objectSlot = asSlotVariable(args[0]);
        if (!objectSlot) {
            return;
        }
        const auto it = makeObjForSlot.find(objectSlot->getId());
        if (it == makeObjForSlot.end()) {
            return;
        }
        const auto* field = args[1].cast<abt::Constant>();
        if (!field || !field->isString()) {
            return;
        }
        auto replacement = readFieldThroughMakeObj(*it->second, field->getString());
        if (!replacement) {
            return;
        }

        updateSlotUses(objectSlot->getId(), *replacement);
        expr = std::move(*replacement);
        changed = true;
    }

private:
    void updateSlotUses(sbe::value::SlotId objectSlot, const abt::ABT& replacement) {
        auto& usage = ctx.slotUsage();
        abt::VariableEnvironment::walkVariables(replacement, [&](const abt::Variable& var) {
            if (auto replacementSlot = SbSlot::fromProjectionName(var.name())) {
                usage.addUse(replacementSlot->getId());
            }
        });
        if (usage.removeUse(objectSlot) == 0) {
            ctx.enqueue(makeObjProjectIdx);
        }
    }
};

bool rewriteFieldReads(SbExpr& expr,
                       SbBlueprintRewriteContext& ctx,
                       SbBlueprintNodeIdx makeObjProjectIdx,
                       const MakeObjProjections& makeObjForSlot) {
    auto* abt = expr.tryGetABT();
    if (!abt) {
        return false;
    }
    GetFieldRewriter rewriter{ctx, makeObjProjectIdx, makeObjForSlot};
    algebra::transport<true>(*abt, rewriter);
    if (rewriter.changed) {
        ValueLifetime{}.validate(*abt);
    }
    return rewriter.changed;
}

class ReadFieldThroughMakeObjRule final : public SbBlueprintRewriteRule {
public:
    std::string_view name() const override {
        return "readFieldThroughMakeObj";
    }

    size_t depth() const override {
        return 2;
    }

    boost::optional<SbDetachedNode> apply(SbDetachedNode& node,
                                          SbBlueprintRewriteContext& ctx) override {
        auto* consumer = std::get_if<SbBlueprintProject>(&*node);
        if (!consumer) {
            return boost::none;
        }
        const auto makeObjProjectIdx = consumer->child;
        const auto* makeObjProject = std::get_if<SbBlueprintProject>(&ctx.node(makeObjProjectIdx));
        if (!makeObjProject) {
            return boost::none;
        }

        MakeObjProjections makeObjForSlot;
        for (const auto& [expr, objectSlot] : makeObjProject->projects) {
            if (const auto* abt = expr.tryGetABT(); abt && getMakeObjCall(*abt)) {
                makeObjForSlot.emplace(objectSlot.getId(), abt);
            }
        }
        if (makeObjForSlot.empty()) {
            return boost::none;
        }

        bool changed = false;
        consumer->visitExprs([&](SbExpr& expr) {
            if (rewriteFieldReads(expr, ctx, makeObjProjectIdx, makeObjForSlot)) {
                changed = true;
            }
        });
        if (changed) {
            return std::move(node);
        }
        return boost::none;
    }
};
}  // namespace

boost::optional<abt::ABT> readFieldThroughMakeObj(const abt::ABT& makeObj, std::string_view field) {
    const auto* call = getMakeObjCall(makeObj);
    if (!call) {
        return boost::none;
    }
    const auto* specConstant = call->nodes()[MakeObjSpec::kSpecArgPos].cast<abt::Constant>();
    if (!specConstant) {
        return boost::none;
    }
    auto [specTag, specVal] = specConstant->get();
    if (specTag != sbe::value::TypeTags::makeObjSpec) {
        return boost::none;
    }
    const MakeObjSpec& spec = *sbe::value::getMakeObjSpecView(specVal);
    tassert(13888800,
            "Expected a makeObj() call to pass every argument its spec refers to",
            call->nodes().size() == MakeObjSpec::actionArgPos(spec.totalNumArgs));
    const auto& callInput = call->nodes()[MakeObjSpec::kInputArgPos];

    const auto& action = spec.getAction(spec.fields.findPos(field));
    switch (action.type()) {
        case MakeObjSpec::ActionType::kKeep:
            // The field, if present, is copied through unchanged. If the input is not an object,
            // or is an array that the spec traverses, getField() of the result is Nothing, and so
            // is getField() of the input.
            if (!asSlotVariable(callInput)) {
                return boost::none;
            }
            return abt::make<abt::FunctionCall>(sbe::EFn::kGetField,
                                                abt::makeSeq(callInput, abt::Constant::str(field)));
        case MakeObjSpec::ActionType::kDrop:
            return abt::Constant::nothing();
        case MakeObjSpec::ActionType::kSetArg:
        case MakeObjSpec::ActionType::kAddArg: {
            if (spec.nonObjInputBehavior != MakeObjSpec::NonObjInputBehavior::kNewObj ||
                spec.traversalDepth != 0) {
                return boost::none;
            }
            const size_t argPos = MakeObjSpec::actionArgPos(action.getArgIdx());
            const auto& makeObjArg = call->nodes()[argPos];
            if (!isSlotOrConstant(makeObjArg)) {
                return boost::none;
            }
            return makeObjArg;
        }
        default:
            return boost::none;
    }
}

/**
 * Replace a chain of object-building calls with one equivalent call:
 *
 *   input --> makeObj(S0, args0) --> makeObj(S1, args1) --> makeObj(S2, args2) --> result
 *
 * becomes:
 *
 *   input ------------------> makeObj(Sfused, surviving arguments) ----------> same result
 *
 * The result has the same values and field order, without building the intermediate documents.
 * Returns none when an exact equivalent is not supported.
 *
 * Supported field actions:
 * - Keep leaves the field unchanged.
 * - Drop removes the field if present.
 * - Set writes a new value, preserving the field's position if present and appending if absent.
 * - Add removes any existing field of the same name and appends the new value at the end.
 *
 * Set after Drop becomes Add, to prevent the field from retaining its original position.
 *
 * Set(Nothing)/Add(Nothing) removes the field, so we treat it as Drop. We give up on
 * Set(slot)/Add(slot) followed by Set, because the slot might hold Nothing. In that case the
 * second Set appends the field instead of replacing it in place.
 *
 * Algorithm steps:
 *
 * - Step 1: Start with an empty field table and an open scope, representing the identity
 *   transformation. Each entry stores an action, its argument pointer, and an append-order key.
 *
 * - Step 2: Process calls in execution order, checking fusion eligibility for each call. Resolve
 *   argument-taking actions to their original argument expressions, without copying them or
 *   assigning fused indexes. For each call:
 *
 *       +--> Step 3: Visit listed fields in spec order, taking each field's existing action or
 *       |           the accumulated scope's default. A closed spec builds a new field table from
 *       |           only the fields it lists, leaving out any that end up dropped.
 *       |
 *       |    Step 4: Use composeActionTypes() to compose the existing and incoming actions,
 *       |           returning the new action and an explicit PositionEffect.
 *       |           Set(Nothing)/Add(Nothing) becomes Drop. We give up on Set(slot)/Add(slot)
 *       |           followed by Set.
 *       |
 *       |    Step 5: Apply the returned PositionEffect. kKeepPlace retains the existing
 *       |           append-order key, while kMoveToEnd assigns the next key. Close the accumulated
 *       |           scope after applying a closed spec.
 *       |
 *       +----------- repeat for the next call
 *
 * - Step 6: After the last call, sort fields by their order keys. Walk the final list and emit only
 *   surviving argument expressions, assigning each action the index args.size() before its
 *   expression is pushed. Shared expressions get one argument per surviving action.
 *
 * - Step 7: Build one spec with the accumulated scope. Build one call using the original input and
 *   the last call's function.
 */
boost::optional<abt::ABT> fuseMakeObjCalls(std::span<const abt::ABT* const> calls) {
    // A single call has nothing to fuse.
    if (calls.size() < 2) {
        return boost::none;
    }
    MakeObjFusion fusion;
    for (size_t i = 0; i < calls.size(); ++i) {
        const auto call = getFusableMakeObjCall(calls[i], i + 1 == calls.size());
        if (!call || !fusion.apply(*call)) {
            return boost::none;
        }
    }
    const auto* first = calls.front()->cast<abt::FunctionCall>();
    const auto* last = calls.back()->cast<abt::FunctionCall>();
    return fusion.finish(first->nodes()[MakeObjSpec::kInputArgPos], last->fn());
}

std::unique_ptr<SbBlueprintRewriteRule> makeReadFieldThroughMakeObjRule() {
    return std::make_unique<ReadFieldThroughMakeObjRule>();
}
}  // namespace mongo::stage_builder
