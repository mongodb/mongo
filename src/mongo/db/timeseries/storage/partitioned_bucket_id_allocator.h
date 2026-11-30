// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonobj.h"
#include "mongo/util/modules.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"

#include <cstdint>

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
};

}  // namespace mongo::timeseries::storage
