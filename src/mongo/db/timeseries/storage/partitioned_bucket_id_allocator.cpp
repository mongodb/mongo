// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/timeseries/storage/partitioned_bucket_id_allocator.h"

#include "mongo/db/timeseries/storage/partitioned_bucket_id.h"
#include "mongo/db/timeseries/storage/time_partition.h"
#include "mongo/util/assert_util.h"

#include <algorithm>
#include <limits>
#include <string>
#include <string_view>

namespace mongo::timeseries::storage {

uint32_t PartitionedBucketIdAllocator::getMetadataIndex(const UUID& collectionUUID,
                                                        uint32_t timePartition,
                                                        const BSONObj& normalizedMetadata) {
    auto& state = _bucketIdAllocationStates[collectionUUID][timePartition];

    const std::string_view key(normalizedMetadata.objdata(),
                               static_cast<size_t>(normalizedMetadata.objsize()));
    if (auto it = state.indexByMetadata.find(key); it != state.indexByMetadata.end()) {
        return it->second;
    }

    uassert(14010700,
            "Exhausted the metadata index space for a time partition",
            state.nextMetadataIndex != std::numeric_limits<uint32_t>::max());
    const uint32_t index = state.nextMetadataIndex++;
    state.indexByMetadata.emplace(std::string(key), index);
    return index;
}

auto PartitionedBucketIdAllocator::_findTimePartitionState(const UUID& collectionUUID,
                                                           uint32_t timePartition)
    -> TimePartitionState* {
    const auto collectionIt = _bucketIdAllocationStates.find(collectionUUID);
    if (collectionIt == _bucketIdAllocationStates.end()) {
        return nullptr;
    }
    const auto partitionIt = collectionIt->second.find(timePartition);
    return partitionIt == collectionIt->second.end() ? nullptr : &partitionIt->second;
}

uint8_t PartitionedBucketIdAllocator::getBucketCounter(const UUID& collectionUUID,
                                                       uint32_t timePartition,
                                                       uint32_t metadataIndex,
                                                       uint32_t timeBucketIndex) {
    const auto* state = _findTimePartitionState(collectionUUID, timePartition);
    if (!state) {
        return 0;
    }
    const auto counterIt = state->nextBucketCounter.find({metadataIndex, timeBucketIndex});
    if (counterIt == state->nextBucketCounter.end()) {
        return 0;
    }

    uassert(14050500,
            "Exhausted the bucket counters for a series and time window",
            counterIt->second <= std::numeric_limits<uint8_t>::max());
    return static_cast<uint8_t>(counterIt->second);
}

void PartitionedBucketIdAllocator::noteBucketUsed(const UUID& collectionUUID,
                                                  const PartitionedBucketId& bucketId) {
    auto* state = _findTimePartitionState(collectionUUID, bucketId.getTimePartition());

    // Metadata indexes are handed out sequentially from zero, so an index at or past the next one
    // was never allocated.
    tassert(14050501,
            "Noted a bucket whose metadata index was not allocated",
            state && bucketId.getMetaIndex() < state->nextMetadataIndex);

    auto& next = state->nextBucketCounter[{bucketId.getMetaIndex(), bucketId.getTimeIndex()}];
    next = std::max(next, static_cast<uint16_t>(bucketId.getCounter() + 1));
}

PartitionedBucketId PartitionedBucketIdAllocator::allocateBucketId(
    const UUID& collectionUUID, const Date_t& timestamp, const BSONObj& normalizedMetadata) {
    const auto [timePartition, timeIndex] = getTimePartitionAndIndex(timestamp);
    const auto metadataIndex = getMetadataIndex(collectionUUID, timePartition, normalizedMetadata);
    const auto counter = getBucketCounter(collectionUUID, timePartition, metadataIndex, timeIndex);
    return PartitionedBucketId(timePartition, metadataIndex, timeIndex, counter);
}

}  // namespace mongo::timeseries::storage
