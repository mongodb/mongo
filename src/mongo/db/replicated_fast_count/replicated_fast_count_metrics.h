// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/timestamp.h"
#include "mongo/util/modules.h"
#include "mongo/util/time_support.h"

namespace [[MONGO_MOD_PUBLIC]] mongo {

class ServiceContext;

namespace replicated_fast_count {

struct CheckpointWriteCounts {
    size_t entryWriteCount;
    size_t insertCount;
    size_t updateCount;

    bool operator==(const CheckpointWriteCounts&) const = default;
};

}  // namespace replicated_fast_count

/**
 * Free functions wrapping the ReplicatedFastCountManager OpenTelemetry metric instruments. All
 * metrics are reported via OTel and serverStatus.
 */
void setTailerIsRunning(bool running);
void setFlusherIsRunning(bool running);

void incrementFlushFailureCount();
void incrementTailerFailureCount();
void incrementRetriedFlushCount();
void incrementRetriedTailerScanCount();

void incrementInsertCount();

void incrementUpdateCount();

void incrementWatermarksWrittenCount();
void incrementTailerWatermarksSeenCount();
void incrementValidatorSuccessCount();
void incrementValidatorFailureCount();
void incrementEntriesValidatedCount(int64_t count);
void incrementHashesValidatedCount(int64_t count);
void incrementWatermarksRecordedCount();
void incrementWatermarksEvictedCount(int64_t count);
void incrementCheckpointsSkippedCount(int64_t count);
void setValidationPendingIntervals(int64_t count);
void setValidationIntervalLagSecs(int64_t lagSecs);

/**
 * Accumulates the time the flusher spent blocked in
 * `SizeCountCheckpointBuffer::awaitCheckoutForFlush()` waiting for the oplog tailer to cut a
 * batch at a watermark.
 */
void recordWatermarkAwaitTime(Milliseconds waitTime);

/**
 * Records metrics for a successful flush. Updates flush timing, success count, flushed-document
 * counters, and the insert/update write counters from `writeCounts`.
 */
void recordFlush(Milliseconds duration, replicated_fast_count::CheckpointWriteCounts writeCounts);

/**
 * Records metrics for a call to `mergeAndValidate()`, regardless if a checkpoint was validated or
 * not.
 */
void recordValidatorCall(Milliseconds duration);

/**
 * Free functions for recording checkpoint oplog scan metrics. These functions are safe to call from
 * any code in the checkpoint scan path.
 */
void recordCheckpointOplogEntryProcessed();
void recordCheckpointOplogEntrySkipped();
void recordCheckpointSizeCountEntryProcessed(int count = 1);

/**
 * Records the timestamp of the most recently applied oplog entry observed from the replication
 * coordinator and refreshes the `oplog_lag_secs` gauge. Intended to be called from an
 * OpTimeObserver registered with ReplicationCoordinator::addAppliedOpTimeObserver.
 */
void recordAppliedOpTime(const Timestamp& ts);

/**
 * Records the timestamp of the most recently persisted fastcount checkpoint and refreshes the
 * `oplog_lag_secs` gauge. Called from `ReplicatedFastCountManager::initializeMetadata()` to seed
 * from disk at startup, and from `ReplicatedFastCountOpObserver`'s on-commit hook on every write
 * to `config.fast_count_metadata_store_timestamps` (primary path and secondary oplog-apply path).
 */
void recordCheckpointAdvanced(const Timestamp& ts);

/**
 * Registers an OpTimeObserver with the replication coordinator that feeds the `oplog_lag_secs`
 * gauge. Should be called once per ServiceContext; calling more than once just registers extra
 * (idempotent) observer instances.
 */
void registerAppliedOpTimeObserver(ServiceContext* svcCtx);

/**
 * Clears the cached applied/checkpoint timestamps that back the `oplog_lag_secs` gauge. Tests that
 * need to exercise the pre-first-checkpoint state must call this — the underlying atomics live in
 * a file-scope namespace and persist across tests.
 */
void resetOplogLagState_ForTest();

}  // namespace mongo
