// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status_with.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/util/modules.h"

#include <compare>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

[[MONGO_MOD_PUBLIC]];
namespace mongo::timeseries::storage {

/**
 * Packed 64-bit bucket identifier, from most to least significant bits:
 * [time partition: 16][meta index: 32][time index: 8][counter: 8].
 * The meta index identifies a series within a partition, and the time index selects a window
 * within that partition. The counter distinguishes buckets for the same series/window.
 */
class PartitionedBucketId {
public:
    /**
     * Decodes a PartitionedBucketId from a BSON element.
     */
    static StatusWith<PartitionedBucketId> parse(const BSONElement& elem);

    PartitionedBucketId(uint16_t timePartition, uint32_t metaIdx, uint8_t timeIdx, uint8_t inc)
        : _bucketId((static_cast<uint64_t>(timePartition)
                     << (kCounterBits + kTimeIndexBits + kMetaIndexBits)) |
                    (static_cast<uint64_t>(metaIdx) << (kCounterBits + kTimeIndexBits)) |
                    (static_cast<uint64_t>(timeIdx) << kCounterBits) | static_cast<uint64_t>(inc)) {
    }

    uint32_t getTimePartition() const {
        return static_cast<uint32_t>(_bucketId >> (kCounterBits + kTimeIndexBits + kMetaIndexBits));
    }

    uint32_t getMetaIndex() const {
        return static_cast<uint32_t>(_bucketId >> (kCounterBits + kTimeIndexBits));
    }

    uint32_t getTimeIndex() const {
        return static_cast<uint32_t>((_bucketId >> kCounterBits) &
                                     ((uint64_t{1} << kTimeIndexBits) - 1));
    }

    uint32_t getCounter() const {
        return static_cast<uint32_t>(_bucketId & ((uint64_t{1} << kCounterBits) - 1));
    }

    uint64_t getValue() const {
        return _bucketId;
    }

    bool operator==(const PartitionedBucketId&) const = default;
    auto operator<=>(const PartitionedBucketId&) const = default;

    template <typename H>
    friend H AbslHashValue(H h, const PartitionedBucketId& id) {
        return H::combine(std::move(h), id._bucketId);
    }

    /**
     * Appends this bucket ID to builder under fieldName in an order-preserving BSON representation.
     */
    void appendToBuilder(BSONObjBuilder* builder, std::string_view fieldName) const;

    /**
     * Supports use of PartitionedBucketId with the BSON macro and builder stream syntax:
     *     BSON("_id" << bucketId)
     */
    friend void appendToBson(BSONObjBuilder& builder,
                             std::string_view fieldName,
                             const PartitionedBucketId& value) {
        value.appendToBuilder(&builder, fieldName);
    }

    // Formats the four components for diagnostics.
    std::string toString() const;

private:
    explicit constexpr PartitionedBucketId(uint64_t value) : _bucketId(value) {}

    static constexpr unsigned kTimePartitionBits = 16;
    static constexpr unsigned kMetaIndexBits = 32;
    static constexpr unsigned kTimeIndexBits = 8;
    static constexpr unsigned kCounterBits = 8;

    static_assert(kTimePartitionBits + kMetaIndexBits + kTimeIndexBits + kCounterBits == 64);

    uint64_t _bucketId;
};

}  // namespace mongo::timeseries::storage
