// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/storage/oplog_cap_maintainer_thread.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/db/admission/execution_control/execution_admission_context.h"
#include "mongo/db/admission/ticketing/admission_context.h"
#include "mongo/db/client.h"
#include "mongo/db/commands/server_status/server_status.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/repl/intent_registry.h"
#include "mongo/db/repl/local_oplog_info.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/storage/collection_truncate_markers.h"
#include "mongo/db/storage/oplog_truncate_marker_parameters_gen.h"
#include "mongo/db/storage/oplog_truncation.h"
#include "mongo/db/storage/record_store.h"
#include "mongo/db/storage/storage_options.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/compiler.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/background.h"
#include "mongo/util/concurrency/idle_thread_block.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/synchronized_value.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kStorage


namespace mongo {

namespace {

struct OplogCapMaintainerThreadState {
    synchronized_value<std::unique_ptr<OplogCapMaintainerThread>> thread;

    // Number of OplogCapMaintainerThreads currently executing run(). Used to confirm we only ever
    // have one running thread per ServiceContext.
    Atomic<int> activeThreadCount;
};

const auto getMaintainerThreadState =
    ServiceContext::declareDecoration<OplogCapMaintainerThreadState>();

void installThread(std::unique_ptr<OplogCapMaintainerThread>& slot,
                   std::unique_ptr<OplogCapMaintainerThread> newThread) {
    if (slot) {
        invariant(!slot->running(),
                  "Tried to reset the OplogCapMaintainerThread without shutting down the original "
                  "instance.");
    }

    invariant(newThread);
    slot = std::move(newThread);
}

// Cumulative number of times the thread has been interrupted
Atomic<int64_t> interruptCount;

MONGO_FAIL_POINT_DEFINE(hangOplogCapMaintainerThread);
MONGO_FAIL_POINT_DEFINE(hangBeforeOplogSampling);
MONGO_FAIL_POINT_DEFINE(hangBeforeStartingOplogCapMaintainerThread);

class OplogTruncateMarkersServerStatusSection : public ServerStatusSection {
public:
    using ServerStatusSection::ServerStatusSection;
    /**
     * <ServerStatusSection>
     */
    bool includeByDefault() const override {
        return true;
    }

