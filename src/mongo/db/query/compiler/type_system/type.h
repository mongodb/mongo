// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/matcher/matcher_type_set.h"
#include "mongo/db/query/compiler/dependency_analysis/path_view.h"
#include "mongo/db/query/compiler/type_system/field_map.h"
#include "mongo/db/query/compiler/type_system/type_set.h"

#include <string>
#include <string_view>

namespace mongo::pipeline::type_system {

/**
 * Specifies whether unnamed fields may hold any value.
 */
enum class Open : uint8_t {
    /// A field left unnamed may hold any value.
    kYes,
    /// A field left unnamed is missing.
    kNo,
};

/// Returns true if 'open' is Open::kYes.
inline bool isOpen(Open open) {
    return open == Open::kYes;
}

/// Returns kYes if a field left unnamed may hold any value in either of 'lhs' and 'rhs'.
inline Open operator||(Open lhs, Open rhs) {
    return isOpen(lhs) || isOpen(rhs) ? Open::kYes : Open::kNo;
}

/// Returns kYes if a field left unnamed may hold any value in both 'lhs' and 'rhs'.
inline Open operator&&(Open lhs, Open rhs) {
    return isOpen(lhs) && isOpen(rhs) ? Open::kYes : Open::kNo;
}

class Type;

namespace detail {

/**
 * Describes the objects a Type covers by naming the type of some of their fields.
 * A shape has exactly one encoding, so shapes describing the same objects compare equal.
 * Naming no field and leaving unnamed fields open describes every object.
 */
struct Shape {
    /// Returns true if 'other' describes the same objects.
    bool operator==(const Shape& other) const = default;

    /// Never holds a field of the implied type.
    FieldMap<Type> fields;
    /// Whether a field left unnamed may hold any value.
    Open open = Open::kYes;
};

}  // namespace detail

/**
 * Represents a type in the type system.
 * A type can be a single BSONType, a union of BSONTypes and for objects, it could also have a
 * specific known set of fields.
 * Type algebra and other operations producing a new type are free functions.
 */
class Type {
public:
    /// A type covering every value of every type, missing included.
    static Type any();

    /// A type covering no values at all.
    static Type never();

    /// A type covering BSONType::eoo (missing).
    static Type missing();

    /// A type covering BSONType::null.
    static Type null();

    /// A type covering BSONType::object.
    static Type anyObject();

    /// A type covering a subset of BSONType::object.
    static Type someObject();

    /// A type covering BSONType::array.
    static Type anyArray();

    /// A type covering a subset of BSONType::array.
    static Type someArray();

    /// A type covering any value except BSONType::object or BSONType::array
    static Type anyScalar();

    /// A type covering all numeric values.
    static Type anyNumber();

    /// A type covering a subset of numeric values.
    static Type someNumber();

    /// A type covering all numeric types with the given extent.
    static Type numbers(Extent extent);

    /**
     * A type covering the type of 'value'. Generally a kSubset, except for singleton types.
     * If 'value' contains a Document, returns an object type covering the document with fields of
     * the corresponding types and with no additional fields (Open::kNo).
     * When 'populateObjectFields' is true, the fields of an object type are populated.
     */
    static Type fromValue(const Value& value, bool populateObjectFields = true);

    /// A type covering every value of every type named by 'matcherTypeSet'.
    static Type fromMatcherTypeSet(const MatcherTypeSet& matcherTypeSet);

    /**
     * A type covering the objects whose named fields hold the given types.
     * A field left unnamed holds any value if 'open' is kYes, and is missing otherwise.
     * Always Extent::kSubset, to prevent accidentally setting kAll when the fields map is empty.
     */
    static Type object(const StringMap<Type>& fields, Open open);

    /// A type covering all or some of the values within 'type'.
    Type(BSONType type, Extent extent);

    explicit Type(detail::TypeSet typeSet);

    /// Returns the set of BSON types this type covers.
    detail::TypeSet getTypeSet_forTest() const;

    /// Returns the shape of the objects covered.
    const detail::Shape& getShape_forTest() const;

    /// Returns true if 'type' is one of the types covered.
    bool hasType(BSONType type) const;

    /// Returns true if 'type' is the only type contained in the set, whatever its extent.
    bool hasOnlyType(BSONType type) const;

    /// Returns true if the type contains exactly one singleton BSON type.
    bool isSingletonType() const;

    /// Returns true if some value is covered by both this type and 'other'.
    bool intersects(const Type& other) const;

    /// Returns true if no value at all is covered.
    bool isNever() const;

