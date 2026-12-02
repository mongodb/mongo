// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/field_stats/field_stats_loader.h"

#include "mongo/db/dbdirectclient.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/util/str.h"

#include <utility>

namespace mongo::ce {
StatusWith<SingleFieldStatsDoc> loadSingleFieldStats(OperationContext* opCtx,
                                                     const DatabaseName& dbName,
                                                     const UUID& collectionUuid,
                                                     std::string fieldPath,
                                                     const CollatorInterface* collator) {
    const NamespaceString nss =
        NamespaceStringUtil::deserialize(dbName, NamespaceString::kStatsFieldStatsCollectionName);
    const std::string docId = makeFieldStatsId(collectionUuid, {fieldPath}, collator);

    // The _id identifies the schema version, collection UUID, field paths, and collation.
    try {
        DBDirectClient client(opCtx);
        BSONObj doc = client.findOne(nss, BSON("_id" << docId));
        if (doc.isEmpty()) {
            return Status(ErrorCodes::NoSuchKey,
                          str::stream()
                              << "no persisted field statistics with id '" << docId << "'");
        }
        return SingleFieldStatsDoc::parseOwned(std::move(doc),
                                               IDLParserContext("SingleFieldStatsDoc"));
    } catch (const DBException& ex) {
        return ex.toStatus().withContext(
            str::stream() << "failed to load field statistics with id '" << docId << "'");
    }
}

/**
 * Load persistent compound field statistics.
 */
StatusWith<CompoundFieldStatsDoc> loadCompoundFieldStats(OperationContext* opCtx,
                                                         const DatabaseName& dbName,
                                                         const UUID& collectionUuid,
                                                         std::vector<std::string> fieldPaths,
                                                         const CollatorInterface* collator) {
    const NamespaceString nss =
        NamespaceStringUtil::deserialize(dbName, NamespaceString::kStatsFieldStatsCollectionName);
    const std::string docId = makeFieldStatsId(collectionUuid, std::move(fieldPaths), collator);

    // The _id identifies the schema version, collection UUID, field paths, and collation.
    try {
        DBDirectClient client(opCtx);
        BSONObj doc = client.findOne(nss, BSON("_id" << docId));
        if (doc.isEmpty()) {
            return Status(ErrorCodes::NoSuchKey,
                          str::stream()
                              << "no persisted field statistics with id '" << docId << "'");
        }
        return CompoundFieldStatsDoc::parseOwned(std::move(doc),
                                                 IDLParserContext("CompoundFieldStatsDoc"));
    } catch (const DBException& ex) {
        return ex.toStatus().withContext(
            str::stream() << "failed to load field statistics with id '" << docId << "'");
    }
}

}  // namespace mongo::ce
