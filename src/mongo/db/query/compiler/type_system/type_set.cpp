// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/type_system/type_set.h"

#include "mongo/util/assert_util.h"

#include <array>
#include <bit>
#include <string>
#include <string_view>
#include <utility>

#include <fmt/format.h>

namespace mongo::pipeline::type_system::detail {
namespace {

/**
 * Bitmask of 'type', one bit per type.
 */
constexpr TypeMask typeMask(BSONType type) {
    switch (type) {
        case BSONType::minKey:
            return TypeMask{1} << 0;
        case BSONType::eoo:
            return TypeMask{1} << 1;
        case BSONType::numberDouble:
            return TypeMask{1} << 2;
        case BSONType::string:
            return TypeMask{1} << 3;
        case BSONType::object:
            return TypeMask{1} << 4;
        case BSONType::array:
            return TypeMask{1} << 5;
        case BSONType::binData:
            return TypeMask{1} << 6;
        case BSONType::undefined:
            return TypeMask{1} << 7;
        case BSONType::oid:
            return TypeMask{1} << 8;
        case BSONType::boolean:
            return TypeMask{1} << 9;
        case BSONType::date:
            return TypeMask{1} << 10;
        case BSONType::null:
            return TypeMask{1} << 11;
        case BSONType::regEx:
            return TypeMask{1} << 12;
        case BSONType::dbRef:
            return TypeMask{1} << 13;
        case BSONType::code:
            return TypeMask{1} << 14;
        case BSONType::symbol:
            return TypeMask{1} << 15;
        case BSONType::codeWScope:
            return TypeMask{1} << 16;
        case BSONType::numberInt:
            return TypeMask{1} << 17;
        case BSONType::timestamp:
            return TypeMask{1} << 18;
        case BSONType::numberLong:
            return TypeMask{1} << 19;
        case BSONType::numberDecimal:
            return TypeMask{1} << 20;
        case BSONType::maxKey:
            return TypeMask{1} << 21;
    }
    MONGO_UNREACHABLE;
}

template <typename It>
constexpr TypeMask typeMask(It first, It last) {
    TypeMask mask = 0;
    for (; first != last; ++first) {
        mask |= typeMask(*first);
    }
    return mask;
}

/// All BSONTypes.
constexpr std::array kAllTypes{
    BSONType::minKey,        BSONType::eoo,       BSONType::numberDouble, BSONType::string,
    BSONType::object,        BSONType::array,     BSONType::binData,      BSONType::undefined,
    BSONType::oid,           BSONType::boolean,   BSONType::date,         BSONType::null,
    BSONType::regEx,         BSONType::dbRef,     BSONType::code,         BSONType::symbol,
    BSONType::codeWScope,    BSONType::numberInt, BSONType::timestamp,    BSONType::numberLong,
    BSONType::numberDecimal, BSONType::maxKey};

constexpr std::int8_t kCanonicalTypeMin = canonicalizeBSONTypeUnsafeLookup(BSONType::minKey);
constexpr std::int8_t kCanonicalTypeMax = canonicalizeBSONTypeUnsafeLookup(BSONType::maxKey);

constexpr auto kCanonicalTypeMasks = [] {
    std::array<TypeMask, kCanonicalTypeMax - kCanonicalTypeMin + 1> masks{};
    for (BSONType type : kAllTypes) {
        const std::int8_t canonical = canonicalizeBSONTypeUnsafeLookup(type);
        masks[canonical - kCanonicalTypeMin] |= typeMask(type);
    }
    return masks;
}();

constexpr auto kLessCanonicalTypeMasks = [] {
    std::array<TypeMask, kCanonicalTypeMasks.size()> masks{};
    TypeMask lowerTypes = 0;
    for (size_t i = 0; i < masks.size(); ++i) {
        masks[i] = lowerTypes;
        lowerTypes |= kCanonicalTypeMasks[i];
    }
    return masks;
}();

/// A bitmask containing all BSONTypes.
constexpr TypeMask kAllTypesMask = typeMask(kAllTypes.begin(), kAllTypes.end());

/// Singleton types hold only one value.
constexpr std::array kSingletonTypes{
    BSONType::minKey, BSONType::eoo, BSONType::undefined, BSONType::null, BSONType::maxKey};

/// A bitmask containing all singleton types.
constexpr TypeMask kSingletonTypesMask = typeMask(kSingletonTypes.begin(), kSingletonTypes.end());

/// The types the 'number' alias stands for.
constexpr std::array kNumericTypes{
    BSONType::numberDouble, BSONType::numberInt, BSONType::numberLong, BSONType::numberDecimal};

/// A bitmask containing all types in the 'number' alias.
constexpr TypeMask kNumericTypesMask = typeMask(kNumericTypes.begin(), kNumericTypes.end());

/// Every type in the order for printing, which is based on BSON sort order.
constexpr std::array kTypesInPrintOrder{
    BSONType::minKey,       BSONType::eoo,       BSONType::undefined,  BSONType::null,
    BSONType::numberDouble, BSONType::numberInt, BSONType::numberLong, BSONType::numberDecimal,
    BSONType::string,       BSONType::symbol,    BSONType::object,     BSONType::array,
    BSONType::binData,      BSONType::oid,       BSONType::boolean,    BSONType::date,
    BSONType::timestamp,    BSONType::regEx,     BSONType::dbRef,      BSONType::code,
    BSONType::codeWScope,   BSONType::maxKey,
};

/**
 * Returns true if the numeric types are covered in full as the 'number' alias covers them,
 * which is when the alias can stand for all of them.
 */
bool canCollapseNumbers(const TypeSet& typeSet) {
    const TypeSet allNumbers = TypeSet::numbers(Extent::kAll);
    const TypeSet numbers = intersectionOf(typeSet, allNumbers);
    return numbers == allNumbers || numbers == TypeSet::numbers(Extent::kSubset);
}

/// Returns true if 'type' is one of the types the 'number' alias stands for.
bool isNumericType(BSONType type) {
    return typeMask(type) & kNumericTypesMask;
}

}  // namespace

std::string renderUnion(const TypeSet& typeSet, const std::string& objectRendering) {
    const bool collapseNumbers = canCollapseNumbers(typeSet);
    bool numberRendered = false;
    std::string rendered;
    for (auto type : kTypesInPrintOrder) {
        if (!typeSet.hasType(type)) {
            continue;
        }
        std::string_view name = typeName(type);
        if (isNumericType(type) && collapseNumbers) {
            // The 'number' alias stands for all four numeric types, so it is rendered once.
            if (numberRendered) {
                continue;
            }
            numberRendered = true;
            name = "number";
        }
        if (!rendered.empty()) {
            rendered += "|";
        }
        if (type == BSONType::object && !objectRendering.empty()) {
            rendered += objectRendering;
            continue;
        }
        rendered += name;
        if (isSubset(typeSet.getExtent(type))) {
            rendered += "(S)";
        }
    }
    return rendered;
}

std::string renderNegation(const TypeSet& typeSet) {
    const std::string negatedUnion = renderUnion(complementOf(typeSet));
    if (negatedUnion.find('|') == std::string::npos) {
        return fmt::format("~{}", negatedUnion);
    }
    return fmt::format("~({})", negatedUnion);
}

TypeSet::TypeSet(TypeMask types, TypeMask subsetTypes)
    : _types(types),
      // Singleton types are always Extent::kAll.
      _subsetTypes(subsetTypes & ~kSingletonTypesMask) {
    // A type not in the set cannot be covered as a subset.
    dassert((_subsetTypes & ~_types) == 0);
    // Other bits should not be used.
    dassert((_types & ~kAllTypesMask) == 0);
}

TypeSet::TypeSet(BSONType type, Extent extent)
    : TypeSet(typeMask(type), isSubset(extent) ? typeMask(type) : 0) {}

TypeSet TypeSet::any() {
    return TypeSet(kAllTypesMask, 0);
}

TypeSet TypeSet::never() {
    return TypeSet(0, 0);
}

TypeSet TypeSet::fromValue(const Value& value) {
    return TypeSet(value.getType(), Extent::kSubset);
}

TypeSet TypeSet::fromMatcherTypeSet(const MatcherTypeSet& matcherTypeSet) {
    // The 'number' alias is stored separately in MatcherTypeSet.
    TypeMask types = matcherTypeSet.allNumbers ? kNumericTypesMask : 0;
    types |= typeMask(matcherTypeSet.bsonTypes.begin(), matcherTypeSet.bsonTypes.end());
    return TypeSet(types, 0);
}

TypeSet TypeSet::numbers(Extent extent) {
    return TypeSet(kNumericTypesMask, isSubset(extent) ? kNumericTypesMask : 0);
}

bool TypeSet::hasType(BSONType type) const {
    return (_types & typeMask(type));
}

bool TypeSet::hasOnlyType(BSONType type) const {
    return _types == typeMask(type);
}

bool TypeSet::isSingletonType() const {
    return std::popcount(_types) == 1 && (_types & kSingletonTypesMask) != 0;
}

bool TypeSet::isNever() const {
    return _types == 0;
}

Extent TypeSet::getExtent(BSONType type) const {
    return (_subsetTypes & typeMask(type)) ? Extent::kSubset : Extent::kAll;
}

Extent TypeSet::getExtent() const {
    return _subsetTypes ? Extent::kSubset : Extent::kAll;
}

std::string TypeSet::toDebugString() const {
    if (*this == any()) {
        return "any";
    }
    if (*this == never()) {
        return "never";
    }

    // The complement of the union of the types that are not covered may be a shorter string.
    // This will happen generally when more types are included than excluded.
    // Since the four numeric types print as 'number' it is easier to produce this string and
    // compare the length than to try to count how many types will be rendered.
    const std::string negative = renderNegation(*this);

    const std::string positive = renderUnion(*this);
    return negative.size() < positive.size() ? negative : positive;
}

TypeMask TypeSet::extentAllTypes() const {
    return _types & ~_subsetTypes;
}

TypeSet unionOf(TypeSet lhs, TypeSet rhs) {
    TypeMask types = lhs._types | rhs._types;
    // A type covered in full on either side stays covered in full.
    TypeMask all = lhs.extentAllTypes() | rhs.extentAllTypes();
    // All other types as subsets.
    TypeMask subset = (lhs._subsetTypes | rhs._subsetTypes) & ~all;
    return TypeSet(types, subset);
}

TypeSet intersectionOf(TypeSet lhs, TypeSet rhs) {
    TypeMask types = lhs._types & rhs._types;
    // A type covered only in subset on either side remains subset,
    // and types not covered on either side are dropped.
    TypeMask subsets = (lhs._subsetTypes | rhs._subsetTypes) & types;
    return TypeSet(types, subsets);
}

TypeSet complementOf(TypeSet typeSet) {
    // The complement of a type covered as subset is also a subset of the same type.
    // Types covered in full are cleared, and types not covered become covered in full.
    TypeMask types = (typeSet._subsetTypes | ~typeSet._types) & kAllTypesMask;
    return TypeSet(types, typeSet._subsetTypes);
}

TypeSet equalityConstraintType(BSONType type) {
    const auto canonical = canonicalizeBSONType(type);
    const TypeMask types = kCanonicalTypeMasks[canonical - kCanonicalTypeMin];
    return TypeSet(types, types);
}

TypeSet equalityConstraintType(TypeSet type) {
    if (type == TypeSet::any()) {
        return type;
    }
    TypeSet result = TypeSet::never();
    for (BSONType bsonType : kAllTypes) {
        if (type.hasType(bsonType)) {
            result = unionOf(std::move(result), equalityConstraintType(bsonType));
        }
    }
    return result;
}

TypeSet orderingConstraintType(TypeSet bound, bool less, bool inclusive) {
    TypeSet result = TypeSet::never();
    for (BSONType type : kAllTypes) {
        if (!bound.hasType(type)) {
            continue;
        }

        const auto index = canonicalizeBSONType(type) - kCanonicalTypeMin;
        const TypeMask typeMask = kCanonicalTypeMasks[index];
        const TypeMask lowerMask = kLessCanonicalTypeMasks[index];
        const bool includeSingletons = less ? inclusive : !inclusive;
        const TypeMask boundaryMask =
            includeSingletons ? typeMask : typeMask & ~kSingletonTypesMask;
        TypeSet lowerOrEqual(lowerMask | boundaryMask, boundaryMask);

        // For number|string, a > bound can hold for numbers when bound is a number.
        // Complement each bound separately: complementing their union would exclude those numbers.
        result = unionOf(std::move(result),
                         less ? std::move(lowerOrEqual) : complementOf(std::move(lowerOrEqual)));
    }
    return result;
}

}  // namespace mongo::pipeline::type_system::detail
