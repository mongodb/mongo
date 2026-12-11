// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/util/modules.h"

#include <bit>
#include <cstdint>
#include <string>
#include <string_view>

#include <boost/optional/optional.hpp>
#include <fmt/format.h>

namespace mongo {

/**
 * `CollectionHash` is a 64-bit hash used by continuous internode validation. One or more hashes can
 * be combined using the commutative ^ (XOR) operator.
 */
class [[MONGO_MOD_PUBLIC]] CollectionHash {
public:
    explicit constexpr CollectionHash(uint64_t bits) : _bits{bits} {}

    bool operator==(const CollectionHash&) const = default;

    constexpr CollectionHash& operator^=(CollectionHash other) {
        _bits ^= other._bits;
        return *this;
    }

    constexpr CollectionHash operator^(CollectionHash other) const {
        CollectionHash result = *this;
        result ^= other;
        return result;
    }

    std::string toString() const {
        return fmt::format("0x{:016x}", _bits);
    }

    /**
     * IDL deserializer for the custom `collectionHash` type.
     */
    static CollectionHash deserialize(const BSONElement& element) {
        return CollectionHash{static_cast<uint64_t>(element.Long())};
    }

    /**
     * IDL serializer for the custom `collectionHash` type.
     */
    void serialize(std::string_view fieldName, BSONObjBuilder* builder) const {
        builder->append(fieldName, std::bit_cast<int64_t>(_bits));
    }

private:
    uint64_t _bits{0};
};

/**
 * Appends the hash to a BSON object under `fieldName` as a signed BSON long. Supports use of
 * `CollectionHash` with the BSON macro:
 *     BSON("hash" << hash) -> { hash: NumberLong("...") }
 */
inline void appendToBson(BSONObjBuilder& bob,
                         std::string_view fieldName,
                         const CollectionHash& hash) {
    hash.serialize(fieldName, &bob);
}

// The XOR identity and the hash of an empty collection is 0.
[[MONGO_MOD_PUBLIC]] inline constexpr CollectionHash kEmptyCollectionValidationHash{0};

/**
 * Combines two collection hashes with XOR.
 *
 * If `lhs` or `rhs` is `boost::none`, the returned value is also `boost::none`.
 */
[[MONGO_MOD_PUBLIC]] inline boost::optional<CollectionHash> combineValidationHashes(
    boost::optional<CollectionHash> lhs, boost::optional<CollectionHash> rhs) {
    if (!lhs || !rhs) {
        return boost::none;
    }
    return *lhs ^ *rhs;
}

}  // namespace mongo
