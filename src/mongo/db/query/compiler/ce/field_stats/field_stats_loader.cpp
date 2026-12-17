// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/field_stats/field_stats_loader.h"

#include "mongo/db/dbdirectclient.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/util/str.h"

#include <utility>

namespace mongo::ce {
namespace {
std::pair<std::string, std::string> makeFieldStatsIdRange(const UUID& collectionUuid) {
    // common prefix for all ids
    std::string minId = fmt::format("{}|{}|", kFieldStatsSchemaVersion, collectionUuid.toString());
    std::string maxId = minId;
    // The maxId is set to the successor of the ID separator to include all
    // ids prefixed by '<ver>|<uuid>|
    // separator is '|', successor is '}'
    maxId.back() = '}';
    return {std::move(minId), std::move(maxId)};
}
}  // namespace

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

StatusWith<std::vector<BSONObj>> loadRawFieldStatsDocs(OperationContext* opCtx,
                                                       const NamespaceString& sourceNss) {
    std::vector<BSONObj> docs;
    try {
        const auto statsNss = NamespaceStringUtil::deserialize(
            sourceNss.dbName(), NamespaceString::kStatsFieldStatsCollectionName);

        const UUID sourceUuid = [&] {
            const auto sourceColl = acquireCollectionMaybeLockFree(
                opCtx,
                CollectionAcquisitionRequest(sourceNss,
                                             PlacementConcern::kPretendUnsharded,
                                             repl::ReadConcernArgs::get(opCtx),
                                             AcquisitionPrerequisites::kRead));

            // catch block will turn uassert into Stats return
            uassert(ErrorCodes::NamespaceNotFound,
                    str::stream() << "Collection " << sourceNss.toStringForErrorMsg()
                                  << " not found",
                    sourceColl.exists());
            return sourceColl.uuid();
        }();
        const auto [minId, maxId] = makeFieldStatsIdRange(sourceUuid);

        FindCommandRequest request{statsNss};
        request.setFilter(BSON("_id" << BSON("$gte" << minId << "$lt" << maxId)));

        DBDirectClient client(opCtx);
        client.find(std::move(request),
                    [&](const BSONObj& doc) { docs.push_back(doc.getOwned()); });
    } catch (const DBException& ex) {
        return ex.toStatus();
    }
    return docs;
}

}  // namespace mongo::ce
