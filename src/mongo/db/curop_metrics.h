// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/util/modules.h"

#include <cstdint>

namespace [[MONGO_MOD_PUBLIC]] mongo {

class OperationContext;

// Updates the global counter metrics from the CurOp of an OperationContext.
// This is mainly used on primaries or secondaries during requests handling.
void recordCurOpMetrics(OperationContext* opCtx);

// Similar to recordCurOpMetrics, but mainly used on secondaries to collect
// metrics during oplog application.
void recordCurOpMetricsOplogApplication(OperationContext* opCtx);

/**
 * Tracks non-ticketed execution intervals for a single aggregation command. An aggregation pipeline
 * releases its execution ticket between storage-read stages (e.g. $cursor) and in-memory stages
 * (e.g. $sort, $group). These intervals are recorded per-opCtx and flushed to global counters by
 * recordCurOpMetrics().
 */
struct AggNonTicketedIntervalTracker {
    int64_t intervalStartTick{0};       // TickSource::Tick when the current interval started
    int64_t intervalStartCpuNanos{-1};  // thread CPU time at interval start; -1 if not recorded
    bool hasIntervalStart{false};       // true while a non-ticketed interval is in progress
    bool hadLongInterval{false};        // true if any completed interval exceeded the threshold
    int64_t longIntervalCount{0};       // # of completed intervals that exceeded the threshold
    int64_t longIntervalTotalMs{0};     // cumulative ms in those intervals
    int64_t longIntervalMaxMs{0};       // longest single interval that exceeded the threshold
    int64_t longIntervalCpuNanos{0};    // CPU time spent inside those intervals

    // Totals over every completed interval, whether or not it exceeded the threshold.
    bool hadAnyInterval{false};
    int64_t allIntervalCount{0};
    int64_t allWallMicros{0};
    int64_t allCpuNanos{0};

    // Does nothing if an interval is already open, so a repeated open cannot discard the time
    // accumulated since the first one.
    void openInterval(int64_t startTick, int64_t startCpuNanos = -1) {
        if (hasIntervalStart) {
            return;
        }
        intervalStartTick = startTick;
        intervalStartCpuNanos = startCpuNanos;
        hasIntervalStart = true;
    }

    // CPU time is attributed only when a start value was recorded (-1 means no CPU timer) and the
    // end value is not earlier. Both readings come from the root CurOp's timer, so an earlier end
    // value is a fault that should not happen. We drop the CPU sample instead of asserting or
    // logging, since this is only a metric.
    void closeInterval(int64_t elapsedMs,
                       int64_t elapsedMicros,
                       int64_t endCpuNanos,
                       int64_t threshold) {
        hasIntervalStart = false;
        const int64_t cpuNanos =
            (intervalStartCpuNanos >= 0 && endCpuNanos >= intervalStartCpuNanos)
            ? endCpuNanos - intervalStartCpuNanos
            : 0;
        hadAnyInterval = true;
        allIntervalCount++;
        allWallMicros += elapsedMicros;
        allCpuNanos += cpuNanos;
        if (elapsedMs >= threshold) {
            longIntervalCount++;
            longIntervalTotalMs += elapsedMs;
            longIntervalCpuNanos += cpuNanos;
            if (elapsedMs > longIntervalMaxMs)
                longIntervalMaxMs = elapsedMs;
            hadLongInterval = true;
        }
    }
};

// Returns a reference to the per-opCtx non-ticketed interval tracker.
AggNonTicketedIntervalTracker& getAggNonTicketedIntervalTracker(OperationContext* opCtx);

// Returns the configured threshold (ms) for a "long" non-ticketed interval, reusing the
// execution-control delinquency parameter for consistency.
int64_t aggNonTicketedIntervalThresholdMillis();

// Returns the calling operation's thread CPU time so far in nanoseconds, or 0 if unavailable.
// Must be called on the thread that runs the operation.
int64_t aggNonTicketedThreadCpuNanos(OperationContext* opCtx);

// Closes the tracker's current interval if one is open, recording it against the threshold.
// Called from both DSCatalogResourceHandleBase::acquire() (mid-command re-acquisition) and
// _flushAggNonTicketedStats() (command end).
void closeAggNonTicketedIntervalIfOpen(AggNonTicketedIntervalTracker& tracker,
                                       OperationContext* opCtx);

/**
 * Takes an operation that holds its own execution ticket (a write issued by $merge or $out) out of
 * the aggregate's open non-ticketed interval. Closes the interval if one is open, and reopens it
 * when destroyed. Nested guards resume only at the outermost level, since the inner ones find
 * nothing open.
 */
class ScopedPauseAggNonTicketedInterval {
public:
    explicit ScopedPauseAggNonTicketedInterval(OperationContext* opCtx);
    ~ScopedPauseAggNonTicketedInterval();

    ScopedPauseAggNonTicketedInterval(const ScopedPauseAggNonTicketedInterval&) = delete;
    ScopedPauseAggNonTicketedInterval& operator=(const ScopedPauseAggNonTicketedInterval&) = delete;

private:
    OperationContext* _opCtx;
    bool _wasOpen{false};
};

}  // namespace mongo
