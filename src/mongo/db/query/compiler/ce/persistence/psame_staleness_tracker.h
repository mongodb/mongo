// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/namespace_string.h"
#include "mongo/db/query/compiler/ce/persistence/psame_queue.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/platform/atomic.h"
#include "mongo/platform/rwmutex.h"
#include "mongo/stdx/unordered_map.h"
#include "mongo/util/modules.h"
#include "mongo/util/uuid.h"

#include <memory>

#include <boost/optional/optional.hpp>

namespace mongo {

class OpDebug;
class OperationContext;
class ServiceContext;

/**
 * Counts the documents modified per collection since PSAME last asked to refresh its
 * statistics. Triggers stats refresh when a collection becomes stale.
 */
class [[MONGO_MOD_PUBLIC]] PSAMEStalenessTracker {
public:
    static PSAMEStalenessTracker& get(ServiceContext* serviceContext);

    /**
     * Refresh requests go to 'psameQueue'.
     */
    explicit PSAMEStalenessTracker(PSAMEQueue& psameQueue);

    /**
     * Records the documents that the operation 'opDebug' describes wrote to the collection 'nss',
     * while PSAME is enabled.
     */
    void onWrite(OperationContext* opCtx, const NamespaceString& nss, const OpDebug& opDebug);

    /**
     * Stops tracking the dropped collection 'nss' once the WriteUnitOfWork dropping it commits.
     */
    void onCollectionDropped(OperationContext* opCtx, const NamespaceString& nss);

private:
    struct Refresh {
        UUID collectionUuid;
        long long docsWrittenSinceRefresh;
        long long docsAtLastRefresh;
    };

    class TrackedCollection {
    public:
        TrackedCollection(OperationContext* opCtx, const CollectionPtr& collection)
            : _docsAtLastRefresh(collection->numRecords(opCtx)),
              // Time-series collections are ignored because no statistic supports them.
              // TODO SERVER-132557. Remove this once time-series collections are supported.
              _isIgnored(collection->isTimeseriesCollection()) {}

        /**
         * Whether the writes to the collection are ignored, because no statistic supports it.
         */
        bool isIgnored() const {
            return _isIgnored;
        }

        /**
         * Adds 'modifiedDocsCount' to the documents modified in the collection 'nss' since its last
         * refresh. Once that makes it stale, resets its staleness and returns the refresh it is
         * due for.
         */
        boost::optional<Refresh> updateStaleness(OperationContext* opCtx,
                                                 const NamespaceString& nss,
                                                 long long modifiedDocsCount);

    private:
        // TODO SERVER-135437: Make the threshold configurable.
        static constexpr double kStalenessThreshold = 0.1;

        bool isStale() const {
            return _docsWrittenSinceRefresh.load() >
                kStalenessThreshold * _docsAtLastRefresh.load();
        }

        Atomic<long long> _docsWrittenSinceRefresh;
        Atomic<long long> _docsAtLastRefresh;
        const bool _isIgnored;
    };

    /**
     * Returns the tracked collection 'nss' names, tracking it from now on if it was not yet.
     * Returns null if the collection doesn't exist.
     */
    std::shared_ptr<TrackedCollection> findOrStartTracking(OperationContext* opCtx,
                                                           const NamespaceString& nss);

    /**
     * Schedules a refresh for the collection 'nss' with the given 'refresh' information into the
     * PSAME queue.
     */
    void scheduleRefresh(const NamespaceString& nss, const Refresh& refresh);

    PSAMEQueue& _psameQueue;

    // Shared to find a tracked collection, exclusive to start or stop tracking one.
    RWMutex _mutex;
    // Mapping from namespace string to tracked collection, that keeps track of the documents
    // modified per collection.
    // Shared, so that an entry outlives its erasure while writers use it.
    stdx::unordered_map<NamespaceString, std::shared_ptr<TrackedCollection>> _collections;
};

}  // namespace mongo
