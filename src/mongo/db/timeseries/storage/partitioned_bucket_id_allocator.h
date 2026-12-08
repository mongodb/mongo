// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonobj.h"
#include "mongo/stdx/unordered_map.h"
#include "mongo/util/modules.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"

#include <cstdint>
#include <string>
#include <utility>

[[MONGO_MOD_PUBLIC]];

namespace mongo::timeseries::storage {

class PartitionedBucketId;

/**
 * Assigns metadata indexes and tracks bucket counters to generate partitioned bucket IDs.
 *
 * Maintains metadata-index assignments per collection and time partition, and advances bucket
 * counters as buckets are recorded as used. Calculates time components from measurement timestamps
 * when generating IDs. The caller decides when a new bucket is needed.
 */
class PartitionedBucketIdAllocator {
public:
    PartitionedBucketIdAllocator() = default;

    PartitionedBucketIdAllocator(const PartitionedBucketIdAllocator&) = delete;
    PartitionedBucketIdAllocator& operator=(const PartitionedBucketIdAllocator&) = delete;

    /**
     * Returns the existing metadata index, or allocates one, for normalized metadata within the
     * given collection and time partition.
     *
     * Indexes are allocated sequentially from zero within each (collection, time partition), so the
     * same metadata can have different indexes in different time partitions.
     */
    uint32_t getMetadataIndex(const UUID& collectionUUID,
                              uint32_t timePartition,
                              const BSONObj& normalizedMetadata);

    /**
     * Returns the next bucket counter for a series/window without advancing it. Returns zero
     * if no counter has been recorded.
     */
    uint8_t getBucketCounter(const UUID& collectionUUID,
                             uint32_t timePartition,
                             uint32_t metadataIndex,
                             uint32_t timeBucketIndex);

    /**
     * Records a bucket counter as used, advancing the next counter past it.
     */
    void noteBucketUsed(const UUID& collectionUUID, const PartitionedBucketId& bucketId);

    /**
     * Constructs a candidate ID for a new bucket from the measurement timestamp and the normalized
     * metadata.
     */
    PartitionedBucketId allocateBucketId(const UUID& collectionUUID,
                                         const Date_t& timestamp,
                                         const BSONObj& normalizedMetadata);

private:
    struct TimePartitionState {
        // Key: bytes of the normalized metadata object.
        // Value: its assigned metadata index.
        stdx::unordered_map<std::string, uint32_t> indexByMetadata;
        uint32_t nextMetadataIndex = 0;
        // Key: (metadata index, time bucket index), identifying a series and window.
        // Value: the next bucket counter for it. 16 bits, not 8, so it can hold 256 (one past the
        // max counter) instead of wrapping to 0 and reusing an ID.
        stdx::unordered_map<std::pair<uint32_t, uint32_t>, uint16_t> nextBucketCounter;
    };

    // Returns the state for a collection and time partition, or nullptr if there is none.
    TimePartitionState* _findTimePartitionState(const UUID& collectionUUID, uint32_t timePartition);

    // Key: collection UUID, then time partition.
    // Value: the allocation state for that partition.
    stdx::unordered_map<UUID, stdx::unordered_map<uint32_t, TimePartitionState>>
        _bucketIdAllocationStates;
};

}  // namespace mongo::timeseries::storage