    /// Returns the extent of 'type'. A type which is not covered is covered in full.
    Extent getExtent(BSONType type) const;

    /// Returns kSubset if any type is covered as a subset, and kAll otherwise.
    Extent getExtent() const;

    /**
     * Returns true if 'value' is one of the values of this type.
     */
    bool hasValue(const Value& value) const;

    /**
     * Returns the type of the 'fieldName' field of the covered object subset.
     * Requires an object type to be present.
     */
    Type getField(std::string_view fieldName) const;

    /**
     * Sets the type of the 'fieldName' field of the objects covered to 'fieldType'.
     * Requires an object type to be present.
     */
    void setField(std::string_view fieldName, Type fieldType);

    /**
     * Clears object fields while retaining BSON types and their extents.
     * Does nothing if an object type is not present.
     */
    void clearFields();

    /// Returns true if 'other' covers the same values with the same extent and fields.
    bool operator==(const Type& other) const;

    /**
     * Renders the type in the debug syntax, such as 'any', 'number|string', '~array',
     * '{x: number, ...}' or '~object|{x: number, ...}'.
     */
    std::string toDebugString() const;

private:
    friend Type unionOf(Type lhs, Type rhs);
    friend Type intersectionOf(Type lhs, Type rhs);
    friend Type complementOf(Type type);
    friend Type equalityConstraintType(Type type);
    friend Type orderingConstraintType(Type bound, bool less, bool inclusive);

    /// Constructs a Type where the 'object' type is refined by the 'shape'.
    Type(detail::TypeSet typeSet, detail::Shape shape);

    detail::TypeSet _typeSet;
    /**
     * The shape of the objects covered. A shape describing every object leaves the 'object' type
     * covered in full, which is the only state the two may agree on.
     */
    detail::Shape _shape;
};

/**
 * Returns the inferred type at 'path', valid under the path traversal semantics of
 * MatchExpressions, ExpressionFieldPath and Document::getNestedField(). Traversing an array returns
 * any; traversing a scalar adds missing.
 */
Type getPathType(const Type& type, PathView path);

/// Returns whether any component of 'path' may have BSON type array.
bool canPathBeArray(const Type& type, PathView path);

/**
 * Returns the type covering the values of 'lhs' and of 'rhs'.
 * Passing the Type by-value may allow the shape allocation to be reused.
 *
 * Examples:
 * - unionOf(number, string) -> number|string
 * - unionOf({a: number}, null) -> {a: number}|null
 * - unionOf({a: number}, {a: string}) -> {a: number|string}
 * - unionOf({a: number, b: string}, {a: string, b: number})
 *        -> {a: number|string, b: number|string}
 *
 * Note that instead of creating two shape alternatives, we union the types of the fields
 * member-wise.
 */
Type unionOf(Type lhs, Type rhs);

/**
 * Returns the type covering the values overlapped by both 'lhs' and 'rhs'.
 * The intersection of two incompatible object types removes the 'object' type.
 * Passing the Type by-value may allow the shape allocation to be reused.
 *
 * Examples:
 * - intersectionOf(number, string) -> never
 * - intersectionOf(number|string, string|null) -> string
 * - intersectionOf({a: string|null}, {a: string}) -> {a: string}
 */
Type intersectionOf(Type lhs, Type rhs);

/**
 * Returns the type covering the values 'type' does not hold. A type covered as a subset remains
 * covered as subset. The complement of an object shape loses its field constraints.
 *
 * Examples:
 * - complementOf(string) -> ~string (all types except string)
 * - complementOf(~string) -> string
 * - complementOf(string(S)) -> ~string(S) (all types including a subset of strings)
 * - complementOf(~string(S)) -> string(S)
 * - complementOf({a: number}) -> ~object(S) (all types including a subset of objects)
 *
 * Note that the type ~string does not allow string, whereas ~string(S) does allow strings, but
 * retains the subset extent. This enables complementOf(complementOf(string(S))) -> string(S).
 */
Type complementOf(Type type);

/**
 * Returns the set of BSON types that can compare equal to 'type' under BSON ordering: those sharing
 * its canonical type (numbers together, string and symbol together, eoo and undefined together).
 * Covered as a subset.
 */
Type equalityConstraintType(Type type);

/**
 * Returns a conservative set of types that can compare less than (or greater than, when 'less' is
 * false) some value in 'bound'. When 'inclusive' is true, equality is also allowed.
 */
Type orderingConstraintType(Type bound, bool less, bool inclusive);

}  // namespace mongo::pipeline::type_system
