// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bson_field.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/client/read_preference.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/global_catalog/ddl/sharding_catalog_manager.h"
#include "mongo/db/global_catalog/shard_key_pattern.h"
#include "mongo/db/global_catalog/sharding_catalog_client.h"
#include "mongo/db/global_catalog/type_chunk.h"
#include "mongo/db/global_catalog/type_collection.h"
#include "mongo/db/global_catalog/type_collection_common_types_gen.h"
#include "mongo/db/global_catalog/type_collection_gen.h"
#include "mongo/db/global_catalog/type_shard.h"
#include "mongo/db/global_catalog/type_tags.h"
#include "mongo/db/keypattern.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/repl/read_concern_level.h"
#include "mongo/db/s/balancer/balancer_policy.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/sharding_environment/client/shard.h"
#include "mongo/db/timeseries/timeseries_constants.h"
#include "mongo/db/topology/topology_change_helpers.h"
#include "mongo/db/write_concern_options.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/duration.h"
#include "mongo/util/str.h"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <boost/algorithm/string/join.hpp>
#include <boost/move/utility_core.hpp>
#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kSharding


namespace mongo {
namespace {

const ReadPreferenceSetting kConfigPrimarySelector(ReadPreference::PrimaryOnly);
const WriteConcernOptions kNoWaitWriteConcern(1, WriteConcernOptions::SyncMode::UNSET, Seconds(0));

/**
 * Checks if the given key range for the given namespace conflicts with an existing key range.
 * Note: range should have the full shard key.
 * Returns ErrorCodes::RangeOverlapConflict is an overlap is detected.
 */
Status checkForOverlappingZonedKeyRange(OperationContext* opCtx,
                                        Shard* configServer,
                                        const NamespaceString& nss,
                                        const ChunkRange& range,
                                        const std::string& zoneName,
                                        const KeyPattern& shardKeyPattern) {
    ZoneInfo zoneInfo;

    auto tagStatus =
        configServer->exhaustiveFindOnConfig(opCtx,
                                             kConfigPrimarySelector,
                                             repl::ReadConcernArgs::kLocal,
                                             TagsType::ConfigNS,
                                             BSON(TagsType::ns(NamespaceStringUtil::serialize(
                                                 nss, SerializationContext::stateDefault()))),
                                             BSONObj(),
                                             0);
    if (!tagStatus.isOK()) {
        return tagStatus.getStatus();
    }

    const auto& tagDocList = tagStatus.getValue().docs;
    for (const auto& tagDoc : tagDocList) {
        auto tagParseStatus = TagsType::fromBSON(tagDoc);
        if (!tagParseStatus.isOK()) {
            return tagParseStatus.getStatus();
        }

        // Always extend ranges to full shard key to be compatible with tags created before
        // the zone commands were implemented.
        const auto& parsedTagDoc = tagParseStatus.getValue();
        // Use makeUpperInclusive=true when zone max is all-MaxKey so that
        // wider-than-shard-key patterns pad trailing fields with MaxKey instead of MinKey.
        auto overlapStatus = zoneInfo.addRangeToZone(ZoneRange(
            shardKeyPattern.extendRangeBound(parsedTagDoc.getMinKey(), false),
            shardKeyPattern.extendRangeBound(parsedTagDoc.getMaxKey(),
                                             shardKeyPattern.isGlobalMax(parsedTagDoc.getMaxKey())),
            parsedTagDoc.getTag()));
        if (!overlapStatus.isOK()) {
            return overlapStatus;
        }
    }

    auto overlapStatus =
        zoneInfo.addRangeToZone(ZoneRange(range.getMin(), range.getMax(), zoneName));
    if (!overlapStatus.isOK()) {
        return overlapStatus;
    }

    return Status::OK();
}

/**
 * Returns whether config.tags has a document for the given namespace and range.
 */
bool zoneRangeExists(OperationContext* opCtx,
                     Shard* configServer,
                     const NamespaceString& nss,
                     const ChunkRange& range) {
    auto findResult =
        uassertStatusOK(configServer->exhaustiveFindOnConfig(
                            opCtx,
                            kConfigPrimarySelector,
                            repl::ReadConcernArgs::kLocal,
                            TagsType::ConfigNS,
                            BSON(TagsType::ns(NamespaceStringUtil::serialize(
                                     nss, SerializationContext::stateDefault()))
                                 << TagsType::min(range.getMin()) << TagsType::max(range.getMax())),
                            BSONObj(),
                            1))
            .docs;
    return !findResult.empty();
}

/**
 * Extends the given zone bounds to the full shard key.
 *
 * A bound that is not a field-name prefix of the shard key is a user error. Checking it here keeps
 * extendRangeBound() and isGlobalMax() from firing their internal masserts.
 */
ChunkRange extendZoneRangeBounds(const NamespaceString& nss,
                                 const KeyPattern& keyPattern,
                                 const BSONObj& min,
                                 const BSONObj& max) {
    const auto keyBSON = keyPattern.toBSON();

    uassert(ErrorCodes::ShardKeyNotFound,
            str::stream() << "min: " << min << " is not a prefix of the shard key " << keyBSON
                          << " of ns: " << nss.toStringForErrorMsg(),
            min.isFieldNamePrefixOf(keyBSON));
    uassert(ErrorCodes::ShardKeyNotFound,
            str::stream() << "max: " << max << " is not a prefix of the shard key " << keyBSON
                          << " of ns: " << nss.toStringForErrorMsg(),
            max.isFieldNamePrefixOf(keyBSON));

    // Use makeUpperInclusive=true when the max bound is all-MaxKey.
    return ChunkRange(keyPattern.extendRangeBound(min, false),
                      keyPattern.extendRangeBound(max, keyPattern.isGlobalMax(max)));
}

/**
 * Returns a new range based on the given range with the full shard key.
 * Returns:
 * - ErrorCodes::NamespaceNotSharded if nss is not sharded.
 * - ErrorCodes::ShardKeyNotFound if range is not compatible (for example, not a prefix of shard
 * key) with the shard key of nss.
 */
ChunkRange includeFullShardKey(OperationContext* opCtx,
                               Shard* configServer,
                               const NamespaceString& nss,
                               const ChunkRange& range,
                               KeyPattern* shardKeyPatternOut) {
    auto findCollResult =
        uassertStatusOK(
            configServer->exhaustiveFindOnConfig(
                opCtx,
                kConfigPrimarySelector,
                repl::ReadConcernArgs::kLocal,
                NamespaceString::kConfigsvrCollectionsNamespace,
                BSON(CollectionType::kNssFieldName
                     << NamespaceStringUtil::serialize(nss, SerializationContext::stateDefault())
                     << CollectionType::kUnsplittableFieldName << BSON("$ne" << true)),
                BSONObj(),
                1))
            .docs;
    uassert(ErrorCodes::NamespaceNotSharded,
            str::stream() << nss.toStringForErrorMsg() << " is not sharded",
            !findCollResult.empty());

    CollectionType coll(findCollResult.front());
    const auto& shardKeyPattern = coll.getKeyPattern();
    *shardKeyPatternOut = shardKeyPattern;

    return extendZoneRangeBounds(nss, shardKeyPattern, range.getMin(), range.getMax());
}

/**
 * Checks whether every hashed field in the given shard key pattern corresponds to a field of type
 * NumberLong, MinKey, or MaxKey in the provided chunk range. Returns ErrorCodes::InvalidOptions if
 * there exists a field violating this constraint.
 */
Status checkHashedShardKeyRange(const ChunkRange& range, const KeyPattern& shardKeyPattern) {
    BSONObjIterator rangeMin(range.getMin());
    BSONObjIterator rangeMax(range.getMax());
    BSONObjIterator shardKey(shardKeyPattern.toBSON());

    while (shardKey.more()) {
        auto shardKeyField = shardKey.next();
        auto rangeMinField = rangeMin.next();
        auto rangeMaxField = rangeMax.next();

        if (ShardKeyPattern::isHashedPatternEl(shardKeyField) &&
            (!ShardKeyPattern::isValidHashedValue(rangeMinField) ||
             !ShardKeyPattern::isValidHashedValue(rangeMaxField))) {
            return {ErrorCodes::InvalidOptions,
                    str::stream() << "there exists a field in the range " << range.getMin()
                                  << " -->> " << range.getMax()
                                  << " not of type NumberLong, MinKey, or MaxKey which corresponds "
                                     "to a hashed field in the shard key pattern "
                                  << shardKeyPattern};
        }
    }

    return Status::OK();
}

/**
 * Checks whether the time field of a time-series collection has the range MinKey -> MinKey.
 * Returns ErrorCodes::InvalidOptions if the time field range is of a different pattern.
 *
 * This is the only allowed range on time field, because time-series collections are bucketed and
 * sharded on the min time of the bucket, which means the bucket might contain time point outside
 * any designated time range.
 */
Status checkForTimeseriesTimeFieldKeyRange(const ChunkRange& range, std::string_view timeField) {
    const std::string controlTimeField =
        std::string{timeseries::kControlMinFieldNamePrefix} + std::string{timeField};
    const BSONElement minRangeControlTimeField = range.getMin().getField(controlTimeField);
    const BSONElement maxRangeControlTimeField = range.getMax().getField(controlTimeField);
    if ((minRangeControlTimeField && minRangeControlTimeField.type() != BSONType::minKey) ||
        (maxRangeControlTimeField && maxRangeControlTimeField.type() != BSONType::minKey)) {
        return {
            ErrorCodes::InvalidOptions,
            str::stream()
                << "time field cannot be specified in the zone range for time-series collections"};
    }
    return Status::OK();
}

BSONObj inferKeyPatternFromChunkRange(const ChunkRange& chunkRange) {
    const auto inferredShardKeyPatternMin = Helpers::inferKeyPattern(chunkRange.getMin());
    const auto inferredShardKeyPatternMax = Helpers::inferKeyPattern(chunkRange.getMax());
    uassert(ErrorCodes::ShardKeyNotFound,
            str::stream() << "the shard key of min " << chunkRange.getMin()
                          << " doesn't match with the shard key of max " << chunkRange.getMax(),
            inferredShardKeyPatternMin.woCompare(inferredShardKeyPatternMax) == 0);
    return inferredShardKeyPatternMin.getOwned();
}

}  // namespace

ChunkRange extendAndValidateZoneRange(const NamespaceString& nss,
                                      const KeyPattern& keyPattern,
                                      const BSONObj& min,
                                      const BSONObj& max) {
    const auto range = extendZoneRangeBounds(nss, keyPattern, min, max);
    uassertStatusOK(checkHashedShardKeyRange(range, keyPattern));
    return range;
}

Status ShardingCatalogManager::addShardToZone(OperationContext* opCtx,
                                              const std::string& shardName,
                                              const std::string& zoneName) {
    Lock::ExclusiveLock lk(opCtx, _kZoneOpLock);

    auto updateStatus = _localCatalogClient->updateConfigDocument(
        opCtx,
        NamespaceString::kConfigsvrShardsNamespace,
        BSON(ShardType::name(shardName)),
        BSON("$addToSet" << BSON(ShardType::tags() << zoneName)),
        false,
        kNoWaitWriteConcern);

    if (!updateStatus.isOK()) {
        return updateStatus.getStatus();
    }

    if (!updateStatus.getValue()) {
        return {ErrorCodes::ShardNotFound,
                str::stream() << "shard " << shardName << " does not exist"};
    }

    return Status::OK();
}

Status ShardingCatalogManager::removeShardFromZone(OperationContext* opCtx,
                                                   const std::string& shardName,
                                                   const std::string& zoneName) {
    Lock::ExclusiveLock lk(opCtx, _kZoneOpLock);

    const NamespaceString shardNS(NamespaceString::kConfigsvrShardsNamespace);

    //
    // Check whether the shard even exist in the first place.
    //

    auto findShardExistsStatus =
        _localConfigShard->exhaustiveFindOnConfig(opCtx,
                                                  kConfigPrimarySelector,
                                                  repl::ReadConcernArgs::kLocal,
                                                  shardNS,
                                                  BSON(ShardType::name() << shardName),
                                                  BSONObj(),
                                                  1);

    if (!findShardExistsStatus.isOK()) {
        return findShardExistsStatus.getStatus();
    }

    if (findShardExistsStatus.getValue().docs.size() == 0) {
        return {ErrorCodes::ShardNotFound,
                str::stream() << "shard " << shardName << " does not exist"};
    }

    //
    // Ensure the shard is not only shard that the zone belongs to. Otherwise, the zone must
    // not have any chunk ranges associated with it.
    //
    auto isRequiredByZone =
        _isShardRequiredByZoneStillInUse(opCtx, kConfigPrimarySelector, shardName, zoneName);

    if (!isRequiredByZone.isOK()) {
        return isRequiredByZone.getStatus();
    }

    if (isRequiredByZone.getValue()) {
        return {ErrorCodes::ZoneStillInUse,
                "cannot remove a shard from zone if a chunk range is associated with it"};
    }

    //
    // Perform update.
    //

    auto updateStatus = _localCatalogClient->updateConfigDocument(
        opCtx,
        NamespaceString::kConfigsvrShardsNamespace,
        BSON(ShardType::name(shardName)),
        BSON("$pull" << BSON(ShardType::tags() << zoneName)),
        false,
        kNoWaitWriteConcern);

    if (!updateStatus.isOK()) {
        return updateStatus.getStatus();
    }

    // The update did not match a document, another thread could have removed it.
    if (!updateStatus.getValue()) {
        return {ErrorCodes::ShardNotFound,
                str::stream() << "shard " << shardName << " no longer exist"};
    }

    return Status::OK();
}

void ShardingCatalogManager::checkZoneExists(OperationContext* opCtx, std::string zoneName) {
    BSONObjBuilder queryBuilder;
    queryBuilder.append(ShardType::tags(), zoneName);

    auto zoneCount = topology_change_helpers::runCountCommandOnConfig(
        opCtx, _localConfigShard, NamespaceString::kConfigsvrShardsNamespace, queryBuilder.obj());

    uassert(ErrorCodes::ZoneNotFound,
            str::stream() << "zone " << zoneName << " does not exist",
            zoneCount > 0);
}

void ShardingCatalogManager::assignKeyRangeToZone(OperationContext* opCtx,
                                                  const NamespaceString& nss,
                                                  const ChunkRange& givenRange,
                                                  const std::string& zoneName) {
    uassertStatusOK(ShardKeyPattern::checkShardKeyIsValidForMetadataStorage(givenRange.getMin()));
    uassertStatusOK(ShardKeyPattern::checkShardKeyIsValidForMetadataStorage(givenRange.getMax()));

    Lock::ExclusiveLock lk(opCtx, _kZoneOpLock);

    checkZoneExists(opCtx, zoneName);

    ChunkRange actualRange = givenRange;
    KeyPattern keyPattern;
    try {
        actualRange =
            includeFullShardKey(opCtx, _localConfigShard.get(), nss, givenRange, &keyPattern);
    } catch (const ExceptionFor<ErrorCodes::NamespaceNotSharded>&) {
        // range remains the same as 'givenRange'
        keyPattern = inferKeyPatternFromChunkRange(givenRange);
    }

    uassertStatusOK(checkHashedShardKeyRange(actualRange, keyPattern));
    uassertStatusOK(checkForOverlappingZonedKeyRange(
        opCtx, _localConfigShard.get(), nss, actualRange, zoneName, keyPattern));
    try {
        const auto& coll =
            _localCatalogClient->getCollection(opCtx, nss, repl::ReadConcernArgs::kLocal);
        const auto& isShardedTimeseries = coll.getTimeseriesFields() && !coll.getUnsplittable();
        if (isShardedTimeseries) {
            uassertStatusOK(checkForTimeseriesTimeFieldKeyRange(
                actualRange, coll.getTimeseriesFields()->getTimeField()));
        }
    } catch (const ExceptionFor<ErrorCodes::NamespaceNotFound>&) {
        // collection doesn't exist or not sharded, skip range check for time-series collection.
    }

    BSONObjBuilder updateBuilder;
    updateBuilder.append(TagsType::ns(),
                         NamespaceStringUtil::serialize(nss, SerializationContext::stateDefault()));
    updateBuilder.append(TagsType::min(), actualRange.getMin());
    updateBuilder.append(TagsType::max(), actualRange.getMax());
    updateBuilder.append(TagsType::tag(), zoneName);

    uassertStatusOK(_localCatalogClient->updateConfigDocument(
        opCtx,
        TagsType::ConfigNS,
        BSON(TagsType::ns(NamespaceStringUtil::serialize(nss, SerializationContext::stateDefault()))
             << TagsType::min(actualRange.getMin())),
        updateBuilder.obj(),
        true,
        kNoWaitWriteConcern));
}

void ShardingCatalogManager::removeKeyRangeFromZone(OperationContext* opCtx,
                                                    const NamespaceString& nss,
                                                    const ChunkRange& givenRange) {
    Lock::ExclusiveLock lk(opCtx, _kZoneOpLock);

    ChunkRange actualRange = givenRange;
    KeyPattern keyPattern;
    try {
        actualRange =
            includeFullShardKey(opCtx, _localConfigShard.get(), nss, givenRange, &keyPattern);
    } catch (const ExceptionFor<ErrorCodes::NamespaceNotSharded>&) {
        // range remains the same as 'givenRange'
        keyPattern = inferKeyPatternFromChunkRange(givenRange);
    }

    // An existing range stays removable even with bounds invalid for the shard key (SERVER-44865),
    // so bad tags can be cleaned up. Otherwise a request matching no range fails instead of
    // reporting success.
    const auto status = checkHashedShardKeyRange(actualRange, keyPattern);
    const auto invalidRangeRequested = !status.isOK();
    if (invalidRangeRequested &&
        !zoneRangeExists(opCtx, _localConfigShard.get(), nss, actualRange)) {
        uassertStatusOK(status);
    }

    BSONObjBuilder removeBuilder;
    removeBuilder.append(TagsType::ns(),
                         NamespaceStringUtil::serialize(nss, SerializationContext::stateDefault()));
    removeBuilder.append(TagsType::min(), actualRange.getMin());
    removeBuilder.append(TagsType::max(), actualRange.getMax());

    uassertStatusOK(_localCatalogClient->removeConfigDocuments(
        opCtx, TagsType::ConfigNS, removeBuilder.obj(), kNoWaitWriteConcern));
}

}  // namespace mongo
