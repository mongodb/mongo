// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/exec/sbe/makeobj_spec.h"
#include "mongo/db/query/stage_builder/sbe/abt/syntax/expr.h"
#include "mongo/db/query/stage_builder/sbe/sbe_stage_blueprint_makeobj.h"

#include <algorithm>
#include <cstddef>
#include <span>
#include <utility>
#include <vector>

#include <boost/optional/optional.hpp>

namespace mongo::stage_builder::makeobj_test {

// Generated chains where every Set/Add argument is a constant must fuse. Chains with
// Set(slot)/Add(slot) may be declined.
inline bool mustFuse(std::span<const abt::ABT> calls) {
    return std::all_of(calls.begin(), calls.end(), [](const abt::ABT& call) {
        const auto& nodes = call.cast<abt::FunctionCall>()->nodes();
        return std::all_of(nodes.begin() + sbe::MakeObjSpec::kFirstActionArgPos,
                           nodes.end(),
                           [](const abt::ABT& arg) { return arg.is<abt::Constant>(); });
    });
}

// Fuse calls stored contiguously, in execution order.
inline boost::optional<abt::ABT> fuse(const std::vector<abt::ABT>& calls) {
    std::vector<const abt::ABT*> pointers;
    pointers.reserve(calls.size());
    for (const auto& call : calls) {
        pointers.push_back(&call);
    }
    return fuseMakeObjCalls(pointers);
}

// Compose a nonempty call list by replacing each later call's placeholder input with the previous
// call.
inline abt::ABT nestCalls(std::span<const abt::ABT> calls) {
    auto result = calls.front();
    for (size_t i = 1; i < calls.size(); ++i) {
        auto next = calls[i];
        next.cast<abt::FunctionCall>()->nodes()[sbe::MakeObjSpec::kInputArgPos] = std::move(result);
        result = std::move(next);
    }
    return result;
}

}  // namespace mongo::stage_builder::makeobj_test
