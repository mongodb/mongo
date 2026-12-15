// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/ttl/ttl_monitor.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/oid.h"
#include "mongo/db/admission/execution_control/execution_admission_context.h"
#include "mongo/db/admission/execution_control/in_progress_time_accumulator.h"
#include "mongo/db/admission/ticketing/admission_context.h"
#include "mongo/db/auth/authorization_session.h"
#include "mongo/db/client.h"
#include "mongo/db/commands/fsync.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/exec/classic/batched_delete_stage.h"
#include "mongo/db/exec/classic/delete_stage.h"
#include "mongo/db/exec/collection_scan_common.h"
#include "mongo/db/index_key_validate.h"
#include "mongo/db/index_names.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/op_debug.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/query/canonical_query.h"
#include "mongo/db/query/compiler/ce/persistence/psame_staleness_tracker.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/query/internal_plans.h"
#include "mongo/db/query/plan_yield_policy.h"
#include "mongo/db/query/write_ops/insert.h"
#include "mongo/db/record_id_helpers.h"
#include "mongo/db/repl/member_state.h"
#include "mongo/db/repl/read_concern_args.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/server_options.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/shard_catalog/collection_catalog.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog.h"
#include "mongo/db/shard_role/shard_catalog/index_descriptor.h"
#include "mongo/db/shard_role/shard_catalog/operation_sharding_state.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/shard_role/shard_role_loop.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/timeseries/timeseries_constants.h"
#include "mongo/db/timeseries/timeseries_gen.h"
#include "mongo/db/ttl/ttl.h"
#include "mongo/db/ttl/ttl_collection_cache.h"
#include "mongo/db/ttl/ttl_gen.h"
#include "mongo/db/versioning_protocol/chunk_version.h"
#include "mongo/db/versioning_protocol/shard_version.h"
#include "mongo/db/versioning_protocol/shard_version_factory.h"
#include "mongo/executor/network_interface_factory.h"
#include "mongo/executor/thread_pool_task_executor.h"
#include "mongo/logv2/log.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metric_unit.h"
#include "mongo/otel/metrics/metrics_service.h"
#include "mongo/otel/metrics/server_status_options.h"
#include "mongo/platform/atomic.h"
#include "mongo/platform/compiler.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/background.h"
#include "mongo/util/concurrency/idle_thread_block.h"
#include "mongo/util/decorable.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/log_with_sampling.h"
#include "mongo/util/periodic_runner.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/time_support.h"
#include "mongo/util/timer.h"

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include <boost/optional.hpp>
#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kIndex

