// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/util/modules.h"

namespace mongo::stage_builder {

/**
 * The signature of an expression is the set of all the types that the Value produced at runtime
 * can assume (including TypeTags::Nothing).
 *
 * Signatures form a lattice ordered by set inclusion, where 'isSubset()' is the ordering,
 * 'include()' is the join and 'intersect()' is the meet:
 *
 *                              kAnyType                     top, every type
 *                             /        \
 *                            /          \
 *                   kNumericType      kNullishType   ...    unions of several types
 *                       /    \          /     \
 *                      /      \        /       \
 *            {NumberInt32}    ...   {Null}   kNothingType   atoms, exactly one type
 *                      \      |       |       /
 *                       \     |       |      /
 *                             kNoType                       bottom, the empty set
 *
 * The top, 'kAnyType', means nothing is known about the value, so it is the only safe assumption
 * to make about an expression whose type has not been inferred. A default-constructed signature is
 * 'kAnyType' for this reason.
 *
 * The bottom, 'kNoType', means the expression never produces a value at all because evaluating it
 * does not return. It is different from 'kNothingType', which describes an expression that does
 * return, producing the value Nothing. An expression that returns a value always has at least one
 * type in its signature.
 */
struct TypeSignature {
    using MaskType = uint64_t;
    struct AllTypesTag {};

    // For all valid TypeSignatures, the highest bit of the mask will always be 0.
    static constexpr unsigned int highBitIdx = 8 * sizeof(MaskType) - 1;

    static_assert(8 * sizeof(MaskType) > static_cast<size_t>(sbe::value::TypeTags::TypeTagsMax));

    // Predefined constants for common types.
    static const TypeSignature kAnyType, kBlockType, kCellType, kAnyScalarType, kAnyBSONType,
        kArrayType, kBooleanType, kDateTimeType, kNothingType, kNullishType, kNumericType,
        kObjectType, kStringType, kCollatableType;

    // The bottom of the lattice, the empty set. Used for an expression that never returns, such as
    // a call to fail(). It is also the identity element of 'include()'.
    static const TypeSignature kNoType;

    constexpr TypeSignature() noexcept;

    constexpr TypeSignature(MaskType mask) noexcept : typesMask(mask) {}

    constexpr TypeSignature(AllTypesTag) noexcept
        : typesMask((1ull << static_cast<size_t>(sbe::value::TypeTags::TypeTagsMax)) - 1u) {}

    constexpr bool operator==(const TypeSignature& o) const {
        return o.typesMask == typesMask;
    }

    // Return whether this signature is a strict subset of the other signature.
    constexpr bool isSubset(TypeSignature other) const {
        return (typesMask & other.typesMask) == typesMask;
    }
    // Return whether this signature shares at least one type with the other signature.
    constexpr bool containsAny(TypeSignature other) const {
        return (typesMask & other.typesMask) != 0;
    }
    // Return whether no type is encoded in the signature.
    constexpr bool isEmpty() const {
        return typesMask == 0;
    }
    // Return a new signature containing all the types of this signature plus the ones from the
    // other signature.
    constexpr TypeSignature include(TypeSignature other) const {
        return TypeSignature{typesMask | other.typesMask};
    }
    // Return a new signature containing all the types of this signature minus the ones from the
    // other signature.
    constexpr TypeSignature exclude(TypeSignature other) const {
        return TypeSignature{typesMask & ~other.typesMask};
    }
    // Return a new signature containing all the types in common between this signature and the
    // other signature.
    constexpr TypeSignature intersect(TypeSignature other) const {
        return TypeSignature{typesMask & other.typesMask};
    }
    // Return whether all the types in this signature can be safely compared with all the types in
    // the other signature.
    bool canCompareWith(TypeSignature other) const;

    std::string debugString() const;

