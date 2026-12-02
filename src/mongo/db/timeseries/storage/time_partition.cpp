// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/timeseries/storage/time_partition.h"

#include "mongo/util/duration.h"

namespace mongo::timeseries::storage {

namespace {
// Duration::count() is constexpr, unlike durationCount().
constexpr int64_t kMillisPerHour = Milliseconds{Hours{1}}.count();
constexpr int64_t kMillisPerWeek = Milliseconds{Days{7}}.count();
}  // namespace

TimePartitionAndIndex getTimePartitionAndIndex(Date_t time) {
    // Timestamps outside the supported range (before the epoch, or past week 65535) are not
    // handled yet.
    const int64_t millis = time.toMillisSinceEpoch();
    const int64_t weeks = millis / kMillisPerWeek;

    // At most 167, which fits in uint8_t.
    const int64_t hours = (millis % kMillisPerWeek) / kMillisPerHour;

    return {static_cast<uint16_t>(weeks), static_cast<uint8_t>(hours)};
}

}  // namespace mongo::timeseries::storage
