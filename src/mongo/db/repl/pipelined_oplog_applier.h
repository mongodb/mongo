// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/db/multi_key_path_tracker.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/repl/oplog_applier.h"
#include "mongo/db/repl/oplog_buffer.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/pipelined_applier_advancer.h"
#include "mongo/db/repl/pipelined_applier_batch_tracker.h"
#include "mongo/db/repl/pipelined_applier_worker_pool.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/util/modules.h"

#include <vector>

namespace mongo::repl {

/**
 * An oplog applier that applies batches concurrently rather than one at a time. A dispatcher
 * routes each batch's ops onto persistent worker threads with individual queues and immediately
 * proceeds to the next batch, while an advancer thread publishes lastApplied from a FIFO queue of
 * fully-applied batches.
 */
class [[MONGO_MOD_PUBLIC]] PipelinedOplogApplier final : public OplogApplier {
    PipelinedOplogApplier(const PipelinedOplogApplier&) = delete;
    PipelinedOplogApplier& operator=(const PipelinedOplogApplier&) = delete;

public:
    PipelinedOplogApplier(executor::TaskExecutor* executor,
                          OplogBuffer* oplogBuffer,
                          Observer* observer,
                          ReplicationCoordinator* replCoord,
                          StorageInterface* storageInterface,
                          const Options& options,
                          size_t numWorkers);

    ~PipelinedOplogApplier() override;

private:
    // A batch split into per-worker work items but not yet registered with the batch tracker.
    struct RoutedBatch {
        PipelinedApplierBatchTracker::InflightBatch batch;
        std::vector<PipelinedApplierWorkerPool::WorkItem> items;
        uint32_t participatingWorkers = 0;
        int64_t opsDispatched = 0;
    };

    void _run(OplogBuffer* oplogBuffer) override;

    // Waits for dispatch capacity.
    void _waitForCapacity();

    StatusWith<OpTime> _applyOplogBatch(OperationContext* opCtx,
                                        std::vector<OplogEntry> ops) override;

    /**
     * Dispatches the batch to the worker pool. Performs the "drain, dispatch, drain" sequence for
     * batches that must be applied serialized. Before baseline adoption, a validation-enabled batch
     * with a checkpoint also waits through its publication before returning. Otherwise, returns
     * immediately after dispatch. Expects that the batch has been processed by the
     * OplogApplierBatcher (i.e. DDL operations sit alone, etc).
     */
    void _dispatchBatch(OperationContext* opCtx, std::vector<OplogEntry> ops);

    /**
     * Takes the batch's validation lock, then derives and splits its oplog entries into per-worker
     * work items. Records the batch's checkpoint entries in the validator when validation is
     * enabled for the batch.
     */
    [[nodiscard]] RoutedBatch _routeBatch(OperationContext* opCtx,
                                          PipelinedApplierBatchTracker::InflightBatch batch);

    // Registers a routed batch with the batch tracker and enqueues its work items.
    void _dispatchBatchToWorkers(RoutedBatch routed);

    // Waits for all worker tasks and publication side effects to finish with dispatch paused.
    void _drainWorkers();

    // Publishes a completed batch's replication progress and wakes oplog waiters.
    void _publishBatch(const PipelinedApplierBatchTracker::InflightBatch& batch);

    ReplicationCoordinator* const _replCoord;
    StorageInterface* const _storageInterface;

    bool _disableTransactionUpdateCoalescing = false;

    boost::optional<UUID> _oplogUuid;

    // Tracks dispatched batches in FIFO order and signals when their workers finish.
    PipelinedApplierBatchTracker _batchTracker;

    // Persistent worker threads that consume dispatched work items.
    PipelinedApplierWorkerPool _workerPool;

    // Declared last so the advancer shuts down before the workers and batch tracker are destroyed.
    PipelinedApplierAdvancer _advancer;
};

// Applies a worker slice and records its multikey metadata and validation deltas.
[[nodiscard]] Status applyWorkItem(OperationContext* opCtx,
                                   const OplogApplier::Options& options,
                                   const PipelinedApplierWorkerPool::WorkItem& item,
                                   WorkerMultikeyPathInfo* multikeyPathInfo);

// Allocates a batch's worker buffers when checkpoint validation is enabled.
void preparePipelinedBatchValidation(OperationContext* opCtx,
                                     const OplogApplier::Options& options,
                                     PipelinedApplierBatchTracker::InflightBatch& batch,
                                     size_t numWorkers);

// Merges and validates a completed batch's deltas through its final timestamp.
void validatePipelinedBatch(OperationContext* opCtx,
                            const PipelinedApplierBatchTracker::InflightBatch& batch,
                            replicated_fast_count::SizeCountCheckpointValidator& validator,
                            UUID oplogUuid);

/**
 * Applies 'item' on the current worker thread, fasserting on any failure.
 * Records multikey changes from the work item. 'applier' is used to detect applier shutdown while
 * paused at the pauseBatchApplicationBeforeCompletion fail point and may be null when the caller
 * has no applier lifecycle (e.g. unit tests).
 */
void consumeWorkItem(size_t workerIdx,
                     const OplogApplier::Options& options,
                     const PipelinedApplierWorkerPool::WorkItem& item,
                     PipelinedApplierBatchTracker& batchTracker,
                     const OplogApplier* applier = nullptr);

/**
 * Returns whether a batch must be applied serialized ("drain, dispatch, drain") because it
 * contains an entry that must not be applied concurrently with its neighbors. `lastApplied` is
 * this applier's lastApplied timestamp: entries with later timestamps may belong to batches
 * still in flight, so a batch whose entries depend on those batches must be applied serialized.
 */
bool batchMustBeAppliedSerialized(OplogApplication::Mode mode,
                                  Timestamp lastApplied,
                                  const std::vector<OplogEntry>& ops);

}  // namespace mongo::repl
