// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/query/stage_builder/sbe/abt/syntax/syntax.h"
#include "mongo/db/query/stage_builder/sbe/sbe_stage_blueprint_rewrite.h"

#include <memory>
#include <span>
#include <string_view>

#include <boost/optional/optional.hpp>

namespace mongo::stage_builder {
/**
 * Returns an expression equal to getField(<makeObj>, field) that doesn't build the object, or none
 * if there isn't a cheap one.
 *
 * - 'makeObj' must be a makeObj() call with a constant spec, or a makeBsonObj() call when there
 *   are guaranteed to be no ArraySets serialized to BSON.
 * - The result is a slot, a constant or a field of a slot, so reading it costs no more than the
 *   getField() it replaces.
 * - A set or added field is only read when the spec uses NewObj at traversal depth zero.
 * - LambdaArg and MakeObj actions are not handled.
 * - makeBsonObj() converts values to BSON. Reading an argument directly preserves its MQL value
 *   and eventual BSON output, though its representation may differ.
 *
 * Results are not guaranteed to be the same when duplicate fields are present.
 */
boost::optional<abt::ABT> readFieldThroughMakeObj(const abt::ABT& makeObj, std::string_view field);

std::unique_ptr<SbBlueprintRewriteRule> makeReadFieldThroughMakeObjRule();

/**
 * Returns a single call equivalent to 'calls', in execution order, or none when exact fusion is
 * not supported. At least two calls are required.
 *
 * Specs must be constant and flat (Keep, Drop, SetArg and AddArg), and arguments must be slots or
 * constants. Every call before the last must be makeObj() with kNewObj behavior and traversal depth
 * zero.
 *
 * For now, earlier makeBsonObj() calls are declined because their conversion can change ArraySet
 * values (TODO SERVER-139018).
 *
 * We give up on Set(slot)/Add(slot) followed by Set, because the slot might hold Nothing. In that
 * case the second Set appends the field instead of replacing it in place.
 *
 * Results are not guaranteed to be the same when duplicate input fields are present.
 */
boost::optional<abt::ABT> fuseMakeObjCalls(std::span<const abt::ABT* const> calls);
}  // namespace mongo::stage_builder
