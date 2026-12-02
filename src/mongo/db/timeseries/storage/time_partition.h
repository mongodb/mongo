// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/util/modules.h"
#include "mongo/util/time_support.h"

#include <cstdint>
#include <string>

[[MONGO_MOD_PUBLIC]];
namespace mongo::timeseries::storage {

/**
 * The time components of a PartitionedBucketId, derived from a measurement timestamp. The field
 * widths match the corresponding fields of the bucket ID.
 */
struct TimePartitionAndIndex {
    // Whole weeks since the Unix epoch.
    uint16_t timePartition;
    // Hour within the time partition, in [0, 167].
    uint8_t timeIndex;

    bool operator==(const TimePartitionAndIndex&) const = default;

    // Used by the unit test framework to print readable assertion failures.
    std::string toString() const {
        return "{timePartition: " + std::to_string(timePartition) +
            ", timeIndex: " + std::to_string(timeIndex) + "}";
    }
};

/**
 * Derives the time partition and time index for a measurement timestamp.
 *
 * Time partitions are one week long and time indexes are one hour long, with the Unix epoch as the
 * origin. The epoch (1970-01-01) was a Thursday, so partitions are aligned to Thursday 00:00 UTC
 * and not to a calendar week boundary.
 *
 * Timestamps before the epoch and timestamps whose time partition does not fit in 16 bits (week
 * 65536 onwards, around the year 3227) are outside the supported range, and the result for them is
 * unspecified.
 *
 * TODO(SERVER-140693): Reject out-of-range timestamps.
 */
TimePartitionAndIndex getTimePartitionAndIndex(Date_t time);

}  // namespace mongo::timeseries::storage
