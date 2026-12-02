// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status_with.h"
#include "mongo/db/database_name.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/collation/collator_interface.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats.h"
#include "mongo/db/query/compiler/stats/ce_histogram.h"
#include "mongo/util/future.h"
#include "mongo/util/modules.h"
#include "mongo/util/uuid.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>


namespace mongo::stats {
using namespace std::literals::string_view_literals;
using StatsPathString = std::pair<NamespaceString, std::string>;
using StatsCacheVal = std::shared_ptr<const CEHistogram>;

class StatsCacheLoader {
public:
    /**
     * Non-blocking call, which returns CollectionStatistics from the the persistent metadata store.
     *
     * If for some reason the asynchronous fetch operation cannot be dispatched (for example on
     * shutdown), throws a DBException.
     */
    virtual SemiFuture<StatsCacheVal> getStats(OperationContext* opCtx,
                                               const StatsPathString& statsPath) = 0;

    /**
     * Blocking calls, which load the persisted field statistics of one field path, or of a
     * combination of field paths, for the given collection UUID and collation. They return a
     * non-OK status when there are no usable statistics. The default implementations never find
     * any statistics.
     */
    virtual StatusWith<std::shared_ptr<const ce::SingleFieldStats>> getSingleFieldStats(
        OperationContext* opCtx,
        const DatabaseName& dbName,
        const UUID& collectionUuid,
        const std::string& fieldPath,
        const CollatorInterface* collator) {
        return Status(ErrorCodes::NoSuchKey, "field statistics are not supported by this loader");
    }

    virtual StatusWith<std::shared_ptr<const ce::CompoundFieldStats>> getCompoundFieldStats(
        OperationContext* opCtx,
        const DatabaseName& dbName,
        const UUID& collectionUuid,
        const std::vector<std::string>& fieldPaths,
        const CollatorInterface* collator) {
        return Status(ErrorCodes::NoSuchKey, "field statistics are not supported by this loader");
    }

    virtual void setStatsReturnValueForTest(StatusWith<StatsCacheVal> swStats) {};

    virtual ~StatsCacheLoader() {}
};

}  // namespace mongo::stats
