// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/timeseries/storage/partitioned_bucket_id_allocator.h"

#include "mongo/util/assert_util.h"

#include <limits>
#include <string>
#include <string_view>

namespace mongo::timeseries::storage {

uint32_t PartitionedBucketIdAllocator::getMetadataIndex(const UUID& collectionUUID,
                                                        uint32_t timePartition,
                                                        const BSONObj& normalizedMetadata) {
    auto& state = _metaIndexes[collectionUUID][timePartition];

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

}  // namespace mongo::timeseries::storage
