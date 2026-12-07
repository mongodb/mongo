// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/namespace_string.h"
#include "mongo/db/query/compiler/ce/persistence/psame_queue.h"
#include "mongo/platform/atomic.h"
#include "mongo/platform/rwmutex.h"
#include "mongo/stdx/unordered_map.h"
#include "mongo/util/modules.h"
#include "mongo/util/uuid.h"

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
     * Records the documents that the operation 'opDebug' describes wrote to the collection 'nss'.
     */
    void onWrite(OperationContext* opCtx,
                 const NamespaceString& nss,
                 const OpDebug& opDebug) noexcept;

private:
    struct Refresh {
        UUID collectionUuid;
        long long docsWrittenSinceRefresh;
        long long docsAtLastRefresh;
    };

    class TrackedCollection {
    public:
        explicit TrackedCollection(long long docsAtLastRefresh)
            : _docsAtLastRefresh(docsAtLastRefresh) {}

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
    };

    /**
     * Returns the tracked collection 'nss' names, tracking it from now on if it was not yet.
     */
    TrackedCollection* findOrStartTracking(OperationContext* opCtx, const NamespaceString& nss);

    /**
     * Schedules a refresh for the collection 'nss' with the given 'refresh' information into the
     * PSAME queue.
     */
    void scheduleRefresh(const NamespaceString& nss, const Refresh& refresh);

    PSAMEQueue& _psameQueue;

    // Shared to find a tracked collection, exclusive to start tracking one.
    RWMutex _mutex;
    // Mapping from namespace string to tracked collection, that keeps track of the documents
    // modified per collection.
    stdx::unordered_map<NamespaceString, TrackedCollection> _collections;
};

}  // namespace mongo
