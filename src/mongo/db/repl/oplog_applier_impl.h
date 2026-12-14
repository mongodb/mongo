// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#pragma once

#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/db/multi_key_path_tracker.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/repl/initial_sync/initial_syncer.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/repl/oplog_applier.h"
#include "mongo/db/repl/oplog_buffer.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/oplog_entry_or_grouped_inserts.h"
#include "mongo/db/repl/oplog_writer.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/replication_consistency_markers.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/replication_state_transition_lock_guard.h"
#include "mongo/db/transaction/session_record_update.h"
#include "mongo/executor/task_executor.h"
#include "mongo/util/concurrency/thread_pool.h"
#include "mongo/util/functional.h"
#include "mongo/util/modules.h"

#include <vector>

namespace [[MONGO_MOD_PUBLIC]] mongo {
class FailPoint;

namespace repl {

/**
 * Applies oplog entries.
 * Primarily used to apply batches of operations fetched from a sync source during steady state
 * replication and initial sync.
 *
 * When used for steady state replication, runs a thread that reads batches of operations from
 * an oplog buffer populated through the BackgroundSync interface, writes them into the oplog
 * collection, and applies the batch of operations.
 */
class OplogApplierImpl : public OplogApplier {
public:
    /**
     * Constructs this OplogApplier with specific options.
     * During steady state replication, _run() obtains batches of operations to apply
     * from the oplogBuffer. During the oplog application phase, the batch of operations is
     * distributed across writer threads in 'workerPool'. Each writer thread applies its own vector
     * of operations using 'func'. The writer thread pool is not owned by us.
     */
    OplogApplierImpl(executor::TaskExecutor* executor,
                     OplogBuffer* oplogBuffer,
                     Observer* observer,
                     ReplicationCoordinator* replCoord,
                     ReplicationConsistencyMarkers* consistencyMarkers,
                     StorageInterface* storageInterface,
                     const Options& options,
                     ThreadPool* workerPool);
    OplogApplierImpl(const OplogApplierImpl&) = delete;
    OplogApplierImpl& operator=(const OplogApplierImpl&) = delete;

    void fillWriterVectors_forTest(OperationContext* opCtx,
                                   std::vector<OplogEntry>* ops,
                                   std::vector<std::vector<ApplierOperation>>* writerVectors,
                                   std::vector<std::vector<OplogEntry>>* derivedOps) noexcept;

private:
    /**
     * Runs oplog application in a loop until shutdown() is called.
     * Retrieves operations from the OplogBuffer in batches that will be applied in parallel using
     * applyOplogBatch().
     */
    void _run(OplogBuffer* oplogBuffer) override;

    /**
     * Applies a batch of oplog entries by writing the oplog entries to the local oplog and then
     * using a set of threads to apply the operations. It writes all entries to the oplog, but only
     * applies entries with timestamp >= beginApplyingTimestamp.
     *
     * If the batch application is successful, returns the optime of the last op applied, which
     * should be the last op in the batch.
     * Returns ErrorCodes::CannotApplyOplogWhilePrimary if the node has become primary.
     *
     * To provide crash resilience, this function will advance the persistent value of 'minValid'
     * to at least the last optime of the batch. If 'minValid' is already greater than or equal
     * to the last optime of this batch, it will not be updated.
     */
    StatusWith<OpTime> _applyOplogBatch(OperationContext* opCtx,
                                        std::vector<OplogEntry> ops) override;

    void _fillWriterVectors(OperationContext* opCtx,
                            std::vector<OplogEntry>* ops,
                            std::vector<std::vector<ApplierOperation>>* writerVectors,
                            std::vector<std::vector<OplogEntry>>* derivedOps,
                            std::vector<SessionRecordUpdate>* recordUpdates) noexcept;

    /**
     * Allocates the buffers where replicated metadata deltas are accumulated by worker threads
     * during oplog application and merged during validation.
     *
     * This function must be called before oplog application begins because the buffers are used
     * during oplog application.
     *
     * If continuous internode validation is enabled, returns a vector with size `nWorkers`.
     * Otherwise, returns `boost::none`.
     */
    boost::optional<replicated_fast_count::ValidatorBuffers> _initValidatorBuffers(
        OperationContext* opCtx, size_t nWorkers);

    // Not owned by us.
    ReplicationCoordinator* const _replCoord;

    // Pool of worker threads for writing ops to the databases.
    // Not owned by us.
    ThreadPool* const _workerPool;

    StorageInterface* const _storageInterface;

    std::unique_ptr<OplogWriter> _oplogWriter;

    // Disable coalescing of transaction table updates to preserve identical update chains for keys
    // on both the primary and secondary.
    bool _disableTransactionUpdateCoalescing;

    // Used for replicated metadata checkpoint validation. Initialized on the first validated batch.
    boost::optional<UUID> _oplogUuid;

protected:
    // Marked as protected for use in unit tests.
    /**
     * This function is used by the thread pool workers to write ops to the db.
     * It modifies the passed-in vector, and callers should not make any assumptions about the
     * state of the vector after calling. The OplogEntry objects themselves are not modified.
     *
     * This function has been marked as virtual to allow certain unit tests to skip oplog
     * application.
     */
    [[MONGO_MOD_FILE_PRIVATE]] virtual Status applyOplogBatchPerWorker(
        OperationContext* opCtx,
        std::vector<ApplierOperation>& ops,
        WorkerMultikeyPathInfo& workerMultikeyPathInfo,
        bool isDataConsistent);
};

/**
 * Increments the repl.apply.ops counter by 'n'.
 */
void incrementReplApplyOps(int64_t n);

/**
 * Returns the current value of the repl.apply.ops counter.
 */
int64_t getReplApplyOpsCount();

/**
 * Applies either a single oplog entry or a set of grouped insert operations.
 * Count each log op application as a separate operation, for reporting purposes
 */
Status applyOplogEntryOrGroupedInserts(
    OperationContext* opCtx,
    const OplogEntryOrGroupedInserts& entryOrGroupedInserts,
    OplogApplication::Mode oplogApplicationMode,
    bool isDataConsistent,
    boost::optional<IncrementOpsAppliedStatsFn> incrementOpsAppliedStatsFn = boost::none);

/**
 * Blocks while the 'pauseBatchApplicationBeforeCompletion' fail point is enabled, after a batch's
 * writes have been applied but before the batch is allowed to complete and lastApplied is
 * advanced.
 *
 * The fail point is entered only once the entire batch has been applied: the classic applier
 * calls this after the whole batch has been applied, and the pipelined applier's advancer calls
 * it after every worker has applied its slice, right before publication.
 *
 * When 'pipelinedWorkerPauseFailPoint' is non-null (true in POA), the function requires that fail
 * point to also be enabled so workers cannot start the next batch's slices while held.
 */
void pauseBatchApplicationBeforeCompletionAndLastAppliedAdvancement(
    const OplogApplier* applier, FailPoint* pipelinedWorkerPauseFailPoint = nullptr);

/**
 * Blocks while the 'pauseBatchApplicationAfterWritingOplogEntries' fail point is enabled, after a
 * batch's oplog entries have been written but before any of them are applied.
 */
void pauseBatchApplicationAfterWritingOplogEntriesAndBeforeApplication(OperationContext* opCtx);

}  // namespace repl
}  // namespace mongo
