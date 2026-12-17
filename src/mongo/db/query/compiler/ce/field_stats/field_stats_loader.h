// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status_with.h"
#include "mongo/db/database_name.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/collation/collator_interface.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats_gen.h"
#include "mongo/util/uuid.h"

#include <string>
#include <vector>


namespace mongo::ce {

/**
 * Loads the persisted statistics for one combination of field paths and a collation from
 * <dbName>.system.stats.fieldStats.
 *
 * The lookup is a point _id query (see makeFieldStatsId()) with no projection, which keeps it
 * express-eligible. Returns NoSuchKey when no statistics are persisted for the key. A document
 * that does not match the SingleFieldStatsDoc or CompoundFieldStatsDoc schema yields an error
 * status rather than an exception: malformed statistics must degrade to "no statistics", never
 * fail the caller's operation.
 */
StatusWith<SingleFieldStatsDoc> loadSingleFieldStats(OperationContext* opCtx,
                                                     const DatabaseName& dbName,
                                                     const UUID& collectionUuid,
                                                     std::string fieldPath,
                                                     const CollatorInterface* collator);

/**
 * Load persistent compound field statistics.
 */
StatusWith<CompoundFieldStatsDoc> loadCompoundFieldStats(OperationContext* opCtx,
                                                         const DatabaseName& dbName,
                                                         const UUID& collectionUuid,
                                                         std::vector<std::string> fieldPaths,
                                                         const CollatorInterface* collator);

/**
 * Returns the raw field stats docs for the collection `sourceNss`.
 */
StatusWith<std::vector<BSONObj>> loadRawFieldStatsDocs(OperationContext* opCtx,
                                                       const NamespaceString& sourceNss);
}  // namespace mongo::ce
