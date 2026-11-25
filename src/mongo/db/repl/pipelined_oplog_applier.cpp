// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/repl/pipelined_oplog_applier.h"

#include "mongo/db/admission/execution_control/execution_admission_context.h"
#include "mongo/db/admission/ticketing/admission_context.h"
#include "mongo/db/client.h"
#include "mongo/db/multi_key_path_tracker.h"
#include "mongo/db/repl/internode_validation_hash_utils.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/repl/oplog_applier_batcher.h"
#include "mongo/db/repl/oplog_applier_dispatch.h"
#include "mongo/db/repl/oplog_applier_impl.h"
#include "mongo/db/repl/oplog_applier_utils.h"
#include "mongo/db/repl/oplog_entry_or_grouped_inserts.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/pipelined_applier_otel_metrics.h"
#include "mongo/db/repl/repl_worker_pool_thread_count.h"
#include "mongo/db/repl/split_prepare_session_manager.h"
#include "mongo/db/replicated_fast_count/size_count_checkpoint_validator.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/validate/validate_state.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/time_support.h"

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

#include <boost/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kReplication

namespace mongo::repl {
namespace {

MONGO_FAIL_POINT_DEFINE(hangBeforePipelinedApplierPublish);
MONGO_FAIL_POINT_DEFINE(hangBeforePipelinedApplierDrain);
MONGO_FAIL_POINT_DEFINE(hangBeforePipelinedApplierSplitTransactionApply);
MONGO_FAIL_POINT_DEFINE(hangBeforePipelinedApplierSerializedBatchDrain);
MONGO_FAIL_POINT_DEFINE(pausePipelinedApplierWorkerBeforeNextBatch);

/**
 * Blocks the calling worker while the 'pausePipelinedApplierWorkerBeforeNextBatch' fail point is
 * enabled. Called after the worker has signaled completion of its slice, it keeps the worker from
 * starting the next batch's slice, mirroring how 'pauseBatchApplicationBeforeCompletion' freezes
 * the whole classic applier. Fatals if the owning applier begins shutting down while blocked
 * ('applier' may be null in callers that cannot shut down, e.g. unit tests).
 */
void pauseWorkerBeforeNextBatch(const OplogApplier* applier, size_t workerIdx) {
    if (MONGO_unlikely(pausePipelinedApplierWorkerBeforeNextBatch.shouldFail())) {
        // Do not include "fail point enabled" in this message: tests that wait on
        // pauseBatchApplicationBeforeCompletion's log output grep for that text plus the fail
        // point name, and it must only match at the batch boundary in the advancer.
        LOGV2(13735800,
              "Holding pipelined oplog applier worker at "
              "pausePipelinedApplierWorkerBeforeNextBatch",
              "workerIdx"_attr = workerIdx);
        while (MONGO_unlikely(pausePipelinedApplierWorkerBeforeNextBatch.shouldFail())) {
            if (applier && applier->inShutdown()) {
                LOGV2_FATAL_NOTRACE(13735801,
                                    "Turn off pausePipelinedApplierWorkerBeforeNextBatch before "
                                    "attempting clean shutdown");
            }
            sleepmillis(100);
        }
    }
}

/**
 * Configures 'opCtx' for oplog application: no constraint enforcement, prepare conflicts ignored.
 */
void setWorkerOpCtxStates(OperationContext* opCtx) {
    opCtx->setEnforceConstraints(false);
    shard_role_details::getRecoveryUnit(opCtx)->setPrepareConflictBehavior(
        PrepareConflictBehavior::ignoreAndAllowWrites);
    invariant(RecoveryUnit::ReadSource::kNoTimestamp ==
              shard_role_details::getRecoveryUnit(opCtx)->getTimestampReadSource());
}

}  // namespace

/**
 * Returns if a batch containing the given ops must be applied serialized, i.e. with
 * no other batches in flight.
 */
bool batchMustBeAppliedSerialized(OplogApplication::Mode mode,
                                  Timestamp lastApplied,
                                  const std::vector<OplogEntry>& ops) {
    invariant(!ops.empty());
    const BatchStats batchStats;
    return std::any_of(ops.begin(), ops.end(), [&](const OplogEntry& entry) {
        if (mode == OplogApplication::Mode::kSecondary && entry.shouldPrepare()) {
            // Keep multi-entry prepares and DDL isolated.
            return !entry.isSingleOplogEntryTransaction() ||
                entry.isSingleOplogEntryTransactionWithCommand();
        }
        // Entries above lastApplied may belong to batches still in flight, so they may be applied
        // concurrently with this batch; entries below it have already been published.
        // TODO SERVER-140191: Revisit pipelining eligible prepared commit/abort batches.
        const auto action = getBatchActionForEntry(mode, lastApplied, entry, batchStats);
        return action == BatchAction::kProcessIndividually || action == BatchAction::kStartNewBatch;
    });
}

PipelinedOplogApplier::PipelinedOplogApplier(executor::TaskExecutor* executor,
                                             OplogBuffer* oplogBuffer,
                                             Observer* observer,
                                             ReplicationCoordinator* replCoord,
                                             StorageInterface* storageInterface,
                                             const Options& options,
                                             size_t numWorkers)
    : OplogApplier(executor, oplogBuffer, observer, options),
      _replCoord(replCoord),
      _storageInterface(storageInterface),
      _workerPool(numWorkers,
                  [this](size_t workerIdx, const PipelinedApplierWorkerPool::WorkItem& item) {
                      consumeWorkItem(workerIdx, getOptions(), item, _batchTracker, this);
                  }),
      _advancer(_batchTracker, [this](const auto& batch) { _publishBatch(batch); }) {
    _disableTransactionUpdateCoalescing =
        rss::ReplicatedStorageService::get(cc().getServiceContext())
            .getPersistenceProvider()
            .shouldDisableTransactionUpdateCoalescing();
}

PipelinedOplogApplier::~PipelinedOplogApplier() = default;

void PipelinedOplogApplier::resetCheckpointValidator() {
    OplogApplier::resetCheckpointValidator();
    _checkpointBaselineAdopted.store(false);
}

void PipelinedOplogApplier::_run(OplogBuffer* oplogBuffer) {
    // The batcher may stop producing work before the workers shut down, so worker shutdown should
    // be last.
    ON_BLOCK_EXIT([this] { _workerPool.shutdownAndJoin(); });

    _oplogBatcher->startup(_storageInterface);
    ON_BLOCK_EXIT([this] { _oplogBatcher->shutdown(); });

    _advancer.startup();
    ON_BLOCK_EXIT([this] {
        // Abandoned work permits teardown, but cannot satisfy a successful drain barrier.
        static_cast<void>(_drainWorkers());
        _advancer.shutdownAndJoin();
    });

    // Every batch must start after the last op dispatched before it. lastApplied sets the initial
    // bound: it trails dispatch, since batches still on the workers have not been published yet.
    OpTime lastDispatchedOpTime = _replCoord->getMyLastAppliedOpTime();

    // Set when the loop observes the tracker reporting an abandoned batch. The batcher thread
    // blocks until every batch it produced has been taken, so the remaining batches are discarded
    // without applying them until the batcher hands over its empty shutdown sentinel batch.
    bool dispatchStopped = false;

    while (true) {
        // Workers abandon the batch queue if they are interrupted by shutdown. Once any worker
        // signals abandonment in the batch tracker, the front batch never completes and no later
        // batch can publish, so the remaining batches are discarded instead of applied.
        if (!dispatchStopped && _batchTracker.hasAbandonedBatch()) {
            // Shutdown ordering never interrupts the applier's work, so this is not
            // expected to be reached.
            tassertNoThrow(
                13605302, "Pipelined oplog applier observed a shutdown-related abandonment", false);
            LOGV2_ERROR(13605300,
                        "Pipelined oplog applier stopped dispatching after shutdown-related "
                        "abandonment",
                        "lastAppliedOpTime"_attr = _replCoord->getMyLastAppliedOpTime());
            dispatchStopped = true;
        }

        // An operation context is allocated per batch so that catalog lookups use the current
        // snapshot.
        const auto opCtxPtr = cc().getServiceContext()->makeKillOpsExemptOperationContext(&cc());
        auto* opCtx = opCtxPtr.get();
        ScopedAdmissionPriority<ExecutionAdmissionContext> priority(
            opCtx, AdmissionContext::Priority::kExempt);

        auto batch = [&] {
            auto _ = PipelinedApplyOtelMetrics::Timers::batcherWaitMicros();
            return _oplogBatcher->getNextBatch(Seconds(1));
        }();
        if (batch.empty()) {
            if (batch.mustShutdown()) {
                return;
            }
            if (batch.termWhenExhausted() && !dispatchStopped) {
                // We need to wait for all in-flight work to finish before signaling that the
                // applier has drained. Once dispatch stopped, a later term-exhausted batch must
                // neither drain again nor signal drain completion.
                if (_drainWorkers()) {
                    _replCoord->signalApplierDrainComplete(opCtx, *batch.termWhenExhausted());
                }
            }
            continue;
        }

        // A batch produced after dispatch stopped is dropped unapplied. The oplog batcher's
        // contract requires that all queued ops are drained before the pipelined oplog applier can
        // see the sentinal value that signals shutdown.
        if (dispatchStopped) {
            continue;
        }

        const auto firstOpTimeInBatch = batch.front().getOpTime();
        const auto lastOpTimeInBatch = batch.back().getOpTime();
        if (firstOpTimeInBatch <= lastDispatchedOpTime) {
            LOGV2_FATAL(13322700,
                        "Pipelined oplog applier received a batch that does not follow the last "
                        "dispatched op",
                        "firstOpTimeInBatch"_attr = firstOpTimeInBatch,
                        "lastDispatchedOpTime"_attr = lastDispatchedOpTime,
                        "lastAppliedOpTime"_attr = _replCoord->getMyLastAppliedOpTime(),
                        "firstOperation"_attr = redact(batch.front().toBSONForLogging()));
        }

        const auto numOpsInBatch = batch.count();
        try {
            // Resize before dispatch so validation buffers use the current worker count.
            _workerPool.resizeWorkers(getThreadCountForReplWorkerPool());
            _dispatchBatch(opCtx, batch.releaseBatch());
            lastDispatchedOpTime = lastOpTimeInBatch;
        } catch (const DBException& ex) {
            if (ErrorCodes::isShutdownError(ex.code())) {
                LOGV2_ERROR(13605301,
                            "Pipelined oplog applier interrupted by shutdown while dispatching a "
                            "batch",
                            "error"_attr = redact(ex),
                            "firstOpTimeInBatch"_attr = firstOpTimeInBatch,
                            "numOperationsInBatch"_attr = numOpsInBatch,
                            "lastAppliedOpTime"_attr = _replCoord->getMyLastAppliedOpTime());
                dispatchStopped = true;
            } else {
                LOGV2_FATAL(13322701,
                            "Pipelined oplog applier failed to dispatch a batch",
                            "error"_attr = redact(ex),
                            "firstOpTimeInBatch"_attr = firstOpTimeInBatch,
                            "numOperationsInBatch"_attr = numOpsInBatch);
            }
        }
    }
}

StatusWith<OpTime> PipelinedOplogApplier::_applyOplogBatch(OperationContext* opCtx,
                                                           std::vector<OplogEntry> ops) {
    MONGO_UNIMPLEMENTED;
}

void PipelinedOplogApplier::_dispatchBatch(OperationContext* opCtx, std::vector<OplogEntry> ops) {
    invariant(!ops.empty());

    pauseBatchApplicationAfterWritingOplogEntriesAndBeforeApplication(opCtx);

    PipelinedApplierBatchTracker::InflightBatch batch{
        .lastOpTime = {ops.back().getOpTime(), ops.back().getWallClockTime()},
        .ops = std::move(ops)};
    // Allocate worker buffers if validation is enabled for this batch.
    preparePipelinedBatchValidation(opCtx, getOptions(), batch, _workerPool.numWorkers());

    // A batch containing any entry that must apply alone — e.g. DDL, the new-primary
    // noop, or a truncate — is applied serialized. This is done through a "drain, dispatch, drain"
    // sequence: drain everything in flight, dispatch the batch, then drain and wait for it to be
    // applied and published before resuming. If the batch doesn't require serialization, the batch
    // is dispatched to the worker pool and pipelined with other batches. We pass in the current
    // lastApplied opTime as a bound on the smallest opTime that can be run by a worker while this
    // batch is executing. Since this is the LOWER bound, it's alright and expected if the
    // lastApplied moves forward and the value passed in is stale.
    if (batchMustBeAppliedSerialized(
            getOptions().mode, _replCoord->getMyLastAppliedOpTime().getTimestamp(), batch.ops)) {
        auto _ = PipelinedApplyOtelMetrics::Timers::serializedApplyMicros();
        // A failed drain returns without dispatching the batch; the run loop observes the
        // abandonment in the batch tracker and stops dispatching.
        if (!_drainWorkers()) {
            return;
        }
        // Prepared commit and abort oplog entries resolve the split sessions their prepare entry
        // created. Release them after the resolving batch is fully applied and published, before
        // dispatching another batch.
        auto* splitSessManager = _replCoord->getSplitPrepareSessionManager();
        std::vector<std::pair<LogicalSessionId, TxnNumber>> splitReleases;
        if (getOptions().mode == OplogApplication::Mode::kSecondary) {
            for (const auto& op : batch.ops) {
                if (op.isPreparedCommitOrAbort()) {
                    invariant(op.getSessionId());
                    invariant(op.getTxnNumber());
                    if (splitSessManager->isSessionSplit(*op.getSessionId(), *op.getTxnNumber())) {
                        splitReleases.emplace_back(*op.getSessionId(), *op.getTxnNumber());
                    }
                }
            }
        }
        _dispatchBatchToWorkers(opCtx, std::move(batch));
        if (MONGO_unlikely(hangBeforePipelinedApplierSerializedBatchDrain.shouldFail())) {
            hangBeforePipelinedApplierSerializedBatchDrain.pauseWhileSet();
        }
        if (!_drainWorkers()) {
            return;
        }
        for (auto& [lsid, txnNumber] : splitReleases) {
            splitSessManager->releaseSplitSessions(lsid, txnNumber);
        }
        return;
    }
    _dispatchBatchToWorkers(opCtx, std::move(batch));
}

void PipelinedOplogApplier::_dispatchBatchToWorkers(
    OperationContext* opCtx, PipelinedApplierBatchTracker::InflightBatch batch) {
    using WorkItem = PipelinedApplierWorkerPool::WorkItem;
    const size_t numWorkers = _workerPool.numWorkers();
    invariant(!batch.ops.empty());
    // Routing is timed separately from the backpressure wait in addBatch, so the two never overlap.
    boost::optional<PipelinedApplyOtelMetrics::Timer> dispatchTimer =
        PipelinedApplyOtelMetrics::Timers::dispatchMicros();

    // Take the validation lock (MODE_IX) for the entire duration of this batch to prevent
    // validate from running while the batch is in-flight.
    batch.validateLock = std::make_unique<collection_validation::BatchValidationLock>(
        cc().getServiceContext(), opCtx);

    // Writer vectors hold pointers to entries owned by batch.ops and batch.derivedOps.
    std::vector<std::vector<ApplierOperation>> writerVectors(numWorkers);
    fillWriterVectors(getOptions(),
                      _disableTransactionUpdateCoalescing,
                      opCtx,
                      &batch.ops,
                      &writerVectors,
                      &batch.derivedOps,
                      batch.validatorBuffers ? &_checkpointValidator : nullptr);

    // TODO(SERVER-139729): Fold this adoption decision into _dispatchBatch().
    const bool needsAdoptionBarrier = batch.validatorBuffers &&
        !_checkpointBaselineAdopted.load() &&
        _checkpointValidator.hasPendingCheckpointThrough(batch.lastOpTime.opTime.getTimestamp());
    std::vector<WorkItem> items(numWorkers);
    uint32_t participatingWorkers = 0;
    int64_t opsDispatched = 0;
    // Tracks the total serialized byte size of the ops dispatched in this batch, used by the batch
    // tracker to apply byte-based backpressure.
    for (size_t workerIdx = 0; workerIdx < numWorkers; ++workerIdx) {
        if (writerVectors[workerIdx].empty())
            continue;
        ++participatingWorkers;
        opsDispatched += writerVectors[workerIdx].size();
        for (const auto& applierOp : writerVectors[workerIdx]) {
            batch.batchBytes += applierOp->getRawObjSizeBytes();
        }
        items[workerIdx].ops = std::move(writerVectors[workerIdx]);
    }

    // Register the owned batch with the batch tracker. This is to
    // guarantee that the oplog entries in the batch are alive for the duration the workers apply
    // the batch. The original batch boundary is registered even when the dispatching routes no
    // operations to any worker, so lastApplied still reaches it. addBatch may also block here if
    // the tracker is applying backpressure due to the inflight-batches or inflight-bytes caps.
    auto multikeyMetadata = std::make_shared<std::vector<WorkerMultikeyPathInfo>>(numWorkers);
    batch.multikeyMetadata = multikeyMetadata;
    if (batch.validatorBuffers) {
        for (size_t workerIdx = 0; workerIdx < numWorkers; ++workerIdx) {
            items[workerIdx].validatorBuffer = &(*batch.validatorBuffers)[workerIdx];
        }
    }
    dispatchTimer.reset();
    auto remainingWorkers = _batchTracker.addBatch(std::move(batch), participatingWorkers);
    if (!remainingWorkers) {
        // Shutdown or abandonment stopped admission.
        return;
    }

    dispatchTimer.emplace(PipelinedApplyOtelMetrics::Timers::dispatchMicros());
    PipelinedApplyOtelMetrics::addOpsDispatched(opsDispatched);
    for (size_t workerIdx = 0; workerIdx < numWorkers; ++workerIdx) {
        if (!items[workerIdx].ops.empty()) {
            items[workerIdx].batchRemainingWorkers = remainingWorkers;
            items[workerIdx].multikeyPathInfo = &(*multikeyMetadata)[workerIdx];
            _workerPool.enqueue(workerIdx, std::move(items[workerIdx]));
        }
    }
    // TODO(SERVER-139729): Remove this drain once _dispatchBatch() owns adoption serialization.
    if (needsAdoptionBarrier) {
        // Wait through baseline adoption and publication before dispatching another batch.
        if (MONGO_unlikely(hangBeforePipelinedApplierSerializedBatchDrain.shouldFail())) {
            hangBeforePipelinedApplierSerializedBatchDrain.pauseWhileSet();
        }
        if (!_drainWorkers()) {
            return;
        }
    }
}

bool PipelinedOplogApplier::_drainWorkers() {
    auto _ = PipelinedApplyOtelMetrics::Timers::drainMicros();
    hangBeforePipelinedApplierDrain.pauseWhileSet();
    LOGV2_DEBUG(13469900, 1, "Draining pipelined oplog applier workers");
    _workerPool.waitForIdle();
    // Publication may include deferred multikey writes after the batch is popped from the FIFO.
    // Wait for all publication side effects to finish.
    return _waitForAdvancerIdle();
}

bool PipelinedOplogApplier::_waitForAdvancerIdle() {
    return _batchTracker.waitUntilIdle();
}

void PipelinedOplogApplier::_publishBatch(
    const PipelinedApplierBatchTracker::InflightBatch& batch) {
    hangBeforePipelinedApplierPublish.pauseWhileSet();
    // The advancer reaches a batch only after all of its workers have applied their slices, so
    // pausing here holds the batch fully applied but unpublished, with lastApplied frozen: the
    // classic applier's fail point position. This is where the log line tests wait on is emitted.
    // The worker fail point is passed so the helper can require, via invariant, that tests
    // pausing here have also paused the workers.
    pauseBatchApplicationBeforeCompletionAndLastAppliedAdvancement(
        this, &pausePipelinedApplierWorkerBeforeNextBatch);

    invariant(batch.multikeyMetadata);
    invariant(!batch.ops.empty());

    // Use the advancer's Client so the dispatcher can create its next batch's operation context.
    const auto opCtx = cc().getServiceContext()->makeKillOpsExemptOperationContext(&cc());
    ScopedAdmissionPriority<ExecutionAdmissionContext> priority(
        opCtx.get(), AdmissionContext::Priority::kExempt);
    UnreplicatedWritesBlock noRep(opCtx.get());
    setWorkerOpCtxStates(opCtx.get());
    if (batch.validatorBuffers) {
        const bool hadBaseline = _checkpointBaselineAdopted.load();
        if (!_oplogUuid) {
            _oplogUuid = getOplogUuid(opCtx.get());
        }
        validatePipelinedBatch(opCtx.get(), batch, _checkpointValidator, *_oplogUuid);
        if (!hadBaseline && _checkpointValidator.hasBaseline()) {
            _checkpointBaselineAdopted.store(true);
            // Release adoption's read snapshot before the multikey writes.
            shard_role_details::getRecoveryUnit(opCtx.get())->abandonSnapshot();
        }
    }
    const Timestamp lastApplied = _replCoord->getMyLastAppliedOpTime().getTimestamp();
    for (const auto& infoVector : *batch.multikeyMetadata) {
        for (const auto& info : infoVector) {
            const Timestamp ts = info.earliestTimestamp.isNull() ? batch.ops.front().getTimestamp()
                                                                 : info.earliestTimestamp;
            invariant(ts > lastApplied,
                      "Deferred multikey writes must commit above the published timestamp");
        }
    }
    {
        auto _ = PipelinedApplyOtelMetrics::Timers::advancerMultikeyMicros();
        uassertStatusOK(flushMultikeyPathInfo(opCtx.get(),
                                              _storageInterface,
                                              *batch.multikeyMetadata,
                                              batch.ops.front().getTimestamp(),
                                              batch.lastOpTime.opTime.getTimestamp()));
    }
    auto _ = PipelinedApplyOtelMetrics::Timers::advancerPublishMicros();
    _replCoord->setMyLastAppliedOpTimeAndWallTimeForward(batch.lastOpTime);
    signalOplogWaiters();
}

Status applyWorkItem(OperationContext* opCtx,
                     const OplogApplier::Options& options,
                     const PipelinedApplierWorkerPool::WorkItem& item,
                     WorkerMultikeyPathInfo* multikeyPathInfo) {
    invariant(multikeyPathInfo);
    invariant(!item.validatorBuffer || item.validatorBuffer->empty());
    const replicated_fast_count::SizeCountCheckpointValidator::ScopedThreadBuffer validatorBuffer(
        item.validatorBuffer);
    // Oplog application must not wait on execution tickets or flow control.
    ScopedAdmissionPriority<ExecutionAdmissionContext> skipTicketAcquisition(
        opCtx, AdmissionContext::Priority::kExempt);
    UnreplicatedWritesBlock uwb(opCtx);
    setWorkerOpCtxStates(opCtx);

    auto& tracker = MultikeyPathTracker::get(opCtx);
    invariant(multikeyPathInfo->empty());
    invariant(tracker.isEmpty());
    tracker.startTrackingMultikeyPathInfo();
    ON_BLOCK_EXIT([&] {
        tracker.stopTrackingMultikeyPathInfo();
        tracker.clear();
    });

    std::vector<ApplierOperation> ops = item.ops;
    // A DSC node always resumes oplog application from a consistent point: it recovers to the
    // stable checkpoint and replays from there, so there is never a window where its data is
    // inconsistent with the ops being applied. As a result, we hardcode isDataConsistent to true.
    const bool isDataConsistent = true;
    const auto status = [&] {
        auto _ = PipelinedApplyOtelMetrics::Timers::workerApplyMicros();
        return OplogApplierUtils::applyOplogBatchCommon(
            opCtx,
            ops,
            options.mode,
            options.allowNamespaceNotFoundErrorsOnCrudOps,
            isDataConsistent,
            &applyOplogEntryOrGroupedInserts);
    }();
    if (status.isOK()) {
        *multikeyPathInfo = tracker.getMultikeyPathInfo();
        PipelinedApplyOtelMetrics::addOpsAppliedByWorkers(item.ops.size());
    }
    return status;
}

void preparePipelinedBatchValidation(OperationContext* opCtx,
                                     const OplogApplier::Options& options,
                                     PipelinedApplierBatchTracker::InflightBatch& batch,
                                     size_t numWorkers) {
    invariant(!batch.validatorBuffers);
    const bool enabled = options.mode == OplogApplication::Mode::kSecondary &&
        isContinuousInternodeValidationPerCollectionEnabled(opCtx);
    if (!enabled) {
        return;
    }
    batch.validatorBuffers.emplace(numWorkers);
}

void validatePipelinedBatch(OperationContext* opCtx,
                            const PipelinedApplierBatchTracker::InflightBatch& batch,
                            replicated_fast_count::SizeCountCheckpointValidator& validator,
                            UUID oplogUuid) {
    if (!batch.validatorBuffers) {
        return;
    }
    invariant(batch.remainingWorkers);
    invariant(batch.remainingWorkers->load(std::memory_order_acquire) == 0);
    // By passing in the batch's last opTime, we ensure the validator will only validate checkpoints
    // up to and at that timestamp.
    validator.mergeAndValidate(
        opCtx, *batch.validatorBuffers, oplogUuid, batch.lastOpTime.opTime.getTimestamp());
}

void consumeWorkItem(size_t workerIdx,
                     const OplogApplier::Options& options,
                     const PipelinedApplierWorkerPool::WorkItem& item,
                     PipelinedApplierBatchTracker& batchTracker,
                     const OplogApplier* applier) {
    invariant(!item.ops.empty());
    invariant(item.batchRemainingWorkers);
    invariant(item.multikeyPathInfo);
    // Do not start queued slices after an earlier batch was abandoned.
    if (batchTracker.hasAbandonedBatch()) {
        return;
    }
    Status status = Status::OK();
    try {
        hangBeforePipelinedApplierSplitTransactionApply.executeIf(
            [&](const BSONObj&) {
                LOGV2(13927801,
                      "Holding pipelined oplog applier split transaction work",
                      "workerIdx"_attr = workerIdx);
                hangBeforePipelinedApplierSplitTransactionApply.pauseWhileSet();
            },
            [&](const BSONObj& data) {
                const auto requestedWorker = data.getIntField("workerIdx");
                return (requestedWorker < 0 || workerIdx == static_cast<size_t>(requestedWorker)) &&
                    std::any_of(item.ops.begin(), item.ops.end(), [&](const auto& op) {
                           return op.instruction ==
                               ApplicationInstruction::applySplitPreparedTxnOp &&
                               (data.getBoolField("prepare") ? op->shouldPrepare()
                                                             : op->isPreparedCommitOrAbort());
                       });
            });
        auto opCtx = cc().makeOperationContext();
        status = opCtx->runWithoutInterruptionExceptAtGlobalShutdown(
            [&] { return applyWorkItem(opCtx.get(), options, item, item.multikeyPathInfo); });
    } catch (const DBException& ex) {
        status = ex.toStatus();
    }
    if (MONGO_likely(status.isOK())) {
        batchTracker.onWorkerCompletion(item.batchRemainingWorkers);
        // Pause after signaling completion, so the batch still completes and the advancer reaches
        // it, but this worker cannot start the next batch's slice. This is the pipelined
        // counterpart of the classic applier's full stop under
        // pauseBatchApplicationBeforeCompletion; tests enable both fail points together via the
        // jstests helper configurePauseBatchApplicationBeforeCompletion().
        pauseWorkerBeforeNextBatch(applier, workerIdx);
        return;
    }
    // A global-shutdown interrupt abandons the item unapplied; lastApplied stays below this
    // batch and restart recovery re-applies it.
    if (ErrorCodes::isShutdownError(status.code())) {
        batchTracker.onWorkerAbandonment();
        LOGV2(13322101,
              "Pipelined oplog applier worker interrupted by shutdown",
              "workerIdx"_attr = workerIdx,
              "error"_attr = redact(status));
        return;
    }
    LOGV2_FATAL(13322100,
                "Pipelined oplog applier worker failed to apply a work item",
                "workerIdx"_attr = workerIdx,
                "numOperationsInBatch"_attr = item.ops.size(),
                "firstOperation"_attr = redact(item.ops.front()->toBSONForLogging()),
                "firstOperationOpTime"_attr = item.ops.front()->getOpTime(),
                "lastOperationOpTime"_attr = item.ops.back()->getOpTime(),
                "error"_attr = redact(status));
}

}  // namespace mongo::repl
