// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsontypes.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/matcher/matcher_type_set.h"

#include <cstdint>
#include <string>

namespace mongo::pipeline::type_system {

/**
 * Used to specify whether the BSON type covers the entire set of values of that type or a
 * portion of the values.
 */
enum class Extent : uint8_t {
    /// The entire set of values is covered.
    kAll,
    /// Only a subset of the set of values is covered.
    kSubset,
};

/// Returns true if 'extent' is Extent::kAll.
inline bool isAll(Extent extent) {
    return extent == Extent::kAll;
}

/// Returns true if 'extent' is Extent::kSubset.
inline bool isSubset(Extent extent) {
    return extent == Extent::kSubset;
}

namespace detail {

/// Integer type used to encode all BSONTypes.
using TypeMask = uint32_t;

/**
 * Represents a set of BSON types.
 * Each type carries an Extent property.
 * TypeSet is a basic representation of a type in the type system which should be used only when
 * Type cannot be used.
 * Type algebra and other operations producing a new TypeSet are free functions.
 */
class TypeSet {
public:
    /// A TypeSet covering every value of every type, missing included.
    static TypeSet any();

    /// A TypeSet covering no values at all.
    static TypeSet never();

    /// A TypeSet covering the type of 'value'. Generally a kSubset, except for singleton types.
    static TypeSet fromValue(const Value& value);

    /// A TypeSet covering every value of every type named by 'matcherTypeSet'.
    static TypeSet fromMatcherTypeSet(const MatcherTypeSet& matcherTypeSet);

    /// A TypeSet covering all numeric types with the given extent.
    static TypeSet numbers(Extent extent);

    /// A TypeSet covering all or some of the values within 'type'.
    TypeSet(BSONType type, Extent extent);

    /// Returns true if 'type' is contained in the set.
    bool hasType(BSONType type) const;

    /// Returns true if 'type' is the only type contained in the set, whatever its extent.
    bool hasOnlyType(BSONType type) const;

    /// Returns true if the set contains exactly one singleton BSON type.
    bool isSingletonType() const;

    /// Returns true if the set covers no values at all.
    bool isNever() const;

    /// Returns the extent of 'type'. A type absent from the set is covered in full.
    Extent getExtent(BSONType type) const;

    /// Returns kSubset if any type is covered as a subset, and kAll otherwise.
    Extent getExtent() const;

    /// Returns true if 'other' covers the same types with the same extents.
    bool operator==(const TypeSet& other) const = default;

    /**
     * Renders the set in the debug syntax, such as 'any', 'never', 'number|string' or '~array'.
     * A type covered as a subset carries a '(S)' suffix. Every set has exactly one rendering.
     */
    std::string toDebugString() const;

private:
    friend TypeSet unionOf(TypeSet lhs, TypeSet rhs);
    friend TypeSet intersectionOf(TypeSet lhs, TypeSet rhs);
    friend TypeSet complementOf(TypeSet typeSet);
    friend TypeSet equalityConstraintType(BSONType type);
    friend TypeSet orderingConstraintType(TypeSet bound, bool less, bool inclusive);

    TypeSet(TypeMask types, TypeMask subsetTypes);

    /// Bitset of the types whose every value is covered.
    TypeMask extentAllTypes() const;

    /// The types covered in this set.
    TypeMask _types;
    /// The types covered only as a subset of their values.
    TypeMask _subsetTypes;
};

/**
 * Renders the types of 'typeSet' as a '|'-separated union in BSON sort order, suffixing the
 * ones covered only as a subset.
 * 'objectRendering' stands in for the object type.
 */
std::string renderUnion(const TypeSet& typeSet, const std::string& objectRendering = {});

/// Renders 'typeSet' as the negation of the types it does not cover, such as '~(null|array)'.
std::string renderNegation(const TypeSet& typeSet);

/// Returns the values covered by 'lhs' or by 'rhs'.
TypeSet unionOf(TypeSet lhs, TypeSet rhs);

/// Returns the values covered by both 'lhs' and 'rhs'.
TypeSet intersectionOf(TypeSet lhs, TypeSet rhs);

/**
 * Returns the values 'typeSet' does not cover. A type covered as a subset remains covered as
 * subset.
 */
TypeSet complementOf(TypeSet typeSet);

/**
 * Returns the set of BSON types that can compare equal to 'type' under BSON ordering: those sharing
 * its canonical type (numbers together, string and symbol together, eoo and undefined together).
 * Covered as a subset.
 */
TypeSet equalityConstraintType(BSONType type);

/// Returns the union of the equality comparison classes for all types represented by 'type'.
TypeSet equalityConstraintType(TypeSet type);

/**
 * Returns a conservative set of types that can compare less than (or greater than, when 'less' is
 * false) some value in 'bound'. When 'inclusive' is true, equality is also allowed.
 */
TypeSet orderingConstraintType(TypeSet bound, bool less, bool inclusive);

}  // namespace detail
}  // namespace mongo::pipeline::type_system