    /**
     * <ServerStatusSection>
     */
    BSONObj generateSection(OperationContext* opCtx,
                            const BSONElement& configElement) const override {
        BSONObjBuilder builder;

        // Hold reference to the catalog for collection lookup without locks to be safe.
        auto catalog = CollectionCatalog::get(opCtx);
        auto oplogCollection =
            catalog->lookupCollectionByNamespace(opCtx, NamespaceString::kRsOplogNamespace);
        if (oplogCollection) {
            // In certain modes, like read-only, no truncate markers are created.
            if (auto truncateMarkers = LocalOplogInfo::get(opCtx)->getTruncateMarkers()) {
                auto method = truncateMarkers->getMarkersCreationMethod();
                if (method == CollectionTruncateMarkers::MarkersCreationMethod::InProgress) {
                    invariant(truncateMarkers->getCreationProcessingTime().count() == 0);
                    builder.append("totalTimeProcessingMicros", -1);
                    builder.append("processingMethod", "in progress");
                } else {
                    builder.append("totalTimeProcessingMicros",
                                   truncateMarkers->getCreationProcessingTime().count());
                    if (method == CollectionTruncateMarkers::MarkersCreationMethod::Sampling) {
                        builder.append("processingMethod", "sampling");
                    } else if (method ==
                               CollectionTruncateMarkers::MarkersCreationMethod::EmptyCollection) {
                        builder.append("processingMethod", "empty collection");
                    } else {
                        builder.append("processingMethod", "scanning");
                    }
                }
                builder.appendNumber("truncateMarkersCount",
                                     static_cast<long long>(truncateMarkers->numMarkers()));
                builder.appendNumber("minBytesPerMarker",
                                     static_cast<long long>(truncateMarkers->minBytesPerMarker()));
            }
        }

        if (auto oplogMinRetentionHours = storageGlobalParams.oplogMinRetentionHours.load()) {
            builder.append("oplogMinRetentionHours", oplogMinRetentionHours);
            // FTDC stores metrics as integers and truncates doubles, so a fractional retention
            // in hours (e.g. 0.75h) would be lost as 0 in the FTDC metric stream. Emit the
            // retention in minutes as an integer to preserve sub-hour precision there.
            builder.append("oplogMinRetentionMinutes",
                           static_cast<long long>(oplogMinRetentionHours * 60));
        }

        builder.append("totalTimeTruncatingMicros",
                       oplog_truncation::getTotalTimeTruncatingMicros());
        builder.append("truncateCount", oplog_truncation::getTruncateCount());
        builder.append("totalTimeApplyingTruncateMicros",
                       oplog_truncation::getTotalTimeApplyingTruncateMicros());
        builder.append("appliedTruncateCount", oplog_truncation::getAppliedTruncateCount());
        // The storage engine's share of 'totalTimeTruncatingMicros' and
        // 'totalTimeApplyingTruncateMicros'.
        builder.append("totalTimeRangeTruncateMicros",
                       oplog_truncation::getTotalTimeRangeTruncateMicros());
        builder.append("totalTimeEarliestTimestampReadMicros",
                       oplog_truncation::getTotalTimeEarliestTimestampReadMicros());
        builder.append("interruptCount", interruptCount.load());

        return builder.obj();
    }
};

auto oplogTruncateMarkersStats =
    *ServerStatusSectionBuilder<OplogTruncateMarkersServerStatusSection>("oplogTruncation")
         .forShard();

}  // namespace

void startOplogCapMaintainerThread(ServiceContext* serviceContext,
                                   bool isReplSet,
                                   bool shouldSkipOplogSampling) {
    if (shouldSkipOplogSampling) {
        return;
    }

    if (!isReplSet) {
        return;
    }

    if (storageGlobalParams.queryableBackupMode || storageGlobalParams.repair) {
        return;
    }

    if (!serviceContext->userWritesAllowed()) {
        return;
    }

    if (!rss::ReplicatedStorageService::get(serviceContext)
             .getPersistenceProvider()
             .supportsPersistentOplogCapMaintainerThread()) {
        return;
    }

    startOplogCapMaintainerThread(serviceContext, std::make_unique<OplogCapMaintainerThread>());
}

void startOplogCapMaintainerThread(ServiceContext* serviceContext,
                                   std::unique_ptr<OplogCapMaintainerThread> thread) {
    // Serialize against a concurrent start/stop so we can't race on the decoration slot.
    auto guard = getMaintainerThreadState(serviceContext).thread.synchronize();
    auto& slot = *guard;

    // Overlapping storage-lifecycle events can each reach start without a matching stop of the
    // currently running instance. Tear it down here if it is running.
    if (slot && slot->running()) {
        LOGV2_WARNING(
            13139400,
            "Found a running OplogCapMaintainerThread when starting a new one; shutting "
            "the existing one down before restarting. This is unexpected and may indicate "
            "an unbalanced start/stop of the oplog cap maintainer thread.");
        slot->shutdown(Status(ErrorCodes::InterruptedDueToStorageChange,
                              "Restarting the OplogCapMaintainerThread"));
    }

    if (MONGO_unlikely(hangBeforeStartingOplogCapMaintainerThread.shouldFail())) {
        hangBeforeStartingOplogCapMaintainerThread.pauseWhileSet();
    }

    installThread(slot, std::move(thread));
    slot->go();
}

void stopOplogCapMaintainerThread(ServiceContext* serviceContext, const Status& reason) {
    auto guard = getMaintainerThreadState(serviceContext).thread.synchronize();
    if (auto& slot = *guard) {
        slot->shutdown(reason);
    }
}

OplogCapMaintainerThread* OplogCapMaintainerThread::get(ServiceContext* serviceCtx) {
    return getMaintainerThreadState(serviceCtx).thread->get();
}

OplogCapMaintainerThread* OplogCapMaintainerThread::get(OperationContext* opCtx) {
    return get(opCtx->getServiceContext());
}

void OplogCapMaintainerThread::set(
    ServiceContext* serviceCtx,
    std::unique_ptr<OplogCapMaintainerThread> oplogCapMaintainerThread) {
    auto guard = getMaintainerThreadState(serviceCtx).thread.synchronize();
    installThread(*guard, std::move(oplogCapMaintainerThread));
}

Lock::GlobalLockOptions OplogCapMaintainerThread::_getOplogTruncationLockOptions() {
    return {.skipFlowControlTicket = true,
            .skipRSTLLock = true,
            .skipDirectConnectionChecks = false,
            .explicitIntent = rss::consensus::IntentRegistry::Intent::LocalWrite};
}

bool OplogCapMaintainerThread::_deleteExcessDocuments(OperationContext* opCtx) {
    // A Global IX lock should be good enough to protect the oplog truncation from
    // interruptions such as replication rollback. Database lock or collection lock is not
    // needed. This improves concurrency if oplog truncation takes long time.
    std::shared_ptr<CollectionTruncateMarkers> oplogTruncateMarkers;
    {
        Lock::GlobalLock globalLk(
            opCtx,
            MODE_IX,
            {false, false, false, rss::consensus::IntentRegistry::Intent::LocalWrite});
        auto rs = LocalOplogInfo::get(opCtx)->getRecordStore();
        if (!rs) {
            LOGV2_DEBUG(4562600, 2, "oplog collection does not exist");
            return false;
        }
        LOGV2_DEBUG(10621107,
                    2,
                    "Looking for excess documents to delete",
                    "approximateOplogSizeBytes"_attr = rs->approximateDataSize());

        // Create another reference to the oplog truncate markers while holding a lock on
        // the collection to prevent it from being destructed.
        oplogTruncateMarkers = LocalOplogInfo::get(opCtx)->getTruncateMarkers();
    }

    if (!oplogTruncateMarkers || !oplogTruncateMarkers->awaitHasExcessMarkersOrDead(opCtx)) {
        // Oplog went away or we timed out waiting for oplog space to reclaim.
        return false;
    }

    LOGV2(13283603, "Oplog collection may have excess truncation markers, attempting truncation");

    {
        // Oplog state could have changed while yielding. Reacquire global lock
        // and refresh oplog state to ensure we have a valid pointer.
        Lock::GlobalLock globalLk(opCtx,
                                  MODE_IX,
                                  Date_t::max(),
                                  Lock::InterruptBehavior::kThrow,
                                  _getOplogTruncationLockOptions());
        auto rs = LocalOplogInfo::get(opCtx)->getRecordStore();
        if (!rs) {
            LOGV2_DEBUG(9064300, 2, "oplog collection does not exist");
            return false;
        }

        auto mayTruncateUpTo = oplog_truncation::computeTruncationBound(opCtx);

        Timer timer;

        if (_reclaimOplog(opCtx, *rs, RecordId(mayTruncateUpTo.asULL())).isNull()) {
            LOGV2_DEBUG(11341900, 2, "Truncation did not occur");
            return false;
        }

        auto elapsedMillis = timer.millis();
        LOGV2(22402,
              "Oplog truncation finished",
              "pinnedOplogTimestamp"_attr = mayTruncateUpTo,
              "approximateNumRecords"_attr = rs->approximateNumRecords(),
              "approximateDataSize"_attr = rs->approximateDataSize(),
              "duration"_attr = Milliseconds(elapsedMillis));
    }

    return true;
}

RecordId OplogCapMaintainerThread::_reclaimOplog(OperationContext* opCtx,
                                                 RecordStore& rs,
                                                 RecordId mayTruncateUpTo) {
    return oplog_truncation::reclaimOplog(opCtx, rs, mayTruncateUpTo);
}

void OplogCapMaintainerThread::run() {
    LOGV2(5295000, "Oplog cap maintainer thread started", "threadName"_attr = name());

    // There must only ever be one maintainer thread running per ServiceContext. This guard catches
    // a thread that was started without being registered. dassert so it fails loudly in debug
    // builds without adding a production crash path.
    auto& activeThreadCount = getMaintainerThreadState(getGlobalServiceContext()).activeThreadCount;
    const auto previouslyActive = activeThreadCount.fetchAndAdd(1);
    ON_BLOCK_EXIT([&] { activeThreadCount.fetchAndSubtract(1); });
    dassert(previouslyActive == 0, "More than one OplogCapMaintainerThread is running");

    ThreadClient tc(name(),
                    getGlobalServiceContext()->getService(),
                    Client::noSession(),
                    ClientOperationKillableByStepdown{false});

    boost::optional<ScopedAdmissionPriority<ExecutionAdmissionContext>> admissionPriority;

    {
        std::lock_guard<std::mutex> lk(_opCtxMutex);

        // Initialize the thread's opCtx.
        _uniqueCtx.emplace(tc->makeOperationContext());

        // Maintaining the Oplog cap is crucial to the stability of the server so that we don't let
        // the oplog grow unbounded. We mark the operation as having immediate priority to skip
        // ticket acquisition and flow control.
        admissionPriority.emplace(_uniqueCtx->get(), AdmissionContext::Priority::kExempt);
    }

    ON_BLOCK_EXIT([&] {
        auto ts = _uniqueCtx->get()->getServiceContext()->getTickSource();
        auto killTime = _uniqueCtx->get()->getKillTime();
        {
            std::lock_guard<std::mutex> lk(_stateMutex);
            LOGV2(11211800,
                  "Time spent between an operation interrupting the cap maintainer thread and the "
                  "thread successfully shutting down.",
                  "reason"_attr = _shutdownReason,
                  "durationMs"_attr = (ts->ticksTo<Milliseconds>(ts->getTicks() - killTime)));
        }

        {
            std::lock_guard<std::mutex> lk(_opCtxMutex);
            admissionPriority.reset();
            _uniqueCtx.reset();
        }
    });

    // asynchronously regenerate truncation markers, if they are still needed when we get here.
    auto& provider = rss::ReplicatedStorageService::get(_uniqueCtx->get()).getPersistenceProvider();
    if (provider.supportsAsyncOplogMarkerGeneration()) {
        try {
            {
                std::unique_lock<std::mutex> lk(_stateMutex);
                if (_shuttingDown) {
                    return;
                }
            }

            if (MONGO_unlikely(hangBeforeOplogSampling.shouldFail())) {
                LOGV2(11212200, "Hanging due to 'hangBeforeSampling' fail point");
                hangBeforeOplogSampling.pauseWhileSet(_uniqueCtx->get());
            }

            // Need the oplog to have been created first before we proceed.
            do {
                // Create the initial set of truncate markers as part of this thread before we
                // attempt to delete excess markers. Ensure that the oplog has been created as part
                // of restart before we attempt to create markers.
                boost::optional<AutoGetOplogFastPath> oplogRead;
                oplogRead.emplace(
                    _uniqueCtx->get(),
                    OplogAccessMode::kRead,
                    Date_t::max(),
                    AutoGetOplogFastPathOptions{.skipRSTLLock = true,
                                                .explicitIntent =
                                                    rss::consensus::IntentRegistry::Intent::Read});
                const auto& oplog = oplogRead->getCollection();
                if (oplog) {
                    // Initial marker creation. Note that while this thread scans/samples the
                    // record store, concurrent oplog inserts are unaccounted for. The effect is a
                    // bounded undercount and we truncate slightly later than expected.
                    auto oplogTruncateMarkers =
                        _createInitialMarkers(_uniqueCtx->get(), *oplog->getRecordStore());
                    invariant(oplogTruncateMarkers);

                    // Hold lock while setting truncate markers to avoid race with thread shutdown.
                    std::lock_guard<std::mutex> opCtxLk(_opCtxMutex);
                    {
                        std::unique_lock<std::mutex> lk(_stateMutex);
                        if (_shuttingDown) {
                            return;
                        }
                    }
                    LocalOplogInfo::get(_uniqueCtx->get())
                        ->setTruncateMarkers(std::move(oplogTruncateMarkers));

                    if (gFeatureFlagSizeBasedOplogTruncationForDisagg.isEnabled()) {
                        tassert(12216900,
                                "Truncate markers were not installed on step-up but DSC size-based "
                                "oplog truncation is enabled",
                                LocalOplogInfo::get(_uniqueCtx->get())->getTruncateMarkers() !=
                                    nullptr);
                    }
                    break;
                }

                // Wait a bit to give the oplog a chance to be created.
                MONGO_IDLE_THREAD_BLOCK;
                LOGV2_DEBUG(10621101, 1, "OplogCapMaintainerThread is idle");
                // Reset the oplogRead so we don't hold a lock while we sleep.
                oplogRead.reset();
                sleepFor(Milliseconds(100));
                LOGV2_DEBUG(10621109, 1, "OplogCapMaintainerThread is active");
            } while (true);
        } catch (ExceptionFor<ErrorCategory::Interruption>& ex) {
            LOGV2(11212201, "OplogCapMaintainerThread interrupted", "status"_attr = ex.toStatus());
            interruptCount.fetchAndAdd(1);

            std::lock_guard<std::mutex> lk(_stateMutex);
            _shutdownReason = ex.toStatus();

            return;
        } catch (const DBException& ex) {
            const auto& err = ex.toStatus();
            if (_uniqueCtx->get()->checkForInterruptNoAssert().isOK()) {
                LOGV2_FATAL_NOTRACE(
                    11650900, "Error in OplogCapMaintainerThread", "error"_attr = err);
            }
            LOGV2(11650901, "OplogCapMaintainerThread interrupted", "status"_attr = ex.toStatus());
            interruptCount.fetchAndAdd(1);

            std::lock_guard<std::mutex> lk(_stateMutex);
            _shutdownReason = err;
            return;
        }
    }

    while (true) {
        // We need this check since the first check to _shuttingDown is guarded by
        // provider.supportsAsyncOplogMarkerGeneration() and we will never check this value if async
        // is disabled.
        {
            std::unique_lock<std::mutex> lk(_stateMutex);
            if (_shuttingDown) {
                return;
            }
        }

        try {
            if (MONGO_unlikely(hangOplogCapMaintainerThread.shouldFail())) {
                LOGV2(5095500, "Hanging the oplog cap maintainer thread due to fail point");
                hangOplogCapMaintainerThread.pauseWhileSet(_uniqueCtx->get());
            }

            if (_deleteExcessDocuments(_uniqueCtx->get())) {
                continue;
            }

            _uniqueCtx->get()->sleepFor(
                Seconds(1));  // Back off in case there were problems deleting.
        } catch (ExceptionFor<ErrorCategory::Interruption>& ex) {
            LOGV2(11212204, "OplogCapMaintainerThread interrupted", "status"_attr = ex.toStatus());
            interruptCount.fetchAndAdd(1);

            std::lock_guard<std::mutex> lk(_stateMutex);
            _shutdownReason = ex.toStatus();

            return;
        } catch (...) {
            const auto& err = mongo::exceptionToStatus();
            if (_uniqueCtx->get()->checkForInterruptNoAssert().isOK()) {
                LOGV2_FATAL_NOTRACE(
                    6761100, "Error in OplogCapMaintainerThread", "error"_attr = err);
            }
            // Since we make this operation unkillable by stepdown, the opCtx can't be
            // interrupted by repl state transitions - stepdown, stepup, and rollback. It can
            // only be interrupted by shutdown, killOp, or storage change (causes
            // ErrorCodes::InterruptedDueToStorageChange) due to FCBIS. The shutdown case is
            // handled above. We reach here for the last two cases, and it's safe to continue.
            LOGV2_DEBUG(9064301,
                        1,
                        "Oplog cap maintainer thread was interrupted, but can safely continue",
                        "error"_attr = err);
        }
    }

    MONGO_UNREACHABLE;
}

std::shared_ptr<OplogTruncateMarkers> OplogCapMaintainerThread::_createInitialMarkers(
    OperationContext* opCtx, RecordStore& rs) const {
    auto initialMarkers = OplogTruncateMarkers::beginMarkerCreation(
        opCtx, rs, OplogTruncateMarkers::estimateOplogSize(rs));
    return std::make_shared<OplogTruncateMarkers>(std::move(initialMarkers), *rs.oplog());
}

void OplogCapMaintainerThread::_clearTruncationMarkers(const Status& reason) {
    // supportsAsyncOplogMarkerGeneration() determines whether the cap maintainer thread created the
    // truncation markers, and whether it's responsible for clearing them during shutdown.
    if (!rss::ReplicatedStorageService::get(_uniqueCtx->get())
             .getPersistenceProvider()
             .supportsAsyncOplogMarkerGeneration()) {
        return;
    }

    auto* oplogInfo = LocalOplogInfo::get(_uniqueCtx->get());
    if (!oplogInfo) {
        return;
    }

    auto markers = oplogInfo->getTruncateMarkers();
    if (markers) {
        LOGV2(12511001,
              "Killing oplog truncation markers during cap maintainer thread shutdown.",
              "reason"_attr = reason,
              "numMarkers"_attr = markers->numMarkers());

        // Calling kill() on the markers wakes up the thread if it was waiting on them, allowing it
        // to exit immediately rather than on the next wakeup cycle.
        markers->kill();
        oplogInfo->setTruncateMarkers(nullptr);
    }
}

void OplogCapMaintainerThread::shutdown(const Status& reason) {
    LOGV2_INFO(7474902, "Shutting down oplog cap maintainer thread", "reason"_attr = reason);
    {
        // Hold lock while setting _shuttingDown to avoid race with setting initial markers.
        std::lock_guard<std::mutex> lk(_opCtxMutex);
        if (_uniqueCtx) {
            _clearTruncationMarkers(reason);

            std::lock_guard<Client> lk(*_uniqueCtx->get()->getClient());
            _uniqueCtx->get()->markKilled(reason.code());
        }

        std::lock_guard<std::mutex> stateLk(_stateMutex);
        _shuttingDown = true;
        _shutdownReason = reason;
    }

    wait();
    LOGV2(7474901, "Finished shutting down oplog cap maintainer thread");
}

}  // namespace mongo
