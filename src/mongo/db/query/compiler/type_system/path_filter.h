// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/query/compiler/dependency_analysis/path_view.h"
#include "mongo/db/query/compiler/type_system/type.h"

#include <boost/optional.hpp>

namespace mongo {
class ElementPath;
}  // namespace mongo

namespace mongo::pipeline::type_system {

/// Restricts narrowing to predicates which may narrow the type of the specified path. No path
/// denotes that we want to narrow every predicate.
struct PathFilter {
    boost::optional<PathView> path;
    /// Special case for when we only care about whether 'path' can have arrays in it. This allows
    /// us to filter out more predicates.
    bool arraynessOnly = false;

    /// Returns true if a predicate on 'predicatePath', matching exactly the values of 'constraint',
    /// can refine the type of 'path' when it evaluates to 'assumeTrue'.
    bool canRefine(const ElementPath& predicatePath, const Type& constraint, bool assumeTrue) const;

    /// Returns true if a predicate requiring 'predicatePath' to evaluate to a value of
    /// 'constraint', following ExpressionFieldPath semantics, can refine the type of 'path'.
    bool canRefine(PathView predicatePath, const Type& constraint) const;
};

}  // namespace mongo::pipeline::type_system
