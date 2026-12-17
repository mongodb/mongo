// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/persistence/psame_staleness_tracker.h"

#include "mongo/bson/timestamp.h"
#include "mongo/db/op_debug.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/compiler/ce/persistence/persistent_stats_manager.h"
#include "mongo/db/query/compiler/ce/persistence/refresh_collection_stats_task.h"
#include "mongo/db/repl/read_concern_args.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"

#include <memory>
#include <mutex>
#include <shared_mutex>

#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQueryCE

namespace mongo {
namespace {

const auto getPSAMEStalenessTracker =
    ServiceContext::declareDecoration<boost::optional<PSAMEStalenessTracker>>();

const ServiceContext::ConstructorActionRegisterer serviceTrackerRegisterer{
    "PSAMEStalenessTracker", [](ServiceContext* serviceContext) {
        getPSAMEStalenessTracker(serviceContext).emplace(PSAMEQueue::get(serviceContext));
    }};

CollectionAcquisition acquireWrittenCollection(OperationContext* opCtx,
                                               const NamespaceString& nss) {
    return acquireCollectionMaybeLockFree(
        opCtx,
        CollectionAcquisitionRequest(nss,
                                     PlacementConcern::kPretendUnsharded,
                                     repl::ReadConcernArgs::get(opCtx),
                                     AcquisitionPrerequisites::kRead));
}

}  // namespace

PSAMEStalenessTracker& PSAMEStalenessTracker::get(ServiceContext* serviceContext) {
    return getPSAMEStalenessTracker(serviceContext).value();
}

PSAMEStalenessTracker::PSAMEStalenessTracker(PSAMEQueue& psameQueue) : _psameQueue(psameQueue) {}

void PSAMEStalenessTracker::onWrite(OperationContext* opCtx,
                                    const NamespaceString& nss,
                                    const OpDebug& opDebug) {
    try {
        const auto& metrics = opDebug.getAdditiveMetrics();
        // TODO SERVER-140533: Count only this call's inserts when several calls share the CurOp,
        // as $merge and $out do.
        // TODO SERVER-134988: Count the docs that statements failing midway already wrote, once
        // OpDebug records them.
        const long long docsWritten = metrics.ninserted.value_or(0) +
            metrics.nUpserted.value_or(0) + metrics.nModified.value_or(0) +
            metrics.ndeleted.value_or(0);
        if (docsWritten == 0 || !nss.isReplicated() || !isPSAMEEnabled(opCtx)) {
            return;
        }

        const auto tracked = findOrStartTracking(opCtx, nss);
        if (!tracked || tracked->isIgnored()) {
            return;
        }

        if (const auto refresh = tracked->updateStaleness(opCtx, nss, docsWritten);
            refresh.has_value()) {
            scheduleRefresh(nss, refresh.value());
        }
    } catch (...) {
        // TODO SERVER-140378. Move this catch-all approach into the CommandFinishedObserver.
        LOGV2_ERROR(14037600,
                    "Failed to track the staleness of a collection's persistent statistics",
                    logAttrs(nss),
                    "error"_attr = exceptionToStatus());
    }
}

void PSAMEStalenessTracker::onCollectionDropped(OperationContext* opCtx,
                                                const NamespaceString& nss) {
    shard_role_details::getRecoveryUnit(opCtx)->onCommit(
        [this, nss](OperationContext*, boost::optional<Timestamp>) {
            std::lock_guard lk(_mutex);
            _collections.erase(nss);
        });
}

std::shared_ptr<PSAMEStalenessTracker::TrackedCollection>
PSAMEStalenessTracker::findOrStartTracking(OperationContext* opCtx, const NamespaceString& nss) {
    {
        std::shared_lock lk(_mutex);
        if (auto it = _collections.find(nss); it != _collections.end()) {
            return it->second;
        }
    }

    // Locked, so that a concurrent drop cannot erase the entry before it is inserted.
    const auto collection =
        acquireCollection(opCtx,
                          CollectionAcquisitionRequest(nss,
                                                       PlacementConcern::kPretendUnsharded,
                                                       repl::ReadConcernArgs::get(opCtx),
                                                       AcquisitionPrerequisites::kRead),
                          MODE_IS);
    if (!collection.exists()) {
        // A collection may not be found if dropped concurrently.
        return nullptr;
    }

    auto tracked = std::make_shared<TrackedCollection>(opCtx, collection.getCollectionPtr());
    std::lock_guard lk(_mutex);
    return _collections.try_emplace(nss, std::move(tracked)).first->second;
}

boost::optional<PSAMEStalenessTracker::Refresh>
PSAMEStalenessTracker::TrackedCollection::updateStaleness(OperationContext* opCtx,
                                                          const NamespaceString& nss,
                                                          long long docsWritten) {
    _docsWrittenSinceRefresh.addAndFetch(docsWritten);
    if (!isStale()) {
        return boost::none;
    }

    const long long docsAtLastRefresh = _docsAtLastRefresh.load();
    const long long docsWrittenSinceRefresh = _docsWrittenSinceRefresh.swap(0);
    const auto collection = acquireWrittenCollection(opCtx, nss);
    if (!collection.exists()) {
        return boost::none;
    }

    _docsAtLastRefresh.store(collection.getCollectionPtr()->numRecords(opCtx));
    return Refresh{.collectionUuid = collection.uuid(),
                   .docsWrittenSinceRefresh = docsWrittenSinceRefresh,
                   .docsAtLastRefresh = docsAtLastRefresh};
}

void PSAMEStalenessTracker::scheduleRefresh(const NamespaceString& nss, const Refresh& refresh) {
    if (!_psameQueue.tryPush(std::make_unique<RefreshCollectionStatsTask>(
            NamespaceStringOrUUID(nss.dbName(), refresh.collectionUuid)))) {
        // TODO SERVER-135432: Count the dropped requests.
        LOGV2_DEBUG(14037601,
                    5,
                    "Dropping the request to refresh stale persistent statistics: the PSAME queue "
                    "is full or closed",
                    logAttrs(nss),
                    "collectionUuid"_attr = refresh.collectionUuid);
        return;
    }

    LOGV2_DEBUG(14037602,
                1,
                "Scheduled a refresh of stale persistent statistics",
                logAttrs(nss),
                "collectionUuid"_attr = refresh.collectionUuid,
                "docsWrittenSinceRefresh"_attr = refresh.docsWrittenSinceRefresh,
                "docsAtLastRefresh"_attr = refresh.docsAtLastRefresh);
}

}  // namespace mongo
