// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/type_system/type.h"

#include "mongo/bson/bsontypes.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/ctype.h"
#include "mongo/util/str_escape.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>

#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo::pipeline::type_system {

using TypeSet = detail::TypeSet;

namespace {

/// Returns 'typeSet' with 'type' removed.
TypeSet withoutType(TypeSet typeSet, BSONType type) {
    return intersectionOf(typeSet, complementOf(TypeSet(type, Extent::kAll)));
}

/// Returns the type of unset fields (any or missing).
Type impliedType(Open open) {
    return isOpen(open) ? Type::any() : Type::missing();
}

/// Returns true if the object is not constrained by a shape.
bool isAnyObject(const detail::Shape& shape) {
    return shape.fields.empty() && isOpen(shape.open);
}

/// Returns the type of the field.
Type getFieldType(const detail::Shape& shape, std::string_view fieldName) {
    if (const Type* named = shape.fields.find(fieldName)) {
        return *named;
    }
    return impliedType(shape.open);
}

/// Stores 'fieldType' for 'fieldName', leaving a field of the implied type unnamed.
void storeField(detail::Shape& shape, std::string_view fieldName, Type fieldType) {
    if (fieldType == impliedType(shape.open)) {
        shape.fields.erase(fieldName);
        return;
    }
    shape.fields.set(fieldName, std::move(fieldType));
}

/// Removes the object type from 'typeSet' and clears 'shape', which is what a 'never' field means.
void clearShape(TypeSet& typeSet, detail::Shape& shape) {
    typeSet = withoutType(typeSet, BSONType::object);
    shape = {};
}

/**
 * Returns pair [mergeInto, mergeFrom] set such that mergeInto is preferably uniquely owned.
 */
auto orderForMerge(detail::Shape lhs, detail::Shape rhs) {
    const bool preferRhs = lhs.fields.isShared() != rhs.fields.isShared()
        ? lhs.fields.isShared()
        : rhs.fields.size() > lhs.fields.size();
    if (preferRhs) {
        return std::make_pair(std::move(rhs), std::move(lhs));
    }
    return std::make_pair(std::move(lhs), std::move(rhs));
}

/// Returns true if 'lhs' and 'rhs' describe the same objects through the same storage.
bool sameShape(const detail::Shape& lhs, const detail::Shape& rhs) {
    return lhs.open == rhs.open && lhs.fields.sameStorage(rhs.fields);
}

/**
 * Returns the shape of the objects 'lhs' and 'rhs' describe when their fields are combined with
 * 'combine'. 'open' specifies the value for the resulting shape.
 * Removes the object type from 'typeSet' and clears the shape if any field becomes 'never'.
 */
template <typename Combine>
detail::Shape mergeShapes(
    TypeSet& typeSet, detail::Shape lhs, detail::Shape rhs, Open open, Combine combine) {
    // Fields combine the same way whichever shape they come from, so either may be merged into.
    auto [mergeInto, mergeFrom] = orderForMerge(std::move(lhs), std::move(rhs));
    bool hasNeverField = false;
    mergeInto.fields.merge(mergeFrom.fields,
                           impliedType(mergeInto.open),
                           impliedType(mergeFrom.open),
                           impliedType(open),
                           [&](Type lhsField, Type rhsField) {
                               Type merged = combine(std::move(lhsField), std::move(rhsField));
                               hasNeverField = hasNeverField || merged == Type::never();
                               return merged;
                           });
    mergeInto.open = open;
    if (hasNeverField) {
        clearShape(typeSet, mergeInto);
    }
    return mergeInto;
}

/// Escapes field names and adds quotes when needed.
std::string escapeFieldName(std::string_view fieldName) {
    if (std::all_of(fieldName.begin(), fieldName.end(), [](unsigned char c) {
            return std::isalnum(c) != 0;
        })) {
        return std::string{fieldName};
    }
    return fmt::format("\"{}\"", str::escapeForJSON(fieldName));
}

/// Renders the objects 'shape' describes, such as '{x: number}' or '{x: number, ...}'.
std::string renderShape(const detail::Shape& shape) {
    std::string rendered = "{";
    for (const auto& [fieldName, fieldType] : shape.fields) {
        if (rendered.size() > 1) {
            rendered += ", ";
        }
        rendered += escapeFieldName(fieldName);
        rendered += ": ";
        rendered += fieldType.toDebugString();
    }
    if (isOpen(shape.open)) {
        // An open shape naming no field is not stored, so a field always precedes this.
        rendered += ", ...";
    }
    rendered += "}";
    return rendered;
}

}  // namespace

Type::Type(BSONType type, Extent extent) : Type(TypeSet(type, extent)) {}

// A default shape leaves every object covered, so there is no extent to narrow here.
Type::Type(TypeSet typeSet) : _typeSet(typeSet) {}

