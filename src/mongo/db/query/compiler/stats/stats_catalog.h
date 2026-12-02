// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/db/database_name.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/collation/collator_interface.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats.h"
#include "mongo/db/query/compiler/stats/ce_histogram.h"
#include "mongo/db/query/compiler/stats/field_stats_cache.h"
#include "mongo/db/query/compiler/stats/stats_cache.h"
#include "mongo/db/query/compiler/stats/stats_cache_loader.h"
#include "mongo/db/service_context.h"
#include "mongo/util/concurrency/thread_pool.h"
#include "mongo/util/modules.h"
#include "mongo/util/uuid.h"

#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace mongo::stats {
/**
 * This class owns statsCache and manages executor lifetime.
 */
class [[MONGO_MOD_PUBLIC]] StatsCatalog {
public:
    /**
     * Stores the catalog on the specified service context. May only be called once for the lifetime
     * of the service context.
     */
    static void set(ServiceContext* serviceContext, std::unique_ptr<StatsCatalog> catalog);

    static StatsCatalog& get(ServiceContext* serviceContext);
    static StatsCatalog& get(OperationContext* opCtx);

    /**
     * The constructor provides the Service under which the cache needs to be instantiated, and a
     * Thread pool to be used for invoking the blocking 'lookup' calls. The size is the number of
     * entries the underlying LRU cache will hold.
     */
    StatsCatalog(Service* service, std::unique_ptr<StatsCacheLoader> cacheLoader);

    ~StatsCatalog();

    StatusWith<std::shared_ptr<const CEHistogram>> getHistogram(OperationContext* opCtx,
                                                                const NamespaceString& nss,
                                                                const std::string& path);

    /**
     * Returns the persisted statistics for 'fieldPath' of the collection identified by
     * 'collectionUuid', or nullptr if none are persisted, or the persisted document is malformed or
     * has another schema version. Results are served from an in-memory cache; see
     * invalidateFieldStats(). A null collator selects simple collation.
     */
    std::shared_ptr<const ce::SingleFieldStats> getSingleFieldStats(
        OperationContext* opCtx,
        const DatabaseName& dbName,
        const UUID& collectionUuid,
        std::string_view fieldPath,
        const CollatorInterface* collator = nullptr);

    /**
     * Returns the persisted statistics for the combination of 'fieldPaths' (at least two) of the
     * collection identified by 'collectionUuid', or nullptr if none are persisted, or the persisted
     * document is malformed or has another schema version. The order of 'fieldPaths' does not
     * matter. Results are served from an in-memory cache; see invalidateFieldStats().
     * A null collator selects simple collation.
     */
    std::shared_ptr<const ce::CompoundFieldStats> getCompoundFieldStats(
        OperationContext* opCtx,
        const DatabaseName& dbName,
        const UUID& collectionUuid,
        std::span<const std::string_view> fieldPaths,
        const CollatorInterface* collator);

    Status invalidatePath(const NamespaceString& nss, const std::string& path);

    /**
     * Drops all cached single and compound field statistics of the collection. Must be called
     * after the persisted field-stats documents of the collection change.
     */
    void invalidateFieldStats(const UUID& collectionUuid);

private:
    /**
     * The executor is used by the cache.
     */
    std::shared_ptr<ThreadPool> _executor;
    StatsCache _statsCache;
    FieldStatsCache<ce::SingleFieldStats> _singleFieldStatsCache;
    FieldStatsCache<ce::CompoundFieldStats> _compoundFieldStatsCache;
};

}  // namespace mongo::stats
