// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/util/modules.h"

#include <cstdint>
#include <string>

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

    // Formats the four components for diagnostics.
    std::string toString() const;

private:
    static constexpr unsigned kTimePartitionBits = 16;
    static constexpr unsigned kMetaIndexBits = 32;
    static constexpr unsigned kTimeIndexBits = 8;
    static constexpr unsigned kCounterBits = 8;

    static_assert(kTimePartitionBits + kMetaIndexBits + kTimeIndexBits + kCounterBits == 64);

    uint64_t _bucketId;
};

}  // namespace mongo::timeseries::storage