Type::Type(TypeSet typeSet, detail::Shape shape) : _typeSet(typeSet), _shape(std::move(shape)) {
    if (isAnyObject(_shape)) {
        // The shape carries no information in this case.
        return;
    }
    tassert(13459102,
            "Type should include object when a shape is specified",
            _typeSet.hasType(BSONType::object));
    // If we have a shape, we only represent a subset of all objects.
    _typeSet = intersectionOf(typeSet, complementOf(TypeSet(BSONType::object, Extent::kSubset)));
}

Type Type::any() {
    return Type(TypeSet::any());
}

Type Type::never() {
    return Type(TypeSet::never());
}

Type Type::missing() {
    return Type(BSONType::eoo, Extent::kAll);
}

Type Type::null() {
    return Type(BSONType::null, Extent::kAll);
}

Type Type::anyObject() {
    return Type(BSONType::object, Extent::kAll);
}

Type Type::someObject() {
    return Type(BSONType::object, Extent::kSubset);
}

Type Type::anyArray() {
    return Type(BSONType::array, Extent::kAll);
}

Type Type::someArray() {
    return Type(BSONType::array, Extent::kSubset);
}

Type Type::anyScalar() {
    return complementOf(unionOf(Type::anyObject(), Type::anyArray()));
}

Type Type::anyNumber() {
    return numbers(Extent::kAll);
}

Type Type::someNumber() {
    return numbers(Extent::kSubset);
}

Type Type::numbers(Extent extent) {
    return Type(TypeSet::numbers(extent));
}

Type Type::fromValue(const Value& value, bool populateObjectFields) {
    if (!value.isObject() || !populateObjectFields) {
        return Type(TypeSet::fromValue(value));
    }
    detail::Shape shape;
    shape.open = Open::kNo;
    for (auto it = value.getDocument().fieldIterator(); it.more();) {
        auto [fieldName, fieldValue] = it.next();
        if (shape.fields.find(fieldName)) {
            // Duplicate fields are not handled, return broad object type.
            return Type(BSONType::object, Extent::kSubset);
        }
        storeField(shape, fieldName, fromValue(fieldValue, populateObjectFields));
    }
    return Type(TypeSet::fromValue(value), std::move(shape));
}

Type Type::fromMatcherTypeSet(const MatcherTypeSet& matcherTypeSet) {
    return Type(TypeSet::fromMatcherTypeSet(matcherTypeSet));
}

Type Type::object(const StringMap<Type>& fields, Open open) {
    detail::Shape shape;
    shape.open = open;
    for (const auto& [name, type] : fields) {
        if (type == Type::never()) {
            return type;
        }
        if (type != impliedType(open)) {
            shape.fields.set(name, type);
        }
    }
    return Type(TypeSet(BSONType::object, Extent::kSubset), std::move(shape));
}

TypeSet Type::getTypeSet_forTest() const {
    return _typeSet;
}

const detail::Shape& Type::getShape_forTest() const {
    return _shape;
}

bool Type::hasType(BSONType type) const {
    return _typeSet.hasType(type);
}

bool Type::hasOnlyType(BSONType type) const {
    return _typeSet.hasOnlyType(type);
}

bool Type::isSingletonType() const {
    return _typeSet.isSingletonType();
}

bool Type::intersects(const Type& other) const {
    return !intersectionOf(*this, other).isNever();
}

bool Type::isNever() const {
    return _typeSet.isNever();
}

Extent Type::getExtent(BSONType type) const {
    return _typeSet.getExtent(type);
}

Extent Type::getExtent() const {
    return _typeSet.getExtent();
}

bool Type::hasValue(const Value& value) const {
    if (!_typeSet.hasType(value.getType())) {
        return false;
    }
    if (!value.isObject()) {
        return true;
    }
    const Document document = value.getDocument();
    for (const auto& [fieldName, fieldType] : _shape.fields) {
        if (!fieldType.hasValue(document.getField(std::string_view(fieldName)))) {
            return false;
        }
    }
    if (isOpen(_shape.open)) {
        return true;
    }
    for (auto it = document.fieldIterator(); it.more();) {
        if (!_shape.fields.find(it.next().first)) {
            return false;
        }
    }
    return true;
}

Type Type::getField(std::string_view fieldName) const {
    tassert(13459103,
            "Type should include object to be able to have a field",
            _typeSet.hasType(BSONType::object));
    return getFieldType(_shape, fieldName);
}

bool canPathBeArray(const Type& type, PathView path) {
    Type current = type;
    for (std::string_view component : path.components()) {
        if (current.hasType(BSONType::array)) {
            return true;
        }
        if (!current.hasType(BSONType::object)) {
            return false;
        }

        current = current.getField(component);
    }
    return current.hasType(BSONType::array);
}

