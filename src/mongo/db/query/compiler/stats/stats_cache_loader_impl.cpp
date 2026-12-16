// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/stats/stats_cache_loader_impl.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/client/dbclient_cursor.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats_loader.h"
#include "mongo/db/query/compiler/stats/ce_histogram.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo::stats {
namespace {

TypeCounts toTypeCounts(const std::vector<ce::TypeFrequency>& frequencies) {
    TypeCounts out;
    for (const auto& frequency : frequencies) {
        out.emplace(deserialize(std::string{frequency.getTypeName()}), frequency.getCount());
    }
    return out;
}

/**
 * Inverse of ce::makeHistogramStatistics(). The histogram is not re-validated: it was validated
 * before it was persisted.
 */
std::shared_ptr<const CEHistogram> makeCEHistogramFromStatistics(
    const ce::HistogramStatistics& histogramStats) {
    const auto& basic = histogramStats.getBasicStatistics();
    auto scalar = ScalarHistogram::make(histogramStats.getScalarHistogram());
    auto typeCounts = toTypeCounts(basic.getTypeCount());

    if (const auto& arrayStats = histogramStats.getArrayStatistics()) {
        return CEHistogram::make(std::move(scalar),
                                 std::move(typeCounts),
                                 ScalarHistogram::make(arrayStats->getUniqueHistogram()),
                                 ScalarHistogram::make(arrayStats->getMinHistogram()),
                                 ScalarHistogram::make(arrayStats->getMaxHistogram()),
                                 basic.getDocumentCount(),
                                 basic.getEmptyArrayCount(),
                                 basic.getTrueCount(),
                                 basic.getFalseCount(),
                                 basic.getNanCount(),
                                 /*validate*/ false);
    }
    return CEHistogram::make(std::move(scalar),
                             std::move(typeCounts),
                             basic.getDocumentCount(),
                             basic.getTrueCount(),
                             basic.getFalseCount(),
                             basic.getNanCount(),
                             /*validate*/ false);
}

}  // namespace

SemiFuture<StatsCacheVal> StatsCacheLoaderImpl::getStats(OperationContext* opCtx,
                                                         const StatsPathString& statsPath) {
    const auto& [nss, path] = statsPath;

    // Histograms are persisted in the single-field statistics document of the path, which is keyed
    // by collection UUID and default collation.
    const auto coll = acquireCollectionMaybeLockFree(
        opCtx,
        CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kRead));
    uassert(ErrorCodes::NamespaceNotFound,
            str::stream() << "Collection " << nss.toStringForErrorMsg() << " does not exist",
            coll.exists());
    const UUID collUuid = coll.uuid();

    auto doc = ce::loadSingleFieldStats(
        opCtx, nss.dbName(), collUuid, path, coll.getCollectionPtr()->getDefaultCollator());
    if (doc.getStatus().code() == ErrorCodes::NoSuchKey ||
        (doc.isOK() && !doc.getValue().getHistogram())) {
        uasserted(ErrorCodes::NamespaceNotFound,
                  str::stream() << "Stats does not exist for " << nss.toStringForErrorMsg()
                                << ",  path " << path);
    }
    uassertStatusOK(doc.getStatus());

    StatsCacheVal statsPtr = makeCEHistogramFromStatistics(*doc.getValue().getHistogram());
    return makeReadyFutureWith([statsPtr] { return statsPtr; }).semi();
}

namespace {

/**
 * Converts the persisted field-stats document 'swDoc' of 'paths' into statistics with 'convert'.
 * Returns an error if there is no document, its schema version is not the current one, or the
 * conversion fails.
 */
template <typename Stats, typename Doc, typename Convert>
StatusWith<std::shared_ptr<const Stats>> convertFieldStatsDoc(StatusWith<Doc> swDoc,
                                                              const std::vector<std::string>& paths,
                                                              Convert convert) {
    if (!swDoc.isOK()) {
        LOGV2_DEBUG(13817404,
                    5,
                    "Found no usable persisted field statistics",
                    "paths"_attr = paths,
                    "reason"_attr = swDoc.getStatus());
        return swDoc.getStatus();
    }
    // The _id lookup encodes the identity, but the top-level schema version comes from storage
    // all the same; ignore a document whose version disagrees.
    if (swDoc.getValue().getSchemaVersion() != ce::kFieldStatsSchemaVersion) {
        LOGV2_DEBUG(13817407,
                    5,
                    "Ignoring persisted field statistics with inconsistent schema version",
                    "paths"_attr = paths,
                    "schemaVersion"_attr = swDoc.getValue().getSchemaVersion());
        return Status(ErrorCodes::BadValue,
                      str::stream() << "Persisted field statistics have schema version "
                                    << swDoc.getValue().getSchemaVersion() << ", expected "
                                    << ce::kFieldStatsSchemaVersion);
    }
    StatusWith<Stats> swStats = convert(swDoc.getValue());
    if (!swStats.isOK()) {
        LOGV2_DEBUG(13817405,
                    5,
                    "Ignoring unusable persisted field statistics",
                    "paths"_attr = paths,
                    "reason"_attr = swStats.getStatus());
        return swStats.getStatus();
    }
    return std::make_shared<const Stats>(std::move(swStats.getValue()));
}

}  // namespace

StatusWith<std::shared_ptr<const ce::SingleFieldStats>> StatsCacheLoaderImpl::getSingleFieldStats(
    OperationContext* opCtx,
    const DatabaseName& dbName,
    const UUID& collectionUuid,
    const std::string& fieldPath,
    const CollatorInterface* collator) {
    return convertFieldStatsDoc<ce::SingleFieldStats>(
        ce::loadSingleFieldStats(opCtx, dbName, collectionUuid, fieldPath, collator),
        {fieldPath},
        [collator](const ce::SingleFieldStatsDoc& doc) {
            return ce::makeSingleFieldStatsFromDoc(doc, collator);
        });
}

StatusWith<std::shared_ptr<const ce::CompoundFieldStats>>
StatsCacheLoaderImpl::getCompoundFieldStats(OperationContext* opCtx,
                                            const DatabaseName& dbName,
                                            const UUID& collectionUuid,
                                            const std::vector<std::string>& fieldPaths,
                                            const CollatorInterface* collator) {
    return convertFieldStatsDoc<ce::CompoundFieldStats>(
        ce::loadCompoundFieldStats(opCtx, dbName, collectionUuid, fieldPaths, collator),
        fieldPaths,
        [numFields = fieldPaths.size()](const ce::CompoundFieldStatsDoc& doc) {
            return ce::makeCompoundFieldStatsFromDoc(doc, numFields);
        });
}

}  // namespace mongo::stats