    // Simple bitmask using one bit for each enum in the TypeTags definition. Defaults to every
    // type, which is 'kAnyType'.
    MaskType typesMask;
};

// Return the signature corresponding to the given SBE type.
constexpr TypeSignature getTypeSignature(sbe::value::TypeTags type) {
    uint8_t tagIndex = static_cast<uint8_t>(type);
    return TypeSignature{1ull << tagIndex};
}

template <typename Head, typename... Tail>
constexpr TypeSignature getTypeSignature(Head type, Tail... tail) {
    return getTypeSignature(type).include(getTypeSignature(tail...));
}

inline constexpr TypeSignature TypeSignature::kAnyType{TypeSignature::AllTypesTag{}};
inline constexpr TypeSignature TypeSignature::kNoType{0};
inline constexpr TypeSignature TypeSignature::kBlockType =
    getTypeSignature(sbe::value::TypeTags::valueBlock);
inline constexpr TypeSignature TypeSignature::kCellType =
    getTypeSignature(sbe::value::TypeTags::cellBlock);
inline constexpr TypeSignature TypeSignature::kAnyScalarType = TypeSignature::kAnyType.exclude(
    getTypeSignature(sbe::value::TypeTags::cellBlock, sbe::value::TypeTags::valueBlock));

// Types that can represent a value stored in the database, excluding internal types.
inline constexpr TypeSignature TypeSignature::kAnyBSONType =
    getTypeSignature(sbe::value::TypeTags::Nothing,
                     sbe::value::TypeTags::NumberInt32,
                     sbe::value::TypeTags::NumberInt64,
                     sbe::value::TypeTags::NumberDouble,
                     sbe::value::TypeTags::NumberDecimal,
                     sbe::value::TypeTags::Date,
                     sbe::value::TypeTags::Timestamp,
                     sbe::value::TypeTags::Boolean,
                     sbe::value::TypeTags::Null,
                     sbe::value::TypeTags::StringSmall,
                     sbe::value::TypeTags::StringBig,
                     sbe::value::TypeTags::Array,
                     sbe::value::TypeTags::InternalHashSet,
                     sbe::value::TypeTags::Object,
                     sbe::value::TypeTags::ObjectId,
                     sbe::value::TypeTags::MinKey,
                     sbe::value::TypeTags::MaxKey,
                     sbe::value::TypeTags::bsonObject,
                     sbe::value::TypeTags::bsonArray,
                     sbe::value::TypeTags::bsonString,
                     sbe::value::TypeTags::bsonSymbol,
                     sbe::value::TypeTags::bsonObjectId,
                     sbe::value::TypeTags::bsonBinData,
                     sbe::value::TypeTags::bsonUndefined,
                     sbe::value::TypeTags::bsonRegex,
                     sbe::value::TypeTags::bsonJavascript,
                     sbe::value::TypeTags::bsonDBPointer,
                     sbe::value::TypeTags::bsonCodeWScope);

inline constexpr TypeSignature TypeSignature::kArrayType =
    getTypeSignature(sbe::value::TypeTags::Array,
                     sbe::value::TypeTags::InternalHashSet,
                     sbe::value::TypeTags::bsonArray);
inline constexpr TypeSignature TypeSignature::kBooleanType =
    getTypeSignature(sbe::value::TypeTags::Boolean);
inline constexpr TypeSignature TypeSignature::kDateTimeType =
    getTypeSignature(sbe::value::TypeTags::Date, sbe::value::TypeTags::Timestamp);
inline constexpr TypeSignature TypeSignature::kNothingType =
    getTypeSignature(sbe::value::TypeTags::Nothing);
inline constexpr TypeSignature TypeSignature::kNullishType = getTypeSignature(
    sbe::value::TypeTags::Nothing, sbe::value::TypeTags::Null, sbe::value::TypeTags::bsonUndefined);
inline constexpr TypeSignature TypeSignature::kNumericType =
    getTypeSignature(sbe::value::TypeTags::NumberInt32,
                     sbe::value::TypeTags::NumberInt64,
                     sbe::value::TypeTags::NumberDecimal,
                     sbe::value::TypeTags::NumberDouble);
inline constexpr TypeSignature TypeSignature::kObjectType =
    getTypeSignature(sbe::value::TypeTags::Object, sbe::value::TypeTags::bsonObject);
inline constexpr TypeSignature TypeSignature::kStringType =
    getTypeSignature(sbe::value::TypeTags::StringSmall,
                     sbe::value::TypeTags::StringBig,
                     sbe::value::TypeTags::bsonString);
inline constexpr TypeSignature TypeSignature::kCollatableType =
    TypeSignature::kStringType.include(getTypeSignature(sbe::value::TypeTags::bsonSymbol))
        .include(TypeSignature::kArrayType)
        .include(TypeSignature::kObjectType);

constexpr TypeSignature::TypeSignature() noexcept : typesMask(kAnyType.typesMask) {}

// An alternative to 'boost::optional<TypeSignature>' that is more compact.
class OptTypeSignature {
public:
    using MaskType = TypeSignature::MaskType;

    // For all valid TypeSignatures, the highest bit of the mask will always be 0. For the
    // special "sentinel" value ('sentinelMaskVal'), the highest bit of the mask is set to 1.
    static constexpr MaskType sentinelMaskVal = 1ull << TypeSignature::highBitIdx;

    OptTypeSignature() noexcept = default;

    OptTypeSignature(TypeSignature ts) noexcept : _ts(ts) {}

    OptTypeSignature(boost::optional<TypeSignature> ts) noexcept
        : _ts(ts ? *ts : TypeSignature{sentinelMaskVal}) {}

    operator bool() const noexcept {
        return has_value();
    }
    TypeSignature operator*() const {
        tassert(8455818, "Expected OptTypeSignature to have value", has_value());
        return _ts;
    }

    bool has_value() const {
        return _ts.typesMask != sentinelMaskVal;
    }
    void reset() {
        _ts = TypeSignature{sentinelMaskVal};
    }
    boost::optional<TypeSignature> get() const noexcept {
        return has_value() ? boost::make_optional(_ts) : boost::none;
    }
    void set(const OptTypeSignature& ots) noexcept {
        *this = ots;
    }

private:
    TypeSignature _ts{sentinelMaskVal};
};

static_assert(TypeSignature::kAnyType.typesMask != OptTypeSignature::sentinelMaskVal,
              "kAnyType must be distinguishable from OptTypeSignature's sentinel value");

// Return the set of SBE types encoded in the provided signature that can be stored in a BSON
// object.
std::vector<sbe::value::TypeTags> getBSONTypesFromSignature(TypeSignature signature);

}  // namespace mongo::stage_builder
