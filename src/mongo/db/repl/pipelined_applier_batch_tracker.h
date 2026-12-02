// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/multi_key_path_tracker.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/replicated_fast_count/size_count_checkpoint_validator.h"
#include "mongo/db/validate/validate_state.h"
#include "mongo/stdx/condition_variable.h"
#include "mongo/util/duration.h"
#include "mongo/util/modules.h"
#include "mongo/util/time_support.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

#include <boost/optional.hpp>

namespace mongo::repl {

/**
 * Tracks dispatched oplog batches in FIFO order with a shared remaining-workers counter per batch,
 * for use with the pipelined oplog applier. A single dispatcher registers batches in the tracker
 * before scheduling its work, workers report completion, and a single consumer removes completed
 * batches without skipping over an in-flight batch. A popped batch keeps the tracker busy until
 * publication of that batch finishes, so an idle tracker has no unpublished work.
 */
class [[MONGO_MOD_PUBLIC]] PipelinedApplierBatchTracker {
public:
    struct InflightBatch {
        OpTimeAndWallTime lastOpTime;
        std::shared_ptr<std::atomic<uint32_t>> remainingWorkers;
        // `ops` holds the original batch entries (possibly mutated by retry-image rectification);
        // `derivedOps` holds pseudo-operations.
        // These serve as the backing memory for the ApplierOperation pointers that are passed to
        // worker threads. Therefore it's important that they outlive the worker threads as they
        // are applying the batch.
        std::vector<OplogEntry> ops;
        std::vector<std::vector<OplogEntry>> derivedOps;
        // Cumulative byte count across both `ops` and `derivedOps`.
        uint64_t batchBytes = 0;
        // Total number of ops across `ops` and `derivedOps`.
        uint64_t batchOpCount = 0;
        // Cumulative byte size of the original oplog entries as received, before routing.
        uint64_t receivedBytes = 0;
        // Worker results are visible after remainingWorkers reaches zero.
        std::shared_ptr<std::vector<WorkerMultikeyPathInfo>> multikeyMetadata;
        std::chrono::steady_clock::time_point constructionTime;
        // MODE_IX on the validation lock held for the lifetime of this batch: constructed by the
        // dispatcher before dispatch, destroyed by the advancer once the published batch is
        // destroyed, releasing the lock.
        // Validate grabs this lock in MODE_S when it runs, and therefore oplog application and
        // validation can't run concurrently: if validate is running, POA will queue behind it and
        // vice versa to acquire this lock.
        // Multiple batches of POA can hold the lock at once as the lock can be grabbed by several
        // callers in MODE_IX at the same time.
        std::unique_ptr<collection_validation::BatchValidationLock> validateLock;
        boost::optional<replicated_fast_count::ValidatorBuffers> validatorBuffers;
    };

    // Registers a batch before dispatch and returns the counter shared by its worker slices.
    std::shared_ptr<std::atomic<uint32_t>> addBatch(InflightBatch batch, uint32_t numWorkers);

    struct BackpressureReason {
        uint64_t opsOverThreshold;
        uint64_t bytesOverThreshold;
        uint64_t opLimit;
        uint64_t byteLimit;
    };
    static boost::optional<BackpressureReason> backpressureNecessary(uint64_t opCount,
                                                                     uint64_t byteCount,
                                                                     uint64_t opLimit,
                                                                     uint64_t byteLimit);

    // Returns whether the current in-flight batches require backpressure.
    boost::optional<BackpressureReason> backpressureNecessary() const;

    // Waits until below both capacity limits or the deadline, returning any remaining backpressure.
    boost::optional<BackpressureReason> waitForCapacity(Date_t deadline);

    // Signals completion of one worker slice and notifies the consumer when its batch is complete.
    // Called from the worker thread.
    void onWorkerCompletion(const std::shared_ptr<std::atomic<uint32_t>>& remainingWorkers);

    // Checks for a completed front batch for up to maxWaitTime, pops it if ready, otherwise returns
    // boost::none. Sets the tracker state to busy.
    boost::optional<InflightBatch> popCompletedBatch(Milliseconds maxWaitTime);

    // Finishes publication of the popped batch, including all of its side effects. Sets the tracker
    // state to idle.
    void onBatchPublished();

    // Waits for all batches and publication side effects to finish with dispatch paused.
    void waitUntilIdle();

    // Stops the consumer after all batches have been published with dispatch paused.
    void shutdown();

    // Returns whether consumer shutdown has been requested.
    bool isShutdown() const;

private:
    mutable std::mutex _mutex;
    stdx::condition_variable _cv;
    stdx::condition_variable _idleCv;
    stdx::condition_variable _capacityCv;
    std::deque<InflightBatch> _inflightBatches;  // (M)
    uint64_t _inflightBytes = 0;                 // (M)
    uint64_t _inflightOpCount = 0;               // (M)
    bool _advancerBusy = false;                  // (M)
    bool _shutdown = false;                      // (M)
};

}  // namespace mongo::repl
