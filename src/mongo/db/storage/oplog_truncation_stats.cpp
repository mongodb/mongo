// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/storage/oplog_truncation_stats.h"

#include "mongo/platform/atomic.h"

namespace mongo::oplog_truncation {

namespace {

Atomic<int64_t> totalTimeTruncating;
Atomic<int64_t> truncateCount;
Atomic<int64_t> totalTimeApplyingTruncate;
Atomic<int64_t> appliedTruncateCount;
Atomic<int64_t> totalTimeRangeTruncate;
Atomic<int64_t> totalTimeEarliestTimestampRead;

}  // namespace

int64_t getTotalTimeTruncatingMicros() {
    return totalTimeTruncating.loadRelaxed();
}

int64_t getTruncateCount() {
    return truncateCount.loadRelaxed();
}

void recordTruncationStats(Microseconds elapsedMicros, int64_t markersTruncated) {
    totalTimeTruncating.fetchAndAddRelaxed(durationCount<Microseconds>(elapsedMicros));
    truncateCount.fetchAndAddRelaxed(markersTruncated);
}

int64_t getTotalTimeApplyingTruncateMicros() {
    return totalTimeApplyingTruncate.loadRelaxed();
}

int64_t getAppliedTruncateCount() {
    return appliedTruncateCount.loadRelaxed();
}

void recordAppliedTruncationStats(Microseconds elapsedMicros, int64_t entriesApplied) {
    totalTimeApplyingTruncate.fetchAndAddRelaxed(durationCount<Microseconds>(elapsedMicros));
    appliedTruncateCount.fetchAndAddRelaxed(entriesApplied);
}

int64_t getTotalTimeRangeTruncateMicros() {
    return totalTimeRangeTruncate.loadRelaxed();
}

void recordRangeTruncateTime(Microseconds elapsedMicros) {
    totalTimeRangeTruncate.fetchAndAddRelaxed(durationCount<Microseconds>(elapsedMicros));
}

int64_t getTotalTimeEarliestTimestampReadMicros() {
    return totalTimeEarliestTimestampRead.loadRelaxed();
}

void recordEarliestTimestampReadTime(Microseconds elapsedMicros) {
    totalTimeEarliestTimestampRead.fetchAndAddRelaxed(durationCount<Microseconds>(elapsedMicros));
}

}  // namespace mongo::oplog_truncation
