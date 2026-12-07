// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/util/duration.h"
#include "mongo/util/modules.h"

#include <cstdint>

/**
 * Cumulative oplog truncation statistics, reported in the 'oplogTruncation' serverStatus section.
 *
 * A node either truncates its oplog itself or applies 'truncateRange' oplog entries written by a
 * node that does. The two are recorded separately because they measure different work: truncating
 * covers choosing a marker and writing the entry, applying covers only applying it. The step timers
 * cover the storage engine's part of either.
 */
namespace mongo::oplog_truncation {

/**
 * Cumulative amount of time spent truncating the oplog (microseconds). Updated once per
 * individual truncate marker truncated.
 */
[[MONGO_MOD_PUBLIC]] int64_t getTotalTimeTruncatingMicros();

/**
 * Cumulative number of truncate markers truncated from the oplog.
 */
[[MONGO_MOD_PUBLIC]] int64_t getTruncateCount();

/**
 * Records time spent truncating markers from the oplog.
 */
[[MONGO_MOD_PUBLIC]] void recordTruncationStats(Microseconds elapsedMicros,
                                                int64_t markersTruncated);

/**
 * Cumulative amount of time spent applying oplog 'truncateRange' entries for the oplog
 * (microseconds). Includes time spent on applies that fail.
 */
[[MONGO_MOD_PUBLIC]] int64_t getTotalTimeApplyingTruncateMicros();

/**
 * Cumulative number of oplog 'truncateRange' entries for the oplog applied successfully.
 */
[[MONGO_MOD_PUBLIC]] int64_t getAppliedTruncateCount();

/**
 * Records time spent applying oplog 'truncateRange' entries for the oplog and the number applied
 * successfully in that time.
 */
[[MONGO_MOD_PUBLIC]] void recordAppliedTruncationStats(Microseconds elapsedMicros,
                                                       int64_t entriesApplied);

/**
 * Cumulative time spent in the storage engine's range truncate of the oplog (microseconds).
 * Counts every attempt including ones that throw or are later rolled back.
 */
[[MONGO_MOD_PUBLIC]] int64_t getTotalTimeRangeTruncateMicros();

[[MONGO_MOD_PUBLIC]] void recordRangeTruncateTime(Microseconds elapsedMicros);

/**
 * Cumulative time spent reading the oplog's new earliest timestamp after a range truncate
 * (microseconds). Counts every attempt including ones that throw or are later rolled back.
 */
[[MONGO_MOD_PUBLIC]] int64_t getTotalTimeEarliestTimestampReadMicros();

[[MONGO_MOD_PUBLIC]] void recordEarliestTimestampReadTime(Microseconds elapsedMicros);

}  // namespace mongo::oplog_truncation
