// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/field_ref.h"
#include "mongo/db/query/compiler/type_system/type.h"

namespace mongo {
class ElementPath;
class FieldPath;
}  // namespace mongo

namespace mongo::pipeline::type_system {

/// Restricts narrowing to predicates which may narrow the type of the specified path. An empty path
/// denotes that we want to narrow every predicate.
struct PathFilter {
    FieldRef path;
    /// Special case for when we only care about whether 'path' can have arrays in it. This allows
    /// us to filter out more predicates.
    bool arraynessOnly = false;

    /// Returns true if a predicate on 'predicatePath', matching exactly the values of 'constraint',
    /// can refine the type of 'path' when it evaluates to 'assumeTrue'.
    bool canRefine(const ElementPath& predicatePath, const Type& constraint, bool assumeTrue) const;

    /// Returns true if a predicate requiring 'predicatePath' to evaluate to a value of
    /// 'constraint', following ExpressionFieldPath semantics, can refine the type of 'path'.
    bool canRefine(const FieldPath& predicatePath, const Type& constraint) const;
};

}  // namespace mongo::pipeline::type_system