namespace mongo {

namespace {
using otel::metrics::MetricNames;
using otel::metrics::MetricsService;
using otel::metrics::MetricUnit;
using otel::metrics::ServerStatusOptions;

using TTLTaskType = std::variant<admission::execution_control::ScopedTaskTypeBackground,
                                 admission::execution_control::ScopedTaskTypeNonDeprioritizable>;

MONGO_FAIL_POINT_DEFINE(hangTTLMonitorWithLock);
MONGO_FAIL_POINT_DEFINE(hangTTLMonitorBetweenPasses);

// A TTL pass completes when there are no more expired documents to remove. A single TTL pass may
// consist of multiple sub-passes. Each sub-pass deletes all the expired documents it can up to
// 'ttlSubPassTargetSecs'. It is possible for a sub-pass to complete before all expired documents
// have been removed.
auto& ttlPasses = MetricsService::instance().createInt64Counter(
    MetricNames::kTtlPasses,
    "Number of passes performed by the TTL monitor.",
    MetricUnit::kEvents,
    {.serverStatusOptions =
         ServerStatusOptions{.dottedPath = "ttl.passes", .role = ClusterRole::None}});
auto& ttlSubPasses = MetricsService::instance().createInt64Counter(
    MetricNames::kTtlSubPasses,
    "Number of sub-passes performed by the TTL monitor.",
    MetricUnit::kEvents,
    {.serverStatusOptions =
         ServerStatusOptions{.dottedPath = "ttl.subPasses", .role = ClusterRole::None}});

// Tracks the total amount of time spent deleting documents in TTL passes.
auto& ttlDuration = MetricsService::instance().createInt64Counter(
    MetricNames::kTtlDuration,
    "The cumulative amount of time that the TTL monitor has spent deleting expired documents and "
    "index keys.",
    MetricUnit::kMicroseconds,
    {.serverStatusOptions =
         ServerStatusOptions{.dottedPath = "ttl.durationMicros", .role = ClusterRole::None}});

// Tracks the number of deleted documents, as well as the number of deleted keys from indexes.
auto& ttlDeletedDocuments = MetricsService::instance().createInt64Counter(
    MetricNames::kTtlDeletedDocuments,
    "The total number of documents deleted from collections with a TTL index.",
    MetricUnit::kCount,
    {.serverStatusOptions =
         ServerStatusOptions{.dottedPath = "ttl.deletedDocuments", .role = ClusterRole::None}});
auto& ttlDeletedKeys = MetricsService::instance().createInt64Counter(
    MetricNames::kTtlDeletedKeys,
    "The number of index keys that the TTL monitor deleted.",
    MetricUnit::kCount,
    {.serverStatusOptions =
         ServerStatusOptions{.dottedPath = "ttl.deletedKeys", .role = ClusterRole::None}});

// Tracks the number of documents and keys examined in TTL passes.
auto& ttlExaminedDocuments = MetricsService::instance().createInt64Counter(
    MetricNames::kTtlExaminedDocuments,
    "The number of documents that the TTL monitor examined.",
    MetricUnit::kCount,
    {.serverStatusOptions =
         ServerStatusOptions{.dottedPath = "ttl.examinedDocuments", .role = ClusterRole::None}});
auto& ttlExaminedKeys = MetricsService::instance().createInt64Counter(
    MetricNames::kTtlExaminedKeys,
    "The number of index keys that the TTL monitor examined.",
    MetricUnit::kCount,
    {.serverStatusOptions =
         ServerStatusOptions{.dottedPath = "ttl.examinedKeys", .role = ClusterRole::None}});

// Tracks the number of TTL deletes skipped due to a TTL secondary index being present, but not
// valid for TTL removal. A non-zero value indicates there is a TTL non-conformant index present and
// users must manually modify the secondary index to utilize automatic TTL deletion.
auto& ttlInvalidTTLIndexSkips = MetricsService::instance().createInt64Counter(
    MetricNames::kTtlInvalidTtlIndexSkips,
    "Number of TTL deletes skipped due to a TTL secondary index being present, but not valid for "
    "TTL deletion.",
    MetricUnit::kCount,
    {.serverStatusOptions =
         ServerStatusOptions{.dottedPath = "ttl.invalidTTLIndexSkips", .role = ClusterRole::None}});

// Tracks how TTL deletion passes interact with execution control: time spent waiting for execution
// tickets, time spent processing while holding them, and how many tickets were acquired (including
// how many came from the low-priority pool when the TTL monitor runs as a background task).
//
// The accumulators below compute the total time TTL passes spend waiting for tickets / processing
// while holding them, each including the in-progress time of a pass currently in that state.
// Because that in-progress portion grows continuously while no ticket events fire, a periodic job
// (installed in startTTLMonitor) samples the accumulators once a second on its own thread and
// advances the 'ttlTimeQueuedForTickets'/'ttlTimeProcessingWithTickets' counters, so
// serverStatus/FTDC reflects a stalled-or-processing pass within ~1s rather than only once it
// completes.
admission::execution_control::InProgressTimeAccumulator ttlTicketQueueAccumulator;
admission::execution_control::InProgressTimeAccumulator ttlTicketProcessingAccumulator;
auto& ttlTimeQueuedForTickets = MetricsService::instance().createInt64Counter(
    MetricNames::kTtlTimeQueuedForTickets,
    "The cumulative amount of time that TTL passes have spent queued waiting for execution "
    "tickets.",
    MetricUnit::kMicroseconds,
    {.serverStatusOptions = ServerStatusOptions{.dottedPath = "ttl.timeQueuedForTicketsMicros",
                                                .role = ClusterRole::None}});
auto& ttlTimeProcessingWithTickets = MetricsService::instance().createInt64Counter(
    MetricNames::kTtlTimeProcessingWithTickets,
    "The cumulative amount of time that TTL passes have spent processing while holding execution "
    "tickets.",
    MetricUnit::kMicroseconds,
    {.serverStatusOptions = ServerStatusOptions{.dottedPath = "ttl.timeProcessingWithTicketsMicros",
                                                .role = ClusterRole::None}});
auto& ttlTicketAdmissions = MetricsService::instance().createInt64Counter(
    MetricNames::kTtlTicketAdmissions,
    "The total number of execution tickets acquired by TTL passes.",
    MetricUnit::kCount,
    {.serverStatusOptions =
         ServerStatusOptions{.dottedPath = "ttl.ticketAdmissions", .role = ClusterRole::None}});
auto& ttlLowPriorityTicketAdmissions = MetricsService::instance().createInt64Counter(
    MetricNames::kTtlLowPriorityTicketAdmissions,
    "The number of low priority execution tickets acquired by TTL passes.",
    MetricUnit::kCount,
    {.serverStatusOptions = ServerStatusOptions{.dottedPath = "ttl.lowPriorityTicketAdmissions",
                                                .role = ClusterRole::None}});
auto& ttlQueuedForTickets = MetricsService::instance().createInt64UpDownCounter(
    MetricNames::kTtlQueuedForTickets,
    "The number of TTL operations currently queued waiting for an execution ticket.",
    MetricUnit::kCount,
    {.serverStatusOptions =
         ServerStatusOptions{.dottedPath = "ttl.queuedForTickets", .role = ClusterRole::None}});

// Builds the recorder callback that mirrors a TTL pass's execution-ticket events into the ttl
// serverStatus counters and accumulators as they happen. The queued/processing time accumulators
// are sampled separately by the periodic job (see startTTLMonitor).
admission::execution_control::ScopedTicketAdmissionStatsRecorder::OnUpdateFn
makeTtlTicketStatsUpdater() {
    return [](const admission::execution_control::TicketAdmissionStats& delta) {
        ttlTicketAdmissions.add(delta.admissions);
        ttlLowPriorityTicketAdmissions.add(delta.lowPriorityAdmissions);
        if (delta.startedQueueing || delta.finishedQueueing) {
            ttlTicketQueueAccumulator.onCountChange(delta.startedQueueing - delta.finishedQueueing);
            ttlQueuedForTickets.add(delta.startedQueueing - delta.finishedQueueing);
        }
        if (delta.admissions || delta.releases) {
            ttlTicketProcessingAccumulator.onCountChange(delta.admissions - delta.releases);
        }
    };
}

// Returns the ticket stats accumulated so far by the recorder that _doTTLPass registers, to
// attribute ticket time to individual deletions in the slow-op logs below.
admission::execution_control::TicketAdmissionStats currentTicketStats(OperationContext* opCtx) {
    auto* recorder = ExecutionAdmissionContext::get(opCtx).getTicketStatsRecorder();
    return recorder ? recorder->stats() : admission::execution_control::TicketAdmissionStats{};
}

const auto getTTLMonitor = ServiceContext::declareDecoration<std::unique_ptr<TTLMonitor>>();

// State for the periodic job that advances the 'ttlTimeQueuedForTickets' /
// 'ttlTimeProcessingWithTickets' counters from their accumulators (see startTTLMonitor). The
// 'lastPushed*' values are the cumulative amounts already reflected in each counter; the job adds
// the (non-negative, monotonic) delta each tick. Touched only by the job's thread. The
// PeriodicJobAnchor stops the job when the ServiceContext is destroyed.
struct TtlTicketTimeUpdater {
    int64_t lastPushedQueuedMicros = 0;
    int64_t lastPushedProcessingMicros = 0;
    PeriodicJobAnchor job;
};
const auto getTtlTicketTimeUpdater = ServiceContext::declareDecoration<TtlTicketTimeUpdater>();

// TODO (SERVER-64506): support change streams' pre- and post-images.
bool isBatchingEnabled(const CollectionPtr& collectionPtr) {
    return ttlMonitorBatchDeletes.load() && !collectionPtr->isChangeStreamPreAndPostImagesEnabled();
}

// When batching is enabled, returns BatchedDeleteStageParams that limit the amount of work done in
// a delete such that it is possible not all expired documents will be removed. Returns nullptr
// otherwise.
//
// When batching is disabled, all expired documents are removed by the delete operation.
std::unique_ptr<BatchedDeleteStageParams> getBatchedDeleteStageParams(bool batchingEnabled) {
    if (!batchingEnabled) {
        return nullptr;
    }

    auto batchedDeleteParams = std::make_unique<BatchedDeleteStageParams>();
    batchedDeleteParams->targetPassDocs = ttlIndexDeleteTargetDocs.load();
    batchedDeleteParams->targetPassTimeMS = Milliseconds(ttlIndexDeleteTargetTimeMS.load());
    batchedDeleteParams->recordLastStagedPosition = true;
    return batchedDeleteParams;
}

// Index names are user-chosen, so index and collection scan resume points need distinct prefixes;
// otherwise an index named like a scan tag would share that scan's resume point.
std::string makeIndexResumeKey(const UUID& uuid, std::string_view indexName) {
    return str::stream() << uuid.toString() << "/index/" << indexName;
}

std::string makeScanResumeKey(const UUID& uuid, std::string_view scanTag) {
    return str::stream() << uuid.toString() << "/scan/" << scanTag;
}

// Generates an expiration date based on the user-configured expireAfterSeconds. Includes special
// 'safe' handling for time-series collections.
Date_t safeExpirationDate(OperationContext* opCtx,
                          const CollectionPtr& coll,
                          Date_t at,
                          std::int64_t expireAfterSeconds) {
    if (auto timeseries = coll->getTimeseriesOptions()) {
        const auto bucketMaxSpan = Seconds(*timeseries->getBucketMaxSpanSeconds());

        // Don't delete data unless it is safely out of range of the bucket maximum time
        // range. On time-series collections, the _id (and thus RecordId) is the minimum
        // time value of a bucket. A bucket may have newer data, so we cannot safely delete
        // the entire bucket yet until the maximum bucket range has passed, even if the
        // minimum value can be expired.
        return at - Seconds(expireAfterSeconds) - bucketMaxSpan;
    }

    return at - Seconds(expireAfterSeconds);
}

//  Computes and returns the start 'RecordIdBound' with the correct type for a bounded, clustered
//  collection scan. All time-series buckets collections delete entries of type 'ObjectId'. All
//  other collections must only delete entries of type 'Date'.
RecordIdBound makeCollScanStartBound(const CollectionPtr& collection, const Date_t startDate) {
    if (collection->getTimeseriesOptions()) {
        auto startOID = OID();
        startOID.init(startDate, /*max=*/false);
        return RecordIdBound(record_id_helpers::keyForOID(startOID));
    }

    return RecordIdBound(record_id_helpers::keyForDate(startDate));
}

//  Computes and returns the end 'RecordIdBound' with the correct type for a bounded, clustered
//  collection scan. All time-series buckets collections delete entries of type 'ObjectId'. All
//  other collections must only delete entries of type 'Date'.
RecordIdBound makeCollScanEndBound(const CollectionPtr& collection, Date_t expirationDate) {
    if (collection->getTimeseriesOptions()) {
        auto endOID = OID();
        endOID.init(expirationDate, /*max=*/true);
        return RecordIdBound(record_id_helpers::keyForOID(endOID));
    }

    return RecordIdBound(record_id_helpers::keyForDate(expirationDate));
}

const IndexCatalogEntry* getValidTTLIndex(OperationContext* opCtx,
                                          TTLCollectionCache* ttlCollectionCache,
                                          const CollectionPtr& collection,
                                          const BSONObj& spec,
                                          std::string indexName) {
    if (!spec.hasField(IndexDescriptor::kExpireAfterSecondsFieldName)) {
        ttlCollectionCache->deregisterTTLIndexByName(collection->uuid(), indexName);
        return nullptr;
    }

    if (!collection->isIndexReady(indexName)) {
        return nullptr;
    }

    const auto entry = collection->getIndexCatalog()->findIndexByName(opCtx, indexName);
    if (!entry) {
        LOGV2_DEBUG(22535, 1, "index not found; skipping ttl job", "index"_attr = spec);
        return nullptr;
    }

    if (IndexType::INDEX_BTREE !=
        IndexNames::nameToType(entry->descriptor()->getAccessMethodName())) {
        LOGV2_ERROR(22541,
                    "special index can't be used as a TTL index, skipping TTL job",
                    "index"_attr = spec);
        ttlInvalidTTLIndexSkips.add(1);
        return nullptr;
    }

    if (auto status = index_key_validate::validateIndexSpecTTL(spec); !status.isOK()) {
        ttlInvalidTTLIndexSkips.add(1);
        LOGV2_ERROR(6909100,
                    "Skipping TTL job due to invalid index spec",
                    "reason"_attr = status.reason(),
                    "ns"_attr = collection->ns(),
                    "uuid"_attr = collection->uuid(),
                    "index"_attr = spec);
        return nullptr;
    }

    return entry;
}

/**
 * Debug info for a fatal error while deleting through a TTL index.
 */
struct TTLIndexDeleteDebugInfo {
    std::string nss;
    std::string indexName;
    std::string indexIdent;
    BSONObj spec;
};

std::string format_as(const TTLIndexDeleteDebugInfo& info) {
    return fmt::format("{{nss: {}, indexName: {}, indexIdent: {}, spec: {}}}",
                       info.nss,
                       info.indexName,
                       info.indexIdent,
                       redact(info.spec).toString());
}
}  // namespace

TTLMonitor::TTLMonitor()
    : BackgroundJob(/*selfDelete=*/false),
      _ttlMonitorSleepSecs(Seconds{ttlMonitorSleepSecs.load()}) {

    _metadataRefreshTaskExecutor = executor::ThreadPoolTaskExecutor::create(
        ThreadPool::make({
            .poolName = "TTLMonitorMetadataRefresh",
            .threadNamePrefix = "TTLMonitorMetadataRefresh-",
            .minThreads = 0,
            .maxThreads = static_cast<size_t>(ttlMonitorMaxMetadataRecoveryThreads.load()),
            .onCreateThread =
                [](const std::string& name) {
                    Client::initThread(name, getGlobalServiceContext()->getService());
                    AuthorizationSession::get(cc())->grantInternalAuthorization();
                },
        }),
        executor::makeNetworkInterface("TTLMonitorMetadataRefreshNetwork"));
    _metadataRefreshTaskExecutor->startup();
}

TTLMonitor* TTLMonitor::get(ServiceContext* serviceCtx) {
    return getTTLMonitor(serviceCtx).get();
}

void TTLMonitor::set(ServiceContext* serviceCtx, std::unique_ptr<TTLMonitor> monitor) {
    auto& ttlMonitor = getTTLMonitor(serviceCtx);
    if (ttlMonitor) {
        invariant(!ttlMonitor->running(),
                  "Tried to reset the TTLMonitor without shutting down the original instance.");
    }

    invariant(monitor);
    ttlMonitor = std::move(monitor);
}

Status TTLMonitor::onUpdateTTLMonitorSleepSeconds(int newSleepSeconds) {
    if (auto client = Client::getCurrent()) {
        if (auto ttlMonitor = TTLMonitor::get(client->getServiceContext())) {
            ttlMonitor->updateSleepSeconds(Seconds{newSleepSeconds});
        }
    } else {
        warnIfSetWithoutClient(kTtlMonitorSleepSecsName);
    }
    return Status::OK();
}

void TTLMonitor::updateSleepSeconds(Seconds newSeconds) {
    {
        std::lock_guard lk(_stateMutex);
        _ttlMonitorSleepSecs = newSeconds;
    }
    _notificationCV.notify_all();
}

void TTLMonitor::run() {
    ThreadClient tc(name(), getGlobalServiceContext()->getService());
    AuthorizationSession::get(cc())->grantInternalAuthorization();

    while (true) {
        {
            auto startTime = Date_t::now();
            // Wait until either ttlMonitorSleepSecs passes, a shutdown is requested, or the
            // sleeping time has changed.
            std::unique_lock<std::mutex> lk(_stateMutex);
            auto deadline = startTime + _ttlMonitorSleepSecs;

            MONGO_IDLE_THREAD_BLOCK;
            while (Date_t::now() <= deadline && !_shuttingDown) {
                _notificationCV.wait_until(lk, deadline.toSystemTimePoint());
                // Recompute the deadline in case the sleep time has changed since we started.
                auto newDeadline = startTime + _ttlMonitorSleepSecs;
                if (deadline != newDeadline) {
                    LOGV2_INFO(7005501,
                               "TTL sleep deadline has changed",
                               "oldDeadline"_attr = deadline,
                               "newDeadline"_attr = newDeadline);
                    deadline = newDeadline;
                }
            }

            if (_shuttingDown) {
                return;
            }
        }

        LOGV2_DEBUG(22528, 3, "thread awake");

        if (!ttlMonitorEnabled.load()) {
            LOGV2_DEBUG(22529, 1, "disabled");
            continue;
        }

        if (lockedForWriting()) {
            // Note: this is not perfect as you can go into fsync+lock between this and actually
            // doing the delete later.
            LOGV2_DEBUG(22530, 3, "locked for writing");
            continue;
        }

        try {
            const auto opCtxPtr = cc().makeOperationContext();
            writeConflictRetry(opCtxPtr.get(), "TTL pass", NamespaceString::kEmpty, [&] {
                hangTTLMonitorBetweenPasses.pauseWhileSet(opCtxPtr.get());

                _doTTLPass(opCtxPtr.get(), Date_t::now());
            });
        } catch (const DBException& ex) {
            LOGV2_WARNING(22537,
                          "TTLMonitor was interrupted, waiting before doing another pass",
                          "interruption"_attr = ex,
                          "wait"_attr = Milliseconds(Seconds(ttlMonitorSleepSecs.load())));
        }
    }
}

void TTLMonitor::shutdown() {
    LOGV2(3684100, "Shutting down TTL collection monitor thread");
    {
        std::lock_guard<std::mutex> lk(_stateMutex);
        _shuttingDown = true;
        _notificationCV.notify_all();
    }

    if (_metadataRefreshTaskExecutor) {
        _metadataRefreshTaskExecutor->shutdown();
        _metadataRefreshTaskExecutor->join();
    }

    wait();
    LOGV2(3684101, "Finished shutting down TTL collection monitor thread");
}

void TTLMonitor::_doTTLPass(OperationContext* opCtx, Date_t at) {
    TTLTaskType task = [&]() -> TTLTaskType {
        if (ttlMonitorBackgroundOperation.load()) {
            return TTLTaskType{
                std::in_place_type<admission::execution_control::ScopedTaskTypeBackground>, opCtx};
        }
        return TTLTaskType{
            std::in_place_type<admission::execution_control::ScopedTaskTypeNonDeprioritizable>,
            opCtx};
    }();

    // Don't do work if we are a secondary (TTL will be handled by primary)
    auto replCoordinator = repl::ReplicationCoordinator::get(opCtx);
    if (replCoordinator && replCoordinator->getSettings().isReplSet() &&
        !replCoordinator->getMemberState().primary()) {
        return;
    }

    // Increment the metric after the TTL work has been finished.
    ON_BLOCK_EXIT([&] { ttlPasses.add(1); });

    // Resume points only skip ahead within one pass; each pass starts from the oldest expired
    // entry again so documents passed over earlier (e.g. unowned then, owned now) are revisited.
    _resumePoints.clear();

    // Keep the ticket metrics up to date as the pass acquires and releases execution tickets, so
    // a pass stalled on ticket admission is visible in serverStatus/FTDC while it is stalled.
    admission::execution_control::ScopedTicketAdmissionStatsRecorder ticketStatsRecorder(
        opCtx, makeTtlTicketStatsUpdater());

    bool moreToDelete = true;
    while (moreToDelete) {
        // Sub-passes may not delete all documents in the interest of fairness. If a sub-pass
        // indicates that it did not delete everything possible, we continue performing sub-passes.
        // This maintains the semantic that a full TTL pass deletes everything it possibly can
        // before sleeping periodically.
        moreToDelete = _doTTLSubPass(opCtx, at);
    }
}

bool TTLMonitor::_doTTLSubPass(OperationContext* opCtx, Date_t at) {
    // If part of replSet but not in a readable state (e.g. during initial sync), skip.
    if (repl::ReplicationCoordinator::get(opCtx)->getSettings().isReplSet() &&
        !repl::ReplicationCoordinator::get(opCtx)->getMemberState().readable())
        return false;

    ON_BLOCK_EXIT([&] { ttlSubPasses.add(1); });

    TTLCollectionCache& ttlCollectionCache = TTLCollectionCache::get(getGlobalServiceContext());

    // Refresh view of current TTL indexes - prevents starvation if a new TTL index is introduced
    // during a long running pass.
    TTLCollectionCache::InfoMap work = ttlCollectionCache.getTTLInfos();

    // When batching is enabled, _doTTLIndexDelete will limit the amount of work it
    // performs in both time and the number of documents it deletes. If it reaches one
    // of these limits on an index, it will return moreToDelete as true, and we will
    // re-visit it, but only after passing through every other TTL index. We repeat this
    // process until we hit the ttlMonitorSubPassTargetSecs time limit.
    //
    // When batching is disabled, _doTTLIndexDelete will delete as many documents as
    // possible without limit.
    Timer timer;
    do {
        TTLCollectionCache::InfoMap moreWork;
        for (const auto& [uuid, infos] : work) {
            for (const auto& info : infos) {
                bool moreToDelete = _doTTLIndexDelete(opCtx, at, &ttlCollectionCache, uuid, info);
                if (moreToDelete) {
                    moreWork[uuid].push_back(info);
                }
            }
        }

        work = moreWork;
    } while (!work.empty() &&
             Seconds(timer.seconds()) < Seconds(ttlMonitorSubPassTargetSecs.load()));


    // More work signals there may more expired documents to visit.
    return !work.empty();
}

bool TTLMonitor::_doTTLIndexDelete(OperationContext* opCtx,
                                   Date_t at,
                                   TTLCollectionCache* ttlCollectionCache,
                                   const UUID& uuid,
                                   const TTLCollectionCache::Info& info) {
    auto collectionCatalog = CollectionCatalog::get(opCtx);

    // The collection was dropped.
    auto nss = collectionCatalog->lookupNSSByUUID(opCtx, uuid);
    if (!nss) {
        if (info.isClustered()) {
            ttlCollectionCache->deregisterTTLClusteredIndex(uuid);
        } else {
            ttlCollectionCache->deregisterTTLIndexByName(uuid, info.getIndexName());
        }
        return false;
    }

    if (nss->isTemporaryReshardingCollection()) {
        // For resharding, the donor shard primary is responsible for performing the TTL
        // deletions.
        return false;
    }

    try {
        uassertStatusOK(userAllowedWriteNS(opCtx, *nss));

        const auto shardVersion = ShardVersionFactory::make(ChunkVersion::IGNORED());
        auto scopedRole = ScopedSetShardRole(opCtx, *nss, shardVersion, boost::none);
        const auto coll =
            acquireCollection(opCtx,
                              CollectionAcquisitionRequest(*nss,
                                                           {boost::none, shardVersion},
                                                           repl::ReadConcernArgs::get(opCtx),
                                                           AcquisitionPrerequisites::kWrite),
                              MODE_IX);

        // The collection with `uuid` might be renamed before the lock and the wrong namespace
        // would be locked and looked up so we double check here.
        if (!coll.exists() || coll.uuid() != uuid)
            return false;

        const auto& collectionPtr = coll.getCollectionPtr();

        if (MONGO_unlikely(hangTTLMonitorWithLock.shouldFail())) {
            LOGV2(22534,
                  "Hanging due to hangTTLMonitorWithLock fail point",
                  "ttlPasses"_attr = ttlPasses.valueForLegacyUse());
            hangTTLMonitorWithLock.pauseWhileSet(opCtx);
        }

        if (!repl::ReplicationCoordinator::get(opCtx)->canAcceptWritesFor(opCtx, *nss)) {
            return false;
        }

        if (info.isClustered()) {
            const auto& collOptions = collectionPtr->getCollectionOptions();
            uassert(5400701,
                    "collection is not clustered but is described as being TTL",
                    collOptions.clusteredIndex);
            invariant(collectionPtr->isClustered());

            auto expireAfterSeconds = collOptions.expireAfterSeconds;
            if (!expireAfterSeconds) {
                ttlCollectionCache->deregisterTTLClusteredIndex(coll.uuid());
                return false;
            }

            if (collectionPtr->getRequiresTimeseriesExtendedRangeSupport()) {
                return _deleteExpiredWithCollscanForTimeseriesExtendedRange(
                    opCtx, at, ttlCollectionCache, coll, *expireAfterSeconds);
            } else {
                return _deleteExpiredWithCollscan(
                    opCtx, at, ttlCollectionCache, coll, *expireAfterSeconds);
            }
        } else {
            return _deleteExpiredWithIndex(
                opCtx, at, ttlCollectionCache, coll, info.getIndexName());
        }
    } catch (const ExceptionFor<ErrorCategory::StaleShardVersionError>& ex) {
        // The TTL index tried to delete some information from a sharded collection through a direct
        // operation against the shard but the filtering metadata was not available.
        //
        // The current TTL task cannot be completed. However, if the critical section is
        // not held the code below will fire an asynchronous refresh, hoping that the
        // next time this task is re-executed the filtering information is already
        // present.
        if (auto staleInfo = ex.extraInfo<StaleConfigInfo>();
            staleInfo && !staleInfo->getCriticalSectionSignal()) {
            _scheduleMetadataRecovery(opCtx, staleInfo->getNss(), ex.toStatus());
        }
        LOGV2_WARNING(6353000,
                      "Error running TTL job on collection: the shard should refresh "
                      "before being able to complete this task",
                      logAttrs(*nss),
                      "error"_attr = ex);
        return false;
    } catch (const DBException& ex) {
        if (!opCtx->checkForInterruptNoAssert().isOK()) {
            // The exception is relevant to the entire TTL monitoring process, not just the specific
            // TTL index. Let the exception escape so it can be addressed at the higher monitoring
            // layer.
            throw;
        }

        LOGV2_ERROR(
            5400703, "Error running TTL job on collection", logAttrs(*nss), "error"_attr = ex);
        return false;
    }
}

bool TTLMonitor::_deleteExpiredWithIndex(OperationContext* opCtx,
                                         Date_t at,
                                         TTLCollectionCache* ttlCollectionCache,
                                         const CollectionAcquisition& collection,
                                         std::string indexName) {
    const auto& collectionPtr = collection.getCollectionPtr();
    if (!collectionPtr->isIndexPresent(indexName)) {
        ttlCollectionCache->deregisterTTLIndexByName(collection.uuid(), indexName);
        return false;
    }

    BSONObj spec = collectionPtr->getIndexSpec(indexName);
    const auto entry = getValidTTLIndex(opCtx, ttlCollectionCache, collectionPtr, spec, indexName);
    if (!entry) {
        return false;
    }

    ScopedDebugInfo ttlIndexDeleteDbg("ttlIndexDelete",
                                      TTLIndexDeleteDebugInfo{
                                          .nss = toStringForLogging(collection.nss()),
                                          .indexName = indexName,
                                          .indexIdent = entry->getIdent(),
                                          .spec = spec.getOwned(),
                                      });

    const auto desc = entry->descriptor();

    LOGV2_DEBUG(22533,
                1,
                "running TTL job for index",
                logAttrs(collection.nss()),
                "key"_attr = desc->keyPattern(),
                "name"_attr = indexName);

    auto expireAfterSeconds = spec[IndexDescriptor::kExpireAfterSecondsFieldName].safeNumberLong();
    const Date_t kDawnOfTime = Date_t::fromMillisSinceEpoch(std::numeric_limits<long long>::min());
    const auto expirationDate = safeExpirationDate(opCtx, collectionPtr, at, expireAfterSeconds);
    const BSONObj startKey = BSON("" << kDawnOfTime);
    const BSONObj endKey = BSON("" << expirationDate);

    auto key = desc->keyPattern();
    // The canonical check as to whether a key pattern element is "ascending" or
    // "descending" is (elt.number() >= 0).  This is defined by the Ordering class.
    const InternalPlanner::Direction direction = (key.firstElement().number() >= 0)
        ? InternalPlanner::Direction::FORWARD
        : InternalPlanner::Direction::BACKWARD;

    // We need to pass into the DeleteStageParams (below) a CanonicalQuery with a BSONObj that
    // queries for the expired documents correctly so that we do not delete documents that are
    // not actually expired when our snapshot changes during deletion.
    const char* keyFieldName = key.firstElement().fieldName();
    BSONObj query = BSON(keyFieldName << BSON("$gte" << kDawnOfTime << "$lte" << expirationDate));
    auto findCommand = std::make_unique<FindCommandRequest>(collection.nss());
    findCommand->setFilter(query);
    auto canonicalQuery = std::make_unique<CanonicalQuery>(CanonicalQueryParams{
        .expCtx = ExpressionContextBuilder{}.fromRequest(opCtx, *findCommand).build(),
        .parsedFind = ParsedFindCommandParams{std::move(findCommand)}});

    DeleteStageParams params;
    OpDebug opDebug;
    params.opDebug = &opDebug;
    params.isMulti = true;
    params.canonicalQuery = canonicalQuery.get();

    // Maintain a consistent view of whether batching is enabled - batching depends on
    // parameters that can be set at runtime, and it is illegal to try to get
    // BatchedDeleteStageStats from a non-batched delete.
    const bool batchingEnabled = isBatchingEnabled(collection.getCollectionPtr());

    // Continue after the last entry the previous attempt on this index staged. The scan order is
    // oldest first in both directions, so the resume key only ever replaces the start key.
    const auto resumeKey = makeIndexResumeKey(collection.uuid(), indexName);
    BSONObj scanStartKey = startKey;
    auto boundInclusion = BoundInclusion::kIncludeBothStartAndEndKeys;
    auto it = _resumePoints.find(resumeKey);
    // Only a Date key lies inside the TTL bounds. Any other start key would scan entries the
    // canonical query excludes, and the delete stage does not recheck the query for them.
    if (it != _resumePoints.end() &&
        (it->second.indexKey.isEmpty() ||
         it->second.indexKey.firstElement().type() != BSONType::date)) {
        _resumePoints.erase(it);
        it = _resumePoints.end();
    }
    if (batchingEnabled && it != _resumePoints.end()) {
        scanStartKey = it->second.indexKey;
        if (it->second.excludeIndexKey) {
            boundInclusion = BoundInclusion::kIncludeEndKeyOnly;
        }
        LOGV2_DEBUG(9277901,
                    2,
                    "Resuming TTL deletion on index after previous attempt met a pass target",
                    logAttrs(collection.nss()),
                    "index"_attr = indexName,
                    "resumeKey"_attr = redact(scanStartKey),
                    "excludeResumeKey"_attr = it->second.excludeIndexKey);
    }

    Timer timer;
    const auto ticketStatsBase = currentTicketStats(opCtx);
    auto exec = InternalPlanner::deleteWithIndexScan(opCtx,
                                                     collection,
                                                     std::move(params),
                                                     entry,
                                                     scanStartKey,
                                                     endKey,
                                                     boundInclusion,
                                                     PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                     direction,
                                                     getBatchedDeleteStageParams(batchingEnabled));

    try {
        opDebug.getAdditiveMetrics().ndeleted = exec->executeDelete();
        const auto numDeletedDocs = opDebug.getAdditiveMetrics().ndeleted.value();
        const auto numDeletedKeys = opDebug.getAdditiveMetrics().keysDeleted.value_or(0ll);
        ttlDeletedDocuments.add(numDeletedDocs);
        ttlDeletedKeys.add(numDeletedKeys);
        PSAMEStalenessTracker::get(opCtx->getServiceContext())
            .onWrite(opCtx, collection.nss(), opDebug);

        const auto duration = timer.elapsed();
        PlanSummaryStats summaryStats;
        const auto& explainer = exec->getPlanExplainer();
        explainer.getSummaryStats(&summaryStats);
        ttlExaminedDocuments.add(summaryStats.totalDocsExamined);
        ttlExaminedKeys.add(summaryStats.totalKeysExamined);
        ttlDuration.add(durationCount<Microseconds>(duration));

        if (shouldLogSlowOpWithSampling(opCtx,
                                        logv2::LogComponent::kIndex,
                                        duration_cast<Milliseconds>(duration),
                                        Milliseconds(serverGlobalParams.slowMS.load()))
                .first) {
            const auto ticketStats = currentTicketStats(opCtx) - ticketStatsBase;
            LOGV2(5479200,
                  "Deleted expired documents using index",
                  logAttrs(collection.nss()),
                  "index"_attr = indexName,
                  "numDeleted"_attr = numDeletedDocs,
                  "numKeysDeleted"_attr = numDeletedKeys,
                  "numKeysExamined"_attr = summaryStats.totalKeysExamined,
                  "numDocsExamined"_attr = summaryStats.totalDocsExamined,
                  "duration"_attr = duration_cast<Milliseconds>(duration),
                  "timeQueuedForTicketsMicros"_attr = ticketStats.timeQueuedMicros,
                  "timeProcessingWithTicketsMicros"_attr = ticketStats.timeProcessingMicros,
                  "ticketAdmissions"_attr = ticketStats.admissions,
                  "lowPriorityTicketAdmissions"_attr = ticketStats.lowPriorityAdmissions,
                  "ticketQueueEntries"_attr = ticketStats.startedQueueing);
        }

        if (batchingEnabled) {
            auto batchedDeleteStats = exec->getBatchedDeleteStats();
            _updateResumePoint(resumeKey, batchedDeleteStats);
            // A pass target met implies there may be more to delete.
            return batchedDeleteStats.passTargetMet;
        }
    } catch (const ExceptionFor<ErrorCodes::QueryPlanKilled>&) {
        // It is expected that a collection drop can kill a query plan while the TTL monitor
        // is deleting an old document, so ignore this error.
    }
    return false;
}

bool TTLMonitor::_deleteExpiredWithCollscan(OperationContext* opCtx,
                                            Date_t at,
                                            TTLCollectionCache* ttlCollectionCache,
                                            const CollectionAcquisition& collection,
                                            int64_t expireAfterSeconds) {
    LOGV2_DEBUG(5400704, 1, "running TTL job for clustered collection", logAttrs(collection.nss()));
    const auto& collectionPtr = collection.getCollectionPtr();

    const auto startId = makeCollScanStartBound(collectionPtr, Date_t{});

    const auto expirationDate = safeExpirationDate(opCtx, collectionPtr, at, expireAfterSeconds);
    const auto endId = makeCollScanEndBound(collectionPtr, expirationDate);

    return _performDeleteExpiredWithCollscan(opCtx,
                                             collection,
                                             startId,
                                             endId,
                                             /*forward=*/true,
                                             /*filter=*/nullptr,
                                             /*resumeTag=*/"$clustered"sv);
}

bool TTLMonitor::_deleteExpiredWithCollscanForTimeseriesExtendedRange(
    OperationContext* opCtx,
    Date_t at,
    TTLCollectionCache* ttlCollectionCache,
    const CollectionAcquisition& collection,
    int64_t expireAfterSeconds) {
    // We cannot rely on the _id index for time-series data with extended time ranges. In theory
    // data eligible for deletion could be located anywhere in the collection. It would not be
    // performant to consider any bucket document. We instead run the deletion in two separate
    // batches: [epoch, at-expiry] and [2038, 2106]. The second range will include data prior to
    // the epoch unless they are too far from the epoch that cause then to be truncated into the
    // [at-expiry, 2038] range that we don't consider for deletion. This is an acceptable tradeoff
    // until we have a new _id format for time-series.
    LOGV2_DEBUG(9736801,
                1,
                "running TTL job for timeseries collection with extended range",
                logAttrs(collection.nss()));

    const auto& collectionPtr = collection.getCollectionPtr();
    bool passTargetMet = false;

    auto timeSeriesOptions = collectionPtr->getTimeseriesOptions();
    std::string timeField = std::string{timeseries::kControlMaxFieldNamePrefix} +
        std::string{timeSeriesOptions->getTimeField()};
    LTEMatchExpression filter(boost::optional<std::string_view>{timeField},
                              Value{at - Seconds(expireAfterSeconds)});

    // Delete from the beginning of the clustered _id index. In the typical case we consider
    // anything from the epoch to at-expiry eligible for deletion. We add a filter to ensure we
    // don't delete any data after 2038 that is not eligible for deletion.
    {
        const auto startId = makeCollScanStartBound(collectionPtr, Date_t{});
        const auto expirationDate =
            safeExpirationDate(opCtx, collectionPtr, at, expireAfterSeconds);
        const auto endId = makeCollScanEndBound(collectionPtr, expirationDate);

        passTargetMet |= _performDeleteExpiredWithCollscan(opCtx,
                                                           collection,
                                                           startId,
                                                           endId,
                                                           /*forward=*/true,
                                                           &filter,
                                                           /*resumeTag=*/"$extendedRangeForward"sv);
    }

    // Delete from the end of the clustered _id index. In the typical case nothing should be
    // deleted. But data prior to 1970 is sorted at the end and is eligible for deletion. We add a
    // filter to ensure we only delete such data.    {
    {
        // 0x80000000 (in seconds) is the first value that no longer fits in a signed 32bit integer.
        // We subtract the bucket span to get the beginning of the range we should consider
        // deleting.
        const auto startId = makeCollScanStartBound(
            collectionPtr,
            Date_t::fromMillisSinceEpoch((static_cast<long long>(0x80000000) -
                                          *timeSeriesOptions->getBucketMaxSpanSeconds()) *
                                         1000));

        const auto endId = makeCollScanEndBound(
            collectionPtr, Date_t::fromMillisSinceEpoch(static_cast<long long>(0xFFFFFFFF) * 1000));

        passTargetMet |=
            _performDeleteExpiredWithCollscan(opCtx,
                                              collection,
                                              startId,
                                              endId,
                                              /*forward=*/false,
                                              &filter,
                                              /*resumeTag=*/"$extendedRangeBackward"sv);
    }
    return passTargetMet;
}


bool TTLMonitor::_performDeleteExpiredWithCollscan(OperationContext* opCtx,
                                                   const CollectionAcquisition& collection,
                                                   const RecordIdBound& startBound,
                                                   const RecordIdBound& endBound,
                                                   bool forward,
                                                   const MatchExpression* filter,
                                                   std::string_view resumeTag) {
    DeleteStageParams params;
    OpDebug opDebug;
    params.opDebug = &opDebug;
    params.isMulti = true;

    // Maintain a consistent view of whether batching is enabled - batching depends on
    // parameters that can be set at runtime, and it is illegal to try to get
    // BatchedDeleteStageStats from a non-batched delete.
    const bool batchingEnabled = isBatchingEnabled(collection.getCollectionPtr());

    // Continue after the last record the previous attempt on this scan staged. The scan starts at
    // 'startBound' when forward and at 'endBound' when backward.
    const auto resumeKey = makeScanResumeKey(collection.uuid(), resumeTag);
    RecordIdBound minRecord = startBound;
    RecordIdBound maxRecord = endBound;
    auto boundInclusion = CollectionScanParams::ScanBoundInclusion::kIncludeBothStartAndEndRecords;
    auto it = _resumePoints.find(resumeKey);
    // This delete has no filter, so a resume RecordId outside the scan bounds would delete records
    // that are not TTL-eligible.
    if (it != _resumePoints.end() &&
        (it->second.recordId < startBound.recordId() ||
         it->second.recordId > endBound.recordId())) {
        _resumePoints.erase(it);
        it = _resumePoints.end();
    }
    if (batchingEnabled && it != _resumePoints.end()) {
        (forward ? minRecord : maxRecord) = RecordIdBound(it->second.recordId);
        boundInclusion = CollectionScanParams::ScanBoundInclusion::kIncludeEndRecordOnly;
        LOGV2_DEBUG(9277902,
                    2,
                    "Resuming TTL deletion on clustered collection after previous attempt met a "
                    "pass target",
                    logAttrs(collection.nss()),
                    "scan"_attr = resumeTag,
                    "resumeRecordId"_attr = it->second.recordId);
    }

    // Deletes records using a bounded collection scan from the beginning of time to the
    // expiration time (inclusive).
    Timer timer;
    const auto ticketStatsBase = currentTicketStats(opCtx);
    auto exec = InternalPlanner::deleteWithCollectionScan(
        opCtx,
        collection,
        std::move(params),
        PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
        forward ? InternalPlanner::Direction::FORWARD : InternalPlanner::Direction::BACKWARD,
        minRecord,
        maxRecord,
        boundInclusion,
        getBatchedDeleteStageParams(batchingEnabled),
        filter);

    try {
        opDebug.getAdditiveMetrics().ndeleted = exec->executeDelete();
        const auto numDeletedDocs = opDebug.getAdditiveMetrics().ndeleted.value();
        const auto numDeletedKeys = opDebug.getAdditiveMetrics().keysDeleted.value_or(0ll);
        ttlDeletedDocuments.add(numDeletedDocs);
        ttlDeletedKeys.add(numDeletedKeys);
        PSAMEStalenessTracker::get(opCtx->getServiceContext())
            .onWrite(opCtx, collection.nss(), opDebug);

        const auto duration = timer.elapsed();
        PlanSummaryStats summaryStats;
        const auto& explainer = exec->getPlanExplainer();
        explainer.getSummaryStats(&summaryStats);
        ttlExaminedDocuments.add(summaryStats.totalDocsExamined);
        ttlExaminedKeys.add(summaryStats.totalKeysExamined);
        ttlDuration.add(durationCount<Microseconds>(duration));

        if (shouldLogSlowOpWithSampling(opCtx,
                                        logv2::LogComponent::kIndex,
                                        duration_cast<Milliseconds>(duration),
                                        Milliseconds(serverGlobalParams.slowMS.load()))
                .first) {
            const auto ticketStats = currentTicketStats(opCtx) - ticketStatsBase;
            LOGV2(5400702,
                  "Deleted expired documents using clustered index scan",
                  logAttrs(collection.nss()),
                  "numDeleted"_attr = numDeletedDocs,
                  "numKeysDeleted"_attr = numDeletedKeys,
                  "numKeysExamined"_attr = summaryStats.totalKeysExamined,
                  "numDocsExamined"_attr = summaryStats.totalDocsExamined,
                  "duration"_attr = duration_cast<Milliseconds>(duration),
                  "extendedRange"_attr =
                      collection.getCollectionPtr()->getRequiresTimeseriesExtendedRangeSupport(),
                  "timeQueuedForTicketsMicros"_attr = ticketStats.timeQueuedMicros,
                  "timeProcessingWithTicketsMicros"_attr = ticketStats.timeProcessingMicros,
                  "ticketAdmissions"_attr = ticketStats.admissions,
                  "lowPriorityTicketAdmissions"_attr = ticketStats.lowPriorityAdmissions,
                  "ticketQueueEntries"_attr = ticketStats.startedQueueing);
        }
        if (batchingEnabled) {
            auto batchedDeleteStats = exec->getBatchedDeleteStats();
            _updateResumePoint(resumeKey, batchedDeleteStats);
            // A pass target met implies there may be more work to be done on the index.
            return batchedDeleteStats.passTargetMet;
        }
    } catch (const ExceptionFor<ErrorCodes::QueryPlanKilled>&) {
        // It is expected that a collection drop can kill a query plan while the TTL monitor
        // is deleting an old document, so ignore this error.
    }

    return false;
}

void startTTLMonitor(ServiceContext* serviceContext, bool setupOnly) {
    std::unique_ptr<TTLMonitor> ttlMonitor = std::make_unique<TTLMonitor>();
    if (!setupOnly)
        ttlMonitor->go();
    TTLMonitor::set(serviceContext, std::move(ttlMonitor));

    if (setupOnly) {
        // Skip the sampler if we're only setting up the monitor for testing.
        return;
    }

    // Sample the queued- and processing-time accumulators once a second and advance their counters
    // by the elapsed delta. Runs on the PeriodicRunner (not the TTL thread) so a pass blocked
    // waiting for a ticket, or holding one while processing, still has its in-progress time
    // reflected in serverStatus/FTDC.
    auto& updater = getTtlTicketTimeUpdater(serviceContext);

    // startTTLMonitor() may be called again after shutdownTTLMonitor(), stop any previously
    // installed job.
    if (updater.job.isValid()) {
        updater.job.stop();
    }
    updater.job = serviceContext->getPeriodicRunner()->makeJob(PeriodicRunner::PeriodicJob{
        "TTLTicketTimeMetricUpdater",
        [&updater](Client*) {
            const int64_t queued = ttlTicketQueueAccumulator.totalMicros();
            ttlTimeQueuedForTickets.add(queued - updater.lastPushedQueuedMicros);
            updater.lastPushedQueuedMicros = queued;

            const int64_t processing = ttlTicketProcessingAccumulator.totalMicros();
            ttlTimeProcessingWithTickets.add(processing - updater.lastPushedProcessingMicros);
            updater.lastPushedProcessingMicros = processing;
        },
        Seconds(1),
        false /*isKillableByStepdown*/});
    updater.job.start();
}

void shutdownTTLMonitor(ServiceContext* serviceContext) {
    TTLMonitor* ttlMonitor = TTLMonitor::get(serviceContext);
    // We allow the TTLMonitor not to be set in case shutdown occurs before the thread has been
    // initialized.
    if (ttlMonitor) {
        ttlMonitor->shutdown();
    }
}

long long TTLMonitor::getTTLPasses_forTest() {
    return ttlPasses.valueForLegacyUse();
}

long long TTLMonitor::getTTLSubPasses_forTest() {
    return ttlSubPasses.valueForLegacyUse();
}

long long TTLMonitor::getTTLDurationMicros_forTest() {
    return ttlDuration.valueForLegacyUse();
}

long long TTLMonitor::getTTLDeletedDocuments_forTest() {
    return ttlDeletedDocuments.valueForLegacyUse();
}

long long TTLMonitor::getTTLDeletedKeys_forTest() {
    return ttlDeletedKeys.valueForLegacyUse();
}

long long TTLMonitor::getTTLExaminedDocuments_forTest() {
    return ttlExaminedDocuments.valueForLegacyUse();
}

long long TTLMonitor::getTTLExaminedKeys_forTest() {
    return ttlExaminedKeys.valueForLegacyUse();
}

long long TTLMonitor::getInvalidTTLIndexSkips_forTest() {
    return ttlInvalidTTLIndexSkips.valueForLegacyUse();
}

void TTLMonitor::_updateResumePoint(std::string_view resumeKey, const BatchedDeleteStats& stats) {
    if (!stats.passTargetMet) {
        _resumePoints.erase(resumeKey);
        return;
    }
    if (!stats.lastStagedPosition) {
        // Stopped on the time target before staging anything; nothing new to skip past.
        return;
    }
    const auto& staged = *stats.lastStagedPosition;

    auto [it, inserted] = _resumePoints.try_emplace(resumeKey);
    auto& resumePoint = it->second;
    // An attempt that started at an inclusive resume key, deleted nothing and staged nothing beyond
    // that key made no progress. Starting at the same key again would stage the same entries. If
    // it deleted something, the next attempt at the same key sees different entries.
    resumePoint.excludeIndexKey = !inserted && !resumePoint.excludeIndexKey &&
        stats.docsDeleted == 0 && !staged.indexKey.isEmpty() &&
        resumePoint.indexKey.binaryEqual(staged.indexKey);
    resumePoint.indexKey = staged.indexKey;
    resumePoint.recordId = staged.recordId;
}

void TTLMonitor::_scheduleMetadataRecovery(OperationContext* opCtx,
                                           const NamespaceString& nss,
                                           const Status& staleStatus) {
    {
        std::lock_guard lk(_stateMutex);
        if (!_namespacesRequiringMetadataRefresh.insert(nss).second) {
            // This nss already has a refresh scheduled.
            return;
        }
    }

    ExecutorFuture<void>(_metadataRefreshTaskExecutor)
        .then([staleStatus] {
            auto uniqueOpCtx = cc().makeOperationContext();
            auto opCtx = uniqueOpCtx.get();
            shard_role_loop::RetryContext shardRoleRetryCtx;
            shard_role_loop::handleStaleError(opCtx, staleStatus, shardRoleRetryCtx);
        })
        .onCompletion([this, nss](const Status& s) {
            std::lock_guard lk(_stateMutex);
            _namespacesRequiringMetadataRefresh.erase(nss);
        })
        .getAsync([](auto) {});
}


}  // namespace mongo
