// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/timeseries/storage/partitioned_bucket_id.h"

#include <fmt/format.h>

namespace mongo::timeseries::storage {

std::string PartitionedBucketId::toString() const {
    return fmt::format("{{timePartition: {}, metaIndex: {}, timeIndex: {}, counter: {}}}",
                       getTimePartition(),
                       getMetaIndex(),
                       getTimeIndex(),
                       getCounter());
}

}  // namespace mongo::timeseries::storage
