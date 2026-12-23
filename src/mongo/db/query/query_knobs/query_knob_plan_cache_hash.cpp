// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/query_knobs/query_knob_plan_cache_hash.h"

#include "mongo/bson/util/builder.h"
#include "mongo/db/query/query_knobs/query_knob_registry.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/overloaded_visitor.h"

#include <cstdint>
#include <variant>

namespace mongo {
namespace {
// Room for the encoded values of every plan-affecting knob without a heap allocation.
constexpr size_t kMaxEncodedKnobsSize = 4096;
}  // namespace

// The knobs are visited in the registry's wire-name order so that the digest does not depend on the
// order the knobs were registered in.
QueryKnobPlanCacheHash::QueryKnobPlanCacheHash(std::span<const QueryKnobValue> values) {
    StackBufBuilderBase<kMaxEncodedKnobsSize> buf;
    for (auto&& id : QueryKnobRegistry::instance().planCacheKeyKnobIds()) {
        std::visit(OverloadedVisitor{
                       // A built snapshot never holds this sentinel, but std::visit must handle
                       // every alternative.
                       [](const DeleteQueryKnobOverride&) { MONGO_UNREACHABLE_TASSERT(14045600); },
                       [&](bool v) { buf.appendUChar(v); },
                       // 0.0 and -0.0 compare equal, so they must be the same key.
                       [&](double v) { buf.appendNum(v == 0 ? 0.0 : v); },
                       [&](const auto& v) { buf.appendNum(v); },
                   },
                   values[id.value]);
    }
    dassert(static_cast<size_t>(buf.len()) <= kMaxEncodedKnobsSize);
    _sha = SHA256Block::computeHash(reinterpret_cast<const uint8_t*>(buf.buf()), buf.len());
}

}  // namespace mongo
