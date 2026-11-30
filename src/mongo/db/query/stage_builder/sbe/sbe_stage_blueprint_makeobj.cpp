// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/stage_builder/sbe/sbe_stage_blueprint_makeobj.h"

#include "mongo/db/exec/sbe/expressions/sbe_fn_names.h"
#include "mongo/db/exec/sbe/makeobj_spec.h"
#include "mongo/db/query/algebra/operator.h"
#include "mongo/db/query/stage_builder/sbe/abt/reference_tracker.h"
#include "mongo/db/query/stage_builder/sbe/abt/syntax/expr.h"
#include "mongo/db/query/stage_builder/sbe/sbexpr.h"
#include "mongo/db/query/stage_builder/sbe/value_lifetime.h"

#include <utility>
#include <variant>

#include <absl/container/flat_hash_map.h>

namespace mongo::stage_builder {
namespace {
using sbe::MakeObjSpec;

boost::optional<SbSlot> asSlotVariable(const abt::ABT& expr) {
    const auto* var = expr.cast<abt::Variable>();
    return var ? SbSlot::fromProjectionName(var->name()) : boost::none;
}

bool isSlotOrConstant(const abt::ABT& expr) {
    return asSlotVariable(expr) || expr.is<abt::Constant>();
}

const abt::FunctionCall* getMakeObjCall(const abt::ABT& expr) {
    const auto* call = expr.cast<abt::FunctionCall>();
    if (!call || call->fn() != sbe::EFn::kMakeObj ||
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

std::unique_ptr<SbBlueprintRewriteRule> makeReadFieldThroughMakeObjRule() {
    return std::make_unique<ReadFieldThroughMakeObjRule>();
}
}  // namespace mongo::stage_builder