Type getPathType(const Type& type, PathView path) {
    Type current = type;
    for (std::string_view component : path.components()) {
        if (current.hasType(BSONType::array)) {
            return Type::any();
        }
        bool canBeObject = current.hasType(BSONType::object);
        bool canBeScalar = current.intersects(Type::anyScalar());
        current = canBeObject ? current.getField(component) : Type::never();
        if (canBeScalar) {
            current = unionOf(std::move(current), Type::missing());
        }
    }
    return current.hasType(BSONType::array) ? Type::any() : current;
}

void Type::setField(std::string_view fieldName, Type fieldType) {
    tassert(13459104,
            "Type should include object to be able to set a field",
            _typeSet.hasType(BSONType::object));
    if (fieldType == never()) {
        // A field which can hold no value leaves no object to describe.
        *this = Type(withoutType(_typeSet, BSONType::object));
        return;
    }
    storeField(_shape, fieldName, std::move(fieldType));
    *this = Type(_typeSet, std::move(_shape));
}

void Type::clearFields() {
    *this = Type(_typeSet);
}

bool Type::operator==(const Type& other) const {
    return _typeSet == other._typeSet && _shape == other._shape;
}

std::string Type::toDebugString() const {
    if (isAnyObject(_shape)) {
        return _typeSet.toDebugString();
    }
    const std::string shape = renderShape(_shape);
    const std::string negative =
        fmt::format("{}|{}", renderNegation(withoutType(_typeSet, BSONType::object)), shape);
    const std::string positive = renderUnion(_typeSet, shape);
    return negative.size() < positive.size() ? negative : positive;
}

Type unionOf(Type lhs, Type rhs) {
    auto typeSet = unionOf(lhs._typeSet, rhs._typeSet);
    const bool lhsHasObject = lhs._typeSet.hasType(BSONType::object);
    const bool rhsHasObject = rhs._typeSet.hasType(BSONType::object);
    if (!lhsHasObject && !rhsHasObject) {
        return Type(typeSet);
    }
    // A side covering no object contributes no object to describe.
    if (!lhsHasObject) {
        return Type(typeSet, std::move(rhs._shape));
    }
    if (!rhsHasObject) {
        return Type(typeSet, std::move(lhs._shape));
    }
    if (sameShape(lhs._shape, rhs._shape)) {
        // Quick identity check.
        return Type(typeSet, std::move(lhs._shape));
    }
    if (isAnyObject(lhs._shape) || isAnyObject(rhs._shape)) {
        // A side covering every object leaves every object covered.
        return Type(typeSet);
    }
    // Union the individual fields in the shapes. Fields union the same way whichever shape they
    // come from, so either may be the one merged into.
    const Open open = lhs._shape.open || rhs._shape.open;
    auto merged = mergeShapes(typeSet,
                              std::move(lhs._shape),
                              std::move(rhs._shape),
                              open,
                              [](Type lhsField, Type rhsField) {
                                  return unionOf(std::move(lhsField), std::move(rhsField));
                              });
    return Type(typeSet, std::move(merged));
}

Type intersectionOf(Type lhs, Type rhs) {
    auto typeSet = intersectionOf(lhs._typeSet, rhs._typeSet);
    if (!typeSet.hasType(BSONType::object)) {
        return Type(typeSet);
    }
    if (sameShape(lhs._shape, rhs._shape)) {
        // Quick identity check.
        return Type(typeSet, std::move(lhs._shape));
    }
    // A side covering every object narrows no field, which leaves the other side's shape.
    if (isAnyObject(lhs._shape)) {
        return Type(typeSet, std::move(rhs._shape));
    }
    if (isAnyObject(rhs._shape)) {
        return Type(typeSet, std::move(lhs._shape));
    }
    // Fields intersect the same way whichever shape they come from, so either may be the one
    // merged into.
    const Open open = lhs._shape.open && rhs._shape.open;
    auto merged = mergeShapes(typeSet,
                              std::move(lhs._shape),
                              std::move(rhs._shape),
                              open,
                              [](Type lhsField, Type rhsField) {
                                  return intersectionOf(std::move(lhsField), std::move(rhsField));
                              });
    return Type(typeSet, std::move(merged));
}

Type complementOf(Type type) {
    // We cannot represent the complement of a shape. If we have a shape, the object type is already
    // 'kSubset', so the complement will also have object(S).
    return Type(complementOf(type._typeSet));
}

Type equalityConstraintType(Type type) {
    return Type(equalityConstraintType(type._typeSet));
}

Type orderingConstraintType(Type bound, bool less, bool inclusive) {
    return Type(orderingConstraintType(bound._typeSet, less, inclusive));
}

}  // namespace mongo::pipeline::type_system
