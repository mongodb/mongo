// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/type_system/path_filter.h"

#include "mongo/db/matcher/path.h"
#include "mongo/db/pipeline/field_path.h"

#include <algorithm>

namespace mongo::pipeline::type_system {
namespace {

/// Describes how the path of a predicate relates to the path of a filter.
enum class FilterRelation {
    /// The predicate cannot refine the type of the filtered path.
    kUnrelated,
    /// The predicate can refine the type of the filtered path.
    kRelated,
    /// The predicate is on a subfield of filter path and we only care about arrayness.
    kSubfieldArrayness,
};

// TODO(SERVER-137643): Replace this.
/// Provides a view over the components of a FieldRef or a FieldPath.
template <typename GetPart>
struct PathView {
    size_t numParts;
    GetPart getPart;
};

/// Returns how 'predicatePath' relates to 'filter.path'.
template <typename GetPart>
FilterRelation describeRelation(const PathFilter& filter, const PathView<GetPart>& predicatePath) {
    // The empty path denotes that we don't want to filter anything, so every predicate is related.
    if (filter.path.empty()) {
        return FilterRelation::kRelated;
    }
    // If the paths diverge, the predicate doesn't apply to our given path.
    const size_t shorterLength = std::min<size_t>(filter.path.numParts(), predicatePath.numParts);
    for (size_t i = 0; i < shorterLength; ++i) {
        if (filter.path.getPart(i) != predicatePath.getPart(i)) {
            return FilterRelation::kUnrelated;
        }
    }
    // Predicates on 'path' or its prefixes always apply. If we only care about arrayness, we might
    // be able to skip this predicate if it's on a subfield of 'path'.
    if (!filter.arraynessOnly || predicatePath.numParts <= filter.path.numParts()) {
        return FilterRelation::kRelated;
    }
    return FilterRelation::kSubfieldArrayness;
}

}  // namespace

bool PathFilter::canRefine(const ElementPath& predicatePath,
                           const Type& constraint,
                           bool assumeTrue) const {
    const PathView predicatePathView{
        predicatePath.fieldRef().numParts(),
        [&](size_t i) { return predicatePath.fieldRef().getPart(i); },
    };
    const auto relation = describeRelation(*this, predicatePathView);
    switch (relation) {
        case FilterRelation::kUnrelated:
            return false;
        case FilterRelation::kRelated:
            return true;
        case FilterRelation::kSubfieldArrayness: {
            // If the leaf can be missing, we can't rule out arrays.
            if (assumeTrue == constraint.hasType(BSONType::eoo)) {
                return false;
            }
            // Since we know the leaf can't be missing, we can remove arrays if they are not
            // traversed.
            return predicatePath.nonLeafArrayBehavior() !=
                ElementPath::NonLeafArrayBehavior::kTraverse;
        }
    }
    MONGO_UNREACHABLE_TASSERT(14011102);
}

bool PathFilter::canRefine(const FieldPath& predicatePath, const Type& constraint) const {
    const PathView predicatePathView{
        predicatePath.getPathLength(),
        [&](size_t i) { return predicatePath.getFieldName(i); },
    };
    const auto relation = describeRelation(*this, predicatePathView);
    switch (relation) {
        case FilterRelation::kUnrelated:
            return false;
        case FilterRelation::kRelated:
            return true;
        case FilterRelation::kSubfieldArrayness:
            // Traversing an array along the path produces an array, so only a leaf which cannot be
            // an array can rule out arrays along 'path'.
            return !constraint.hasType(BSONType::array);
    }
    MONGO_UNREACHABLE_TASSERT(14011101);
}

}  // namespace mongo::pipeline::type_system
