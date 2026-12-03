// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/s/resharding/resharding_util.h"

#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/simple_bsonobj_comparator.h"
#include "mongo/db/admission/execution_control/execution_admission_context.h"
#include "mongo/db/client.h"
#include "mongo/db/commands/feature_compatibility_version.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/feature_flag.h"
#include "mongo/db/global_catalog/chunk_manager.h"
#include "mongo/db/global_catalog/ddl/shard_key_index_util.h"
#include "mongo/db/global_catalog/ddl/sharding_catalog_manager.h"
#include "mongo/db/global_catalog/shard_key_pattern.h"
#include "mongo/db/global_catalog/sharding_catalog_client.h"
#include "mongo/db/global_catalog/type_chunk.h"
#include "mongo/db/global_catalog/type_tags.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/op_observer/op_observer.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/pipeline/aggregate_command_gen.h"
#include "mongo/db/pipeline/document_source_add_fields.h"
#include "mongo/db/pipeline/document_source_find_and_modify_image_lookup.h"
#include "mongo/db/pipeline/document_source_match.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/repl/oplog_entry_gen.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/wait_for_majority_service.h"
#include "mongo/db/router_role/routing_cache/catalog_cache.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/s/resharding/document_source_resharding_add_resume_id.h"
#include "mongo/db/s/resharding/document_source_resharding_iterate_transaction.h"
#include "mongo/db/s/resharding/resharding_noop_o2_field_gen.h"
#include "mongo/db/s/resharding/resharding_runtime_server_parameters_gen.h"
#include "mongo/db/s/resharding/resharding_startup_server_parameters_gen.h"
#include "mongo/db/s/resharding/resharding_tunables.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/sharding_environment/grid.h"
#include "mongo/db/sharding_environment/sharding_feature_flags_gen.h"
#include "mongo/db/stats/internal_operation.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/db/topology/shard_registry.h"
#include "mongo/otel/telemetry_context_holder.h"
#include "mongo/otel/traces/telemetry_context_serialization.h"
#include "mongo/s/query/planner/cluster_aggregate.h"
#include "mongo/s/resharding/common_types_gen.h"
#include "mongo/s/resharding/resharding_feature_flag_gen.h"
#include "mongo/stdx/unordered_set.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/future_util.h"
#include "mongo/util/str.h"

#include <algorithm>
#include <cmath>
#include <string_view>
#include <utility>

#include <absl/container/node_hash_map.h>
#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>
#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kResharding

MONGO_FAIL_POINT_DEFINE(reshardingDonorReadPreferenceOverride);

namespace mongo {
namespace resharding {
using namespace std::literals::string_view_literals;

namespace {

// Runs a $collStats aggregation to get the total estimated collection size across all shards that
// own chunks. Returns boost::none if the aggregation fails.
boost::optional<long long> estimateCollectionSizeBytes(OperationContext* opCtx,
                                                       const NamespaceString& nss) {
    std::vector<BSONObj> pipeline = {
        BSON("$collStats" << BSON("storageStats" << BSONObj())),
        BSON("$group" << BSON("_id" << BSONNULL << "totalSize"
                                    << BSON("$sum" << "$storageStats.size")))};
    AggregateCommandRequest aggRequest(nss, pipeline);

    // The caller holds the FCV region while this runs, so the aggregation must be bounded. See
    // SERVER-133988.
    const auto deadline = opCtx->fastClockSource().now() +
        Milliseconds{gReshardingCollectionSizeEstimationTimeoutMS.load()};
    BSONObjBuilder resultBuilder;
    try {
        opCtx->runWithDeadline(deadline, ErrorCodes::MaxTimeMSExpired, [&] {
            uassertStatusOK(ClusterAggregate::runAggregate(opCtx,
                                                           ClusterAggregate::Namespaces{nss, nss},
                                                           aggRequest,
                                                           PrivilegeVector(),
                                                           boost::none,
                                                           &resultBuilder));
        });
        BSONObj result = resultBuilder.obj();
        auto resultArr = result["cursor"]["firstBatch"].Array();
        if (resultArr.empty()) {
            return boost::none;
        }
        return resultArr[0]["totalSize"].safeNumberLong();
    } catch (const DBException& ex) {
        LOGV2_WARNING(12752703,
                      "Failed to estimate collection size for resharding validation",
                      "nss"_attr = nss,
                      "error"_attr = ex.toStatus());
        return boost::none;
    }
}

/**
 * Given a constant rate of time per unit of work:
 *    totalTime / totalWork == elapsedTime / elapsedWork
 * Solve for remaining time.
 *    remainingTime := totalTime - elapsedTime
 *                  == (totalWork * (elapsedTime / elapsedWork)) - elapsedTime
 *                  == elapsedTime * (totalWork / elapsedWork - 1)
 */
Milliseconds estimateRemainingTime(Milliseconds elapsedTime, double elapsedWork, double totalWork) {
    elapsedWork = std::min(elapsedWork, totalWork);
    double remainingMsec = 1.0 * elapsedTime.count() * (totalWork / elapsedWork - 1);
    return Milliseconds(Milliseconds::rep(std::round(remainingMsec)));
}
}  // namespace

BSONObj serializeAndTruncateReshardingErrorIfNeeded(Status originalError) {
    BSONObjBuilder originalBob;
    originalError.serializeErrorToBSON(&originalBob);
    auto originalObj = originalBob.obj();

    if (originalObj.objsize() <= kReshardErrorMaxBytes ||
        originalError.code() == ErrorCodes::ReshardCollectionTruncatedError) {
        // The provided originalError either meets the size constraints or has already been
        // truncated (and is just slightly larger than 2000 bytes to avoid complicating the
        // truncation math).
        return originalObj;
    }

    // ReshardCollectionAborted has special internal handling. It should always have a short, fixed
    // error message so it never exceeds the size limit and requires truncation and error code
    // substitution.
    invariant(originalError.code() != ErrorCodes::ReshardCollectionAborted);

    auto originalErrorStr = originalError.toString();
    auto truncatedErrorStr =
        str::UTF8SafeTruncation(std::string_view(originalErrorStr), kReshardErrorMaxBytes);
    Status truncatedError{ErrorCodes::ReshardCollectionTruncatedError, truncatedErrorStr};
    BSONObjBuilder truncatedBob;
    truncatedError.serializeErrorToBSON(&truncatedBob);
    return truncatedBob.obj();
}

DonorShardEntry makeDonorShard(ShardId shardId,
                               DonorStateEnum donorState,
                               boost::optional<Timestamp> minFetchTimestamp,
                               boost::optional<Status> abortReason) {
    DonorShardContext donorCtx;
    donorCtx.setState(donorState);
    emplaceMinFetchTimestampIfExists(donorCtx, minFetchTimestamp);
    emplaceTruncatedAbortReasonIfExists(donorCtx, abortReason);

    return DonorShardEntry{std::move(shardId), std::move(donorCtx)};
}

RecipientShardEntry makeRecipientShard(ShardId shardId,
                                       RecipientStateEnum recipientState,
                                       boost::optional<Status> abortReason) {
    RecipientShardContext recipientCtx;
    recipientCtx.setState(recipientState);
    emplaceTruncatedAbortReasonIfExists(recipientCtx, abortReason);

    return RecipientShardEntry{std::move(shardId), std::move(recipientCtx)};
}

NamespaceString constructTemporaryReshardingNss(const NamespaceString& nss,
                                                const UUID& sourceUuid) {
    const auto tempCollPrefix = NamespaceString::kTemporaryReshardingCollectionPrefix;
    const auto sourceUuidString = sourceUuid.toString();

    // The db, the prefix, the UUID and two dots: between the db and the collection name, and
    // between the source name and the UUID. The prefix already ends with its own dot.
    const size_t fixedLen =
        nss.db_forSharding().size() + tempCollPrefix.size() + sourceUuidString.size() + 2;

    std::string collName;
    if (fixedLen >= NamespaceString::MaxUserNsShardedCollectionLen) {
        collName = fmt::format("{}{}", tempCollPrefix, sourceUuidString);
    } else {
        // The source name is truncated to whatever the sharded collection limit allows.
        const auto sourceName = str::UTF8SafeTruncation(
            nss.coll(), NamespaceString::MaxUserNsShardedCollectionLen - fixedLen);
        collName = fmt::format("{}{}.{}", tempCollPrefix, sourceName, sourceUuidString);
    }

    return NamespaceStringUtil::deserialize(
        boost::none, nss.db_forSharding(), collName, SerializationContext::stateDefault());
}

NamespaceString constructLegacyTemporaryReshardingNss(const NamespaceString& nss,
                                                      const UUID& sourceUuid) {
    auto tempCollPrefix = nss.isTimeseriesBucketsCollection()
        ? NamespaceString::kTemporaryTimeseriesReshardingCollectionPrefix
        : NamespaceString::kTemporaryReshardingCollectionPrefix;
    return NamespaceStringUtil::deserialize(
        boost::none,
        nss.db_forSharding(),
        fmt::format("{}{}", tempCollPrefix, sourceUuid.toString()),
        SerializationContext::stateDefault());
}

void checkForHolesAndOverlapsInChunks(std::vector<ReshardedChunk>& chunks,
                                      const KeyPattern& keyPattern) {
    std::sort(chunks.begin(), chunks.end(), [](const ReshardedChunk& a, const ReshardedChunk& b) {
        return SimpleBSONObjComparator::kInstance.evaluate(a.getMin() < b.getMin());
    });
    // Check for global minKey and maxKey
    uassert(ErrorCodes::BadValue,
            "Chunk range must start at global min for new shard key",
            SimpleBSONObjComparator::kInstance.evaluate(chunks.front().getMin() ==
                                                        keyPattern.globalMin()));
    uassert(ErrorCodes::BadValue,
            "Chunk range must end at global max for new shard key",
            SimpleBSONObjComparator::kInstance.evaluate(chunks.back().getMax() ==
                                                        keyPattern.globalMax()));

    boost::optional<BSONObj> prevMax = boost::none;
    for (const auto& chunk : chunks) {
        if (prevMax) {
            uassert(ErrorCodes::BadValue,
                    "Chunk ranges must be contiguous",
                    SimpleBSONObjComparator::kInstance.evaluate(prevMax.value() == chunk.getMin()));
        }
        prevMax = boost::optional<BSONObj>(chunk.getMax());
    }
}

void validateReshardedChunks(const std::vector<ReshardedChunk>& chunks,
                             OperationContext* opCtx,
                             const KeyPattern& keyPattern) {
    std::vector<ReshardedChunk> validChunks;
    for (const auto& chunk : chunks) {
        uassertStatusOK(
            Grid::get(opCtx)->shardRegistry()->getShard(opCtx, chunk.getRecipientShardId()));
        validChunks.push_back(chunk);
    }
    checkForHolesAndOverlapsInChunks(validChunks, keyPattern);
}

Timestamp getHighestMinFetchTimestamp(const std::vector<DonorShardEntry>& donorShards) {
    invariant(!donorShards.empty());

    auto maxMinFetchTimestamp = Timestamp::min();
    for (auto& donor : donorShards) {
        auto donorFetchTimestamp = donor.getMutableState().getMinFetchTimestamp();
        uassert(4957300,
                fmt::format("All donors must have a minFetchTimestamp, but donor {} does not.",
                            std::string_view{donor.getId()}),
                donorFetchTimestamp.has_value());
        if (maxMinFetchTimestamp < donorFetchTimestamp.value()) {
            maxMinFetchTimestamp = donorFetchTimestamp.value();
        }
    }
    return maxMinFetchTimestamp;
}

void checkForOverlappingZones(std::vector<ReshardingZoneType>& zones) {
    std::sort(
        zones.begin(), zones.end(), [](const ReshardingZoneType& a, const ReshardingZoneType& b) {
            return SimpleBSONObjComparator::kInstance.evaluate(a.getMin() < b.getMin());
        });

    boost::optional<BSONObj> prevMax = boost::none;
    for (const auto& zone : zones) {
        if (prevMax) {
            uassert(ErrorCodes::BadValue,
                    "Zone ranges must not overlap",
                    SimpleBSONObjComparator::kInstance.evaluate(prevMax.value() <= zone.getMin()));
        }
        prevMax = boost::optional<BSONObj>(zone.getMax());
    }
}

std::vector<ReshardingZoneType> getZonesFromExistingCollection(OperationContext* opCtx,
                                                               const NamespaceString& sourceNss) {
    std::vector<ReshardingZoneType> zones;
    const auto collectionZones = uassertStatusOK(
        ShardingCatalogManager::get(opCtx)->localCatalogClient()->getTagsForCollection(opCtx,
                                                                                       sourceNss));

    for (const auto& zone : collectionZones) {
        ReshardingZoneType newZone(zone.getTag(), zone.getMinKey(), zone.getMaxKey());
        zones.push_back(newZone);
    }
    return zones;
}

bool sourceCollectionHasZones(OperationContext* opCtx, const NamespaceString& sourceNss) {
    const auto tags = uassertStatusOK(
        ShardingCatalogManager::get(opCtx)->localCatalogClient()->getTagsForCollection(
            opCtx, sourceNss, 1));
    return !tags.empty();
}

std::vector<ReshardingZoneType> selectZonesForParticipantShardsAndChunks(
    OperationContext* opCtx,
    const boost::optional<ReshardingProvenanceEnum>& provenance,
    const boost::optional<std::vector<ReshardingZoneType>>& requestedZones,
    bool forceRedistribution,
    const NamespaceString& sourceNss) {
    std::vector<ReshardingZoneType> zones;
    if (isUnshardCollection(provenance)) {
        // Since the resulting collection of an unshardCollection operation cannot have zones, we
        // do not need to account for existing zones in the original collection. Existing zones
        // from the original collection will be deleted after the unsharding operation commits.
        uassert(ErrorCodes::InvalidOptions,
                "Cannot specify zones when unsharding a collection.",
                !requestedZones);
    } else if (requestedZones) {
        zones = *requestedZones;

        ShardingCatalogManager& shardingCatalogManager = *ShardingCatalogManager::get(opCtx);

        // This is a best effort check that all of the zones exist. It does not provide any
        // guarantee that the zones will remain stable during the resharding operation.
        for (const auto& zone : zones) {
            shardingCatalogManager.checkZoneExists(opCtx, std::string(zone.getZone()));
        }
    } else if (forceRedistribution) {
        // If zones are not provided by the user for same-key resharding, we should use the
        // existing zones for this resharding operation.
        zones = getZonesFromExistingCollection(opCtx, sourceNss);
    }
    return zones;
}

std::unique_ptr<Pipeline> createOplogFetchingPipelineForResharding(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    const ReshardingDonorOplogId& startAfter,
    UUID collUUID,
    const ShardId& recipientShard) {
    using Doc = Document;
    using Arr = std::vector<Value>;
    using V = Value;
    const Value EXISTS = V{Doc{{"$exists", true}}};
    const Value DNE = V{Doc{{"$exists", false}}};

    DocumentSourceContainer stages;
    // The node receiving the query verifies continuity of oplog entries (i.e: that the recipient
    // hasn't fallen off the oplog). This stage provides the input timestamp that the donor uses for
    // verification.
    stages.emplace_back(DocumentSourceMatch::create(
        Doc{{"ts", Doc{{"$gte", startAfter.getTs()}}}}.toBson(), expCtx));

    stages.emplace_back(DocumentSourceMatch::create(
        Doc{{"$or",
             // Only capture CRUD operations relevant for the `destinedRecipient`.
             Arr{V{Doc{{"op", Doc{{"$in", Arr{V{"i"sv}, V{"u"sv}, V{"d"sv}, V{"n"sv}}}}},
                       {"ui", collUUID},
                       {"destinedRecipient", recipientShard.toString()}}},
                 // Capture all commands. One cannot determine if a command is relevant to the
                 // `destinedRecipient` until after oplog chaining via `prevOpTime` is resolved.
                 V{Doc{{"op", "c"sv},
                       {"o.applyOps", EXISTS},
                       {"o.partialTxn", DNE},
                       {"o.prepare", DNE}}},
                 V{Doc{{"op", "c"sv}, {"o.commitTransaction", EXISTS}}},
                 V{Doc{{"op", "c"sv}, {"o.abortTransaction", EXISTS}}},
                 V{Doc{{"op", "c"sv}, {"ui", collUUID}}}}}}
            .toBson(),
        expCtx));

    // Emits transaction entries chronologically.
    stages.emplace_back(DocumentSourceReshardingIterateTransaction::create(
        expCtx, /*includeCommitTransactionTimestamp=*/true));

    // Converts oplog entries with kNeedsRetryImageFieldName into the old style pair of
    // update/delete oplog and pre/post image no-op oplog.
    stages.emplace_back(DocumentSourceFindAndModifyImageLookup::create(
        expCtx, /*includeCommitTransactionTimestamp=*/true));

    // Adds _id to all events in the stream.
    stages.emplace_back(DocumentSourceReshardingAddResumeId::create(expCtx));

    // Filter out applyOps entries which do not contain any relevant operations.
    stages.emplace_back(DocumentSourceMatch::create(
        Doc{{"$or",
             Arr{V{Doc{{"op", Doc{{"$ne", "c"sv}}}}},
                 V{Doc{{"op", "c"sv}, {"o.applyOps", DNE}}},
                 V{Doc{{"op", "c"sv},
                       {"o.applyOps",
                        Doc{{"$elemMatch",
                             Doc{{"destinedRecipient", recipientShard.toString()},
                                 {"ui", collUUID}}}}}}}}}}
            .toBson(),
        expCtx));

    // Now that the chained oplog entries are adjacent with an annotated `ReshardingDonorOplogId`,
    // the pipeline can prune anything earlier than the resume time.
    stages.emplace_back(DocumentSourceMatch::create(
        Doc{{"_id", Doc{{"$gt", startAfter.toBSON()}}}}.toBson(), expCtx));

    // Filter out anything inside of an `applyOps` specifically destined for another shard. This
    // ensures zone restrictions are obeyed. Data will never be sent to a shard that it isn't meant
    // to end up on.
    // Switched away from init lists because of MSVC bug found in SERVER-116297:
    // https://developercommunity.visualstudio.com/t/MSVC-1444-v143-extreme-compiler-memor/11028472
    stages.emplace_back(DocumentSourceAddFields::create(
        BSON("o.applyOps" << BSON(
                 "$cond" << BSON(
                     "if" << BSON("$eq" << BSON_ARRAY("$op" << "c")) << "then"
                          << BSON("$filter" << BSON(
                                      "input"
                                      << "$o.applyOps"
                                      << "cond"
                                      << BSON("$and" << BSON_ARRAY(
                                                  BSON("$eq" << BSON_ARRAY("$$this.ui" << collUUID))
                                                  << BSON("$eq" << BSON_ARRAY(
                                                              "$$this.destinedRecipient"
                                                              << recipientShard.toString()))))))
                          << "else" << "$o.applyOps"))),
        expCtx));

    return Pipeline::create(std::move(stages), expCtx);
}

bool isProgressMarkOplogAfterOplogApplicationStarted(const repl::OplogEntry& oplog) {
    if (oplog.getOpType() != repl::OpTypeEnum::kNoop) {
        return false;
    }

    auto o2Field = oplog.getObject2();
    if (!o2Field) {
        return false;
    }

    if (o2Field->getField(ReshardProgressMarkO2Field::kTypeFieldName).valueStringDataSafe() !=
        kReshardProgressMarkOpLogType) {
        return false;
    }
    return o2Field
        ->getField(ReshardProgressMarkO2Field::kCreatedAfterOplogApplicationStartedFieldName)
        .booleanSafe();
}

bool isFinalOplog(const repl::OplogEntry& oplog) {
    if (oplog.getOpType() != repl::OpTypeEnum::kNoop) {
        return false;
    }

    auto o2Field = oplog.getObject2();
    if (!o2Field) {
        return false;
    }

    return o2Field->getField("type").valueStringDataSafe() == kReshardFinalOpLogType;
}

bool isFinalOplog(const repl::OplogEntry& oplog, UUID reshardingUUID) {
    if (!isFinalOplog(oplog)) {
        return false;
    }

    return uassertStatusOK(UUID::parse(oplog.getObject2()->getField("reshardingUUID"))) ==
        reshardingUUID;
}

NamespaceString getLocalOplogBufferNamespace(UUID existingUUID, ShardId donorShardId) {
    return NamespaceString::makeReshardingLocalOplogBufferNSS(existingUUID,
                                                              donorShardId.toString());
}

NamespaceString getLocalConflictStashNamespace(UUID existingUUID, ShardId donorShardId) {
    return NamespaceString::makeReshardingLocalConflictStashNSS(existingUUID,
                                                                donorShardId.toString());
}

ReadPreferenceSetting getDonorReadPreference(ReadPreferenceSetting defaultReadPref) {
    if (auto fp = reshardingDonorReadPreferenceOverride.scoped(); fp.isActive()) {
        return uassertStatusOK(ReadPreferenceSetting::fromInnerBSON(fp.getData()));
    }

    return defaultReadPref;
}

void doNoopWrite(OperationContext* opCtx, std::string_view opStr, const NamespaceString& nss) {
    writeConflictRetry(opCtx, opStr, NamespaceString::kRsOplogNamespace, [&] {
        AutoGetOplogFastPath oplogWrite(opCtx, OplogAccessMode::kWrite);

        const std::string msg = str::stream() << opStr << " on " << nss.toStringForErrorMsg();
        WriteUnitOfWork wuow(opCtx);
        opCtx->getClient()->getServiceContext()->getOpObserver()->onInternalOpMessage(
            opCtx,
            {},
            boost::none,
            BSON("msg" << msg),
            boost::none,
            boost::none,
            boost::none,
            boost::none,
            boost::none);
        wuow.commit();
    });
}

boost::optional<Milliseconds> estimateRemainingRecipientTime(bool applyingBegan,
                                                             int64_t bytesCopied,
                                                             int64_t bytesToCopy,
                                                             Milliseconds timeSpentCopying,
                                                             int64_t oplogEntriesApplied,
                                                             int64_t oplogEntriesFetched,
                                                             Milliseconds timeSpentApplying) {
    if (applyingBegan && oplogEntriesFetched == 0) {
        return Milliseconds(0);
    }
    if (oplogEntriesApplied > 0 && oplogEntriesFetched > 0) {
        // All fetched oplogEntries must be applied. Some of them already have been.
        return estimateRemainingTime(timeSpentApplying, oplogEntriesApplied, oplogEntriesFetched);
    }
    if (bytesCopied > 0 && bytesToCopy > 0) {
        // Until the time to apply batches of oplog entries is measured, we assume that applying all
        // of them will take as long as copying did.
        return estimateRemainingTime(timeSpentCopying, bytesCopied, 2 * bytesToCopy);
    }
    return {};
}

void validateShardDistribution(const std::vector<ShardKeyRange>& shardDistribution,
                               OperationContext* opCtx,
                               const ShardKeyPattern& keyPattern) {
    boost::optional<bool> hasMinMax = boost::none;
    std::vector<ShardKeyRange> validShards;
    stdx::unordered_set<ShardId> shardIds;
    for (const auto& shard : shardDistribution) {
        uassertStatusOK(Grid::get(opCtx)->shardRegistry()->resolveShardId(
            opCtx, shard.getShard(), /*allowNonShardIdIdentifiers=*/false));
        uassert(ErrorCodes::InvalidOptions,
                "ShardKeyRange should have a pair of min/max or none of them",
                !(shard.getMax().has_value() ^ shard.getMin().has_value()));
        uassert(ErrorCodes::InvalidOptions,
                "ShardKeyRange min should follow shard key's keyPattern",
                (!shard.getMin().has_value()) || keyPattern.isShardKey(*shard.getMin()));
        uassert(ErrorCodes::InvalidOptions,
                "ShardKeyRange max should follow shard key's keyPattern",
                (!shard.getMax().has_value()) || keyPattern.isShardKey(*shard.getMax()));
        if (hasMinMax && !(*hasMinMax)) {
            uassert(ErrorCodes::InvalidOptions,
                    "Non-explicit shardDistribution should have unique shardIds",
                    shardIds.find(shard.getShard()) == shardIds.end());
        }

        // Check all shardKeyRanges have min/max or none of them has min/max.
        if (hasMinMax.has_value()) {
            uassert(ErrorCodes::InvalidOptions,
                    "All ShardKeyRanges should have the same min/max pattern",
                    !(*hasMinMax ^ shard.getMax().has_value()));
        } else {
            hasMinMax = shard.getMax().has_value();
        }

        validShards.push_back(shard);
        shardIds.insert(shard.getShard());
    }

    // If the shardDistribution contains min/max, validate whether they are continuous and complete.
    if (hasMinMax && *hasMinMax) {
        std::sort(validShards.begin(),
                  validShards.end(),
                  [](const ShardKeyRange& a, const ShardKeyRange& b) {
                      return SimpleBSONObjComparator::kInstance.evaluate(*a.getMin() < *b.getMin());
                  });

        uassert(
            ErrorCodes::InvalidOptions,
            "ShardKeyRange must start at global min for the new shard key",
            SimpleBSONObjComparator::kInstance.evaluate(validShards.front().getMin().value() ==
                                                        keyPattern.getKeyPattern().globalMin()));
        uassert(ErrorCodes::InvalidOptions,
                "ShardKeyRange must end at global max for the new shard key",
                SimpleBSONObjComparator::kInstance.evaluate(
                    validShards.back().getMax().value() == keyPattern.getKeyPattern().globalMax()));

        boost::optional<BSONObj> prevMax = boost::none;
        for (const auto& shard : validShards) {
            if (prevMax) {
                uassert(ErrorCodes::InvalidOptions,
                        "ShardKeyRanges must be continuous",
                        SimpleBSONObjComparator::kInstance.evaluate(prevMax.value() ==
                                                                    *shard.getMin()));
            }
            prevMax = *shard.getMax();
        }
    }
}

bool isMoveCollection(const boost::optional<ReshardingProvenanceEnum>& provenance) {
    return provenance &&
        (provenance.get() == ReshardingProvenanceEnum::kMoveCollection ||
         provenance.get() == ReshardingProvenanceEnum::kBalancerMoveCollection);
}

bool isUnshardCollection(const boost::optional<ReshardingProvenanceEnum>& provenance) {
    return provenance && provenance.get() == ReshardingProvenanceEnum::kUnshardCollection;
}

bool isRewriteCollection(const boost::optional<ReshardingProvenanceEnum>& provenance) {
    return provenance && provenance.get() == ReshardingProvenanceEnum::kRewriteCollection;
}

bool isOrdinaryReshardCollection(const boost::optional<ReshardingProvenanceEnum>& provenance) {
    return provenance && provenance.get() == ReshardingProvenanceEnum::kReshardCollection;
}

BSONObj computeReshardingShardKey(
    const boost::optional<ReshardingProvenanceEnum>& provenance,
    const ShardKeyPattern& sourceShardKey,
    const boost::optional<TypeCollectionTimeseriesFields>& timeseriesFields,
    const boost::optional<BSONObj>& userKey) {
    if (isRewriteCollection(provenance)) {
        // rewriteCollection reshards the collection on its existing key.
        return sourceShardKey.getKeyPattern().toBSON();
    }

    uassert(
        ErrorCodes::InvalidOptions, "Resharding operation requires shard key", userKey.has_value());

    if (timeseriesFields && isOrdinaryReshardCollection(provenance)) {
        return shardkeyutil::validateAndTranslateTimeseriesShardKey(
            timeseriesFields->getTimeseriesOptions(), *userKey);
    }

    return *userKey;
}

void validateReshardCollectionRequest(const boost::optional<ReshardingProvenanceEnum>& provenance,
                                      bool sourceIsSharded,
                                      const ShardKeyPattern& sourceShardKey,
                                      const BSONObj& finalShardKey,
                                      bool forceRedistribution) {
    if (isMoveCollection(provenance)) {
        uassert(ErrorCodes::NamespaceNotFound,
                "MoveCollection can only be called on an unsharded collection.",
                !sourceIsSharded);
        return;
    }

    if (isUnshardCollection(provenance)) {
        // Skip: unshardCollection is validated later in the resharding flow.
        return;
    }

    uassert(ErrorCodes::NamespaceNotSharded,
            "Collection has to be a sharded collection.",
            sourceIsSharded);

    if (forceRedistribution) {
        uassert(ErrorCodes::InvalidOptions,
                "The new shard key must be the same as the original shard key when using the "
                "forceRedistribution option. The forceRedistribution option is meant for "
                "redistributing the collection to a different set of shards.",
                sourceShardKey.isShardKey(finalShardKey));
    }
}

std::shared_ptr<ThreadPool> makeThreadPoolForMarkKilledExecutor(const std::string& poolName) {
    return std::make_shared<ThreadPool>([&] {
        ThreadPool::Options options;
        options.poolName = poolName;
        options.minThreads = 0;
        options.maxThreads = 1;
        return options;
    }());
}

namespace {
// Common validation once we know whether the verification feature flag is enabled.
void validatePerformVerificationImpl(bool verificationFeatureFlagEnabled,
                                     OptionalBool performVerification) {
    if (!performVerification.value_or(false)) {
        return;
    }
    uassert(ErrorCodes::InvalidOptions,
            str::stream() << "Cannot set '"
                          << CommonReshardingMetadata::kPerformVerificationFieldName
                          << "' to true when featureFlagReshardingVerification is not enabled",
            verificationFeatureFlagEnabled);
    uassert(ErrorCodes::InvalidOptions,
            str::stream() << "Cannot set '"
                          << CommonReshardingMetadata::kPerformVerificationFieldName
                          << "' to true when reshardingDocumentVerification is false",
            resharding::gReshardingDocumentVerification.load());
}
}  // namespace

void validatePerformVerification(const boost::optional<ForwardableOperationMetadata>& fom,
                                 OptionalBool performVerification) {
    validatePerformVerificationImpl(
        resharding::isEnabledWithPinnedVersion(fom, resharding::gFeatureFlagReshardingVerification),
        performVerification);
}

void validatePerformVerification(const VersionContext& vCtx, OptionalBool performVerification) {
    validatePerformVerificationImpl(
        resharding::gFeatureFlagReshardingVerification.isEnabled(
            vCtx, serverGlobalParams.featureCompatibility.acquireFCVSnapshot()),
        performVerification);
}

namespace {
void uassertUnsetOrZeroForDemoMode(std::string_view name, const boost::optional<int>& value) {
    uassert(ErrorCodes::InvalidOptions,
            str::stream() << "Cannot set 'options." << name << "' to " << *value
                          << " when demoMode is true; demoMode sets it to 0",
            !value || *value == 0);
}

int parseOplogBatchTaskCountAsTunable(std::int64_t oplogBatchTaskCount) {
    uassert(ErrorCodes::InvalidOptions,
            str::stream() << "recipientOplogBatchTaskCount is out of range: "
                          << oplogBatchTaskCount,
            std::in_range<int>(oplogBatchTaskCount));
    auto tunables = ReshardingTunables::parse(BSON(ReshardingTunables::kOplogBatchTaskCountFieldName
                                                   << static_cast<int>(oplogBatchTaskCount)),
                                              IDLParserContext("recipientOplogBatchTaskCount"));
    return *tunables.getOplogBatchTaskCount();
}
}  // namespace

boost::optional<ReshardingTunables> resolveReshardingTunables(
    const boost::optional<ForwardableOperationMetadata>& fom,
    const ConfigsvrReshardCollection& request) {
    if (!resharding::isEnabledWithPinnedVersion(fom,
                                                resharding::gFeatureFlagConcurrentResharding)) {
        uassert(ErrorCodes::InvalidOptions,
                "Cannot specify 'options' when featureFlagConcurrentResharding is not enabled",
                !request.getOptions());
        return boost::none;
    }

    auto tunables = request.getOptions().value_or(ReshardingTunables{});

    if (auto legacyRecipientOplogBatchTaskCount = request.getRecipientOplogBatchTaskCount()) {
        if (auto optionsTaskCount = tunables.getOplogBatchTaskCount()) {
            uassert(ErrorCodes::InvalidOptions,
                    str::stream() << "Conflicting values for the oplog batch task count: the "
                                     "top-level field is "
                                  << *legacyRecipientOplogBatchTaskCount
                                  << " but 'options.oplogBatchTaskCount' is " << *optionsTaskCount,
                    *legacyRecipientOplogBatchTaskCount == *optionsTaskCount);
        } else {
            tunables.setOplogBatchTaskCount(
                parseOplogBatchTaskCountAsTunable(*legacyRecipientOplogBatchTaskCount));
        }
    }

    if (auto legacyPerformVerification = request.getPerformVerification()) {
        if (auto optionsDocumentVerification = tunables.getDocumentVerification()) {
            uassert(ErrorCodes::InvalidOptions,
                    str::stream() << "Conflicting values for document verification: the top-level "
                                     "field 'performVerification' is "
                                  << *legacyPerformVerification
                                  << " but 'options.documentVerification' is "
                                  << *optionsDocumentVerification,
                    *legacyPerformVerification == *optionsDocumentVerification);
        } else {
            tunables.setDocumentVerification(*legacyPerformVerification);
        }
    }

    if (request.getDemoMode().value_or(false)) {
        uassertUnsetOrZeroForDemoMode("minimumOperationDurationMillis",
                                      tunables.getMinimumOperationDurationMillis());
        uassertUnsetOrZeroForDemoMode("delayBeforeRemainingOperationTimeQueryMillis",
                                      tunables.getDelayBeforeRemainingOperationTimeQueryMillis());
        tunables.setMinimumOperationDurationMillis(0);
        tunables.setDelayBeforeRemainingOperationTimeQueryMillis(0);
    }

    resharding::fillDefaults(tunables);
    return tunables;
}

ReshardingCoordinatorDocument createReshardingCoordinatorDoc(
    OperationContext* opCtx,
    const ConfigsvrReshardCollection& request,
    const CollectionType& collEntry,
    const ShardId& dbPrimary,
    const NamespaceString& nss,
    const bool& setProvenance,
    CollSizeEstimator collSizeEstimator) {
    auto coordinatorDoc = ReshardingCoordinatorDocument(
        std::move(CoordinatorStateEnum::kUnused), /*donorShards=*/{}, /*recipientShards=*/{});

    // Generate the resharding metadata for the ReshardingCoordinatorDocument.
    auto reshardingUUID = UUID::gen();
    auto existingUUID = collEntry.getUuid();
    auto shardKeySpec = request.getKey();

    // TODO: SERVER-119524 Remove this after 8.3 becomes last LTS.
    // We need to perform translation of shard key for timeseries collections if the shard key is
    // not already translated to raw key format to provide backwards compatibility.
    if (collEntry.getTimeseriesFields() &&
        (!setProvenance ||
         (*request.getProvenance() == ReshardingProvenanceEnum::kReshardCollection))) {
        auto tsOptions = collEntry.getTimeseriesFields().get().getTimeseriesOptions();
        auto isTranslated = shardkeyutil::isRawTimeseriesShardKey(tsOptions, request.getKey());
        if (!isTranslated) {
            shardKeySpec =
                shardkeyutil::validateAndTranslateTimeseriesShardKey(tsOptions, request.getKey());
        }
    }

    // Snapshot the FCV at operation start so that feature flags are evaluated consistently for the
    // entire operation lifetime, even across FCV transitions. If the opCtx already carries an OFCV,
    // capture that; otherwise fall back to the global snapshot.
    const auto fcv = serverGlobalParams.featureCompatibility.acquireFCVSnapshot();

    ForwardableOperationMetadata fom(opCtx);
    if (!fom.getVersionContext() &&
        feature_flags::gSnapshotFCVInDDLCoordinators.isEnabled(kVersionContextIgnored_UNSAFE,
                                                               fcv)) {
        fom.setVersionContext(VersionContext{fcv});
    }

    auto tempReshardingNss = resharding::isEnabledWithPinnedVersion(
                                 fom, resharding::gFeatureFlagReshardingTempNssContainsSourceName)
        ? resharding::constructTemporaryReshardingNss(nss, collEntry.getUuid())
        : resharding::constructLegacyTemporaryReshardingNss(nss, collEntry.getUuid());

    auto commonMetadata = CommonReshardingMetadata(std::move(reshardingUUID),
                                                   nss,
                                                   std::move(existingUUID),
                                                   std::move(tempReshardingNss),
                                                   shardKeySpec);
    commonMetadata.setPrimaryShardId(dbPrimary);
    commonMetadata.setStartTime(opCtx->fastClockSource().now());
    if (request.getUserReshardingUUID()) {
        commonMetadata.setUserReshardingUUID(*request.getUserReshardingUUID());
    }
    if (setProvenance && request.getProvenance()) {
        commonMetadata.setProvenance(*request.getProvenance());
    }

    // (Generic FCV reference): upgrading/downgrading FCV is represented as multi field object,
    // trying to store this will cause an invariant later, so don't try to store it here.
    // Don't throw here as well as it won't allow new reshardCollection command requests from
    // joining active resharding. Instead, defer the assertion to
    // ReshardingCoordinatorService::checkIfConflictsWithOtherInstances.
    if (!fcv.isUpgradingOrDowngrading()) {
        commonMetadata.setStartingFCV(fcv.getVersion());
    }
    commonMetadata.setForwardableOpMetadata(std::move(fom));

    coordinatorDoc.setSourceKey(collEntry.getKeyPattern().toBSON());
    coordinatorDoc.setCommonReshardingMetadata(std::move(commonMetadata));
    coordinatorDoc.setZones(request.getZones());
    coordinatorDoc.setPresetReshardedChunks(request.get_presetReshardedChunks());
    coordinatorDoc.setNumInitialChunks(request.getNumInitialChunks());
    coordinatorDoc.setShardDistribution(request.getShardDistribution());
    coordinatorDoc.setForceRedistribution(request.getForceRedistribution());
    coordinatorDoc.setUnique(request.getUnique());
    coordinatorDoc.setCollation(request.getCollation());

    const auto forwardableMetadata =
        coordinatorDoc.getCommonReshardingMetadata().getForwardableOpMetadata();
    auto performVerification = request.getPerformVerification();
    if (!performVerification.has_value() &&
        isEnabledWithPinnedVersion(forwardableMetadata,
                                   resharding::gFeatureFlagReshardingVerification) &&
        resharding::gReshardingDocumentVerification.load()) {
        performVerification = true;
    }
    if (performVerification.value_or(false)) {
        const auto threshold =
            resharding::gReshardingDocumentValidationMaxCollectionSizeBytes.load();
        if (threshold < std::numeric_limits<long long>::max()) {
            const auto collSizeBytes = collSizeEstimator ? collSizeEstimator(opCtx, nss)
                                                         : estimateCollectionSizeBytes(opCtx, nss);
            if (!collSizeBytes) {
                LOGV2_WARNING(
                    12752701,
                    "Skipping resharding validation because collection size could not be estimated",
                    "nss"_attr = nss,
                    "reshardingUUID"_attr = coordinatorDoc.getReshardingUUID());
                performVerification = false;
            } else if (*collSizeBytes > threshold) {
                LOGV2_WARNING(12752702,
                              "Skipping resharding validation because estimated collection "
                              "size exceeds the configured threshold",
                              "nss"_attr = nss,
                              "reshardingUUID"_attr = coordinatorDoc.getReshardingUUID(),
                              "collectionSizeBytes"_attr = *collSizeBytes,
                              "threshold"_attr = threshold);
                performVerification = false;
            }
        }
    }
    coordinatorDoc.setPerformVerification(performVerification);

    coordinatorDoc.setRecipientOplogBatchTaskCount(request.getRecipientOplogBatchTaskCount());
    coordinatorDoc.setRelaxed(request.getRelaxed());

    if (!isEnabledWithPinnedVersion(forwardableMetadata,
                                    resharding::gfeatureFlagReshardingNumSamplesPerChunk)) {
        uassert(ErrorCodes::InvalidOptions,
                "Resharding with numSamplesPerChunk is not enabled, reject numSamplesPerChunk "
                "parameter",
                !request.getNumSamplesPerChunk().has_value());
    }
    coordinatorDoc.setNumSamplesPerChunk(request.getNumSamplesPerChunk());
    coordinatorDoc.setDemoMode(request.getDemoMode());
    coordinatorDoc.setTunables(resolveReshardingTunables(forwardableMetadata, request));
    auto telemetryContext =
        otel::TelemetryContextHolder::getDecoration(opCtx).getTelemetryContext();
    // TODO(SERVER-133103): The telemetry context should not be on the sharding document.
    if (telemetryContext && telemetryContext->hasActiveTrace()) {
        auto telemetryCtxBSON = otel::traces::TelemetryContextSerializer::toBSON(telemetryContext);
        coordinatorDoc.setTelemetryContext(telemetryCtxBSON);
    }

    if (isEnabledWithPinnedVersion(forwardableMetadata, feature_flags::gAuthoritativeShardsDDL)) {
        auto authoritativeLevel =
            isEnabledWithPinnedVersion(forwardableMetadata, feature_flags::gAuthoritativeShardsCRUD)
            ? ReshardingAuthoritativeMetadataAccessLevelEnum::kWritesAndReadsAllowed
            : ReshardingAuthoritativeMetadataAccessLevelEnum::kWritesAllowed;
        coordinatorDoc.setAuthoritativeMetadataAccessLevel(authoritativeLevel);
    } else {
        coordinatorDoc.setAuthoritativeMetadataAccessLevel(
            ReshardingAuthoritativeMetadataAccessLevelEnum::kNone);
    }

    return coordinatorDoc;
}

Date_t getCurrentTime() {
    const auto svcCtx = cc().getServiceContext();
    return svcCtx->getFastClockSource()->now();
}

boost::optional<ReshardingCoordinatorDocument> tryGetCoordinatorDoc(OperationContext* opCtx,
                                                                    const UUID& reshardingUUID) {
    DBDirectClient client(opCtx);
    auto doc = client.findOne(
        NamespaceString::kConfigReshardingOperationsNamespace,
        BSON(ReshardingCoordinatorDocument::kReshardingUUIDFieldName << reshardingUUID));
    if (doc.isEmpty()) {
        return boost::none;
    }
    return ReshardingCoordinatorDocument::parse(doc, IDLParserContext("getCoordinatorDoc"));
}

ReshardingCoordinatorDocument getCoordinatorDoc(OperationContext* opCtx,
                                                const UUID& reshardingUUID) {
    auto maybeDoc = tryGetCoordinatorDoc(opCtx, reshardingUUID);
    uassert(9858105,
            str::stream() << "Could not find the coordinator document for the resharding operation "
                          << reshardingUUID.toString(),
            maybeDoc.has_value());
    return *maybeDoc;
}

ReshardingCoordinatorDocument getCoordinatorDoc(
    const HierarchicalCancelableOperationContextFactory& opCtxFactory,
    const boost::optional<ForwardableOperationMetadata>& fom,
    const UUID& reshardingUUID) {
    auto readOpCtx = makeReshardingOperationContext(opCtxFactory, false, fom);
    return getCoordinatorDoc(readOpCtx.get(), reshardingUUID);
}

SemiFuture<void> waitForMajority(OperationContext* opCtx, const CancellationToken& token) {
    auto client = opCtx->getClient();
    repl::ReplClientInfo::forClient(client).setLastOpToSystemLastOpTime(opCtx);
    auto opTime = repl::ReplClientInfo::forClient(client).getLastOp();
    return WaitForMajorityService::get(client->getServiceContext())
        .waitUntilMajorityForWrite(opTime, token);
}

SemiFuture<void> waitForMajority(const CancellationToken& token,
                                 const HierarchicalCancelableOperationContextFactory& factory) {
    auto opCtx = factory.makeOperationContext(&cc());
    return waitForMajority(opCtx.get(), token);
}

ExecutorFuture<void> waitForReplicationOnVotingMembers(
    std::shared_ptr<executor::TaskExecutor> executor,
    const CancellationToken& cancelToken,
    std::shared_ptr<HierarchicalCancelableOperationContextFactory> factory,
    std::function<unsigned()> getMaxLagSecs) {
    return AsyncTry([factory, getMaxLagSecs] {
               auto opCtx = factory->makeOperationContext(&cc());

               auto& replClientInfo = repl::ReplClientInfo::forClient(opCtx->getClient());
               replClientInfo.setLastOpToSystemLastOpTime(opCtx.get());
               auto lastOpTime = replClientInfo.getLastOp();
               auto maxLagSecs = getMaxLagSecs();

               auto awaitTimestamp =
                   Timestamp(std::max(lastOpTime.getTimestamp().getSecs() - maxLagSecs, 0U),
                             lastOpTime.getTimestamp().getInc());
               auto awaitTerm = lastOpTime.getTerm();
               auto awaitOpTime = repl::OpTime(awaitTimestamp, awaitTerm);

               auto replCoord = repl::ReplicationCoordinator::get(opCtx.get());
               auto numNodes = replCoord->getConfig().getWritableVotingMembersCount();
               auto waitTimeout =
                   Seconds(resharding::gReshardingWaitForReplicationTimeoutSeconds.load());
               WriteConcernOptions writeConcern{
                   numNodes, WriteConcernOptions::SyncMode::UNSET, waitTimeout};

               LOGV2(10356601,
                     "Start waiting for replication",
                     "numNodes"_attr = numNodes,
                     "waitTimeout"_attr = waitTimeout,
                     "lastOpTime"_attr = lastOpTime,
                     "awaitOpTime"_attr = awaitOpTime);
               auto statusAndDuration =
                   replCoord->awaitReplication(opCtx.get(), awaitOpTime, writeConcern);
               LOGV2(10356602,
                     "Finished waiting for replication",
                     "status"_attr = statusAndDuration.status,
                     "duration"_attr = statusAndDuration.duration);

               return statusAndDuration.status;
           })
        .until([](Status status) { return status.isOK(); })
        .withDelayBetweenIterations(
            Milliseconds(resharding::gReshardingWaitForReplicationIntervalMilliseconds.load()))
        .on(executor, cancelToken);
}

Milliseconds getMajorityReplicationLag(OperationContext* opCtx) {
    const auto& replCoord = repl::ReplicationCoordinator::get(opCtx);
    const auto lastAppliedWallTime = replCoord->getMyLastAppliedOpTimeAndWallTime().wallTime;
    const auto lastCommittedWallTime = replCoord->getLastCommittedOpTimeAndWallTime().wallTime;
    // In DSC, return 0 if the committed wall time is not yet initialized (e.g., after a restart
    // before the first committed op has been recorded with a known wall time). In steady-state
    // operation lastCommittedWallTime will be a real value.
    // TODO: SERVER-123121 Reevaluate lastCommittedWallTime calculation in DSC.
    if (!rss::ReplicatedStorageService::get(opCtx)
             .getPersistenceProvider()
             .supportsLocalCollections() &&
        lastCommittedWallTime == Date_t()) {
        return Milliseconds(0);
    }

    if (!lastAppliedWallTime.isFormattable() || !lastCommittedWallTime.isFormattable()) {
        return Milliseconds(0);
    }
    return std::max(Milliseconds(0), lastAppliedWallTime - lastCommittedWallTime);
}

boost::optional<int> getIndexCount(OperationContext* opCtx,
                                   const CollectionAcquisition& acquisition) {
    if (!acquisition.exists()) {
        return boost::none;
    }
    auto& collPtr = acquisition.getCollectionPtr();
    auto indexCount = collPtr->getIndexCatalog()->numIndexesTotal();
    if (collPtr->isClustered()) {
        // There is an implicit 'clustered' index on a clustered collection.
        // Increment the total index count similar to storage stats:
        // https://github.com/10gen/mongo/blob/29d8030f8aa7f3bc119081007fb09777daffc591/src/mongo/db/stats/storage_stats.cpp#L249C1-L251C22
        indexCount += 1;
    }
    return indexCount;
}

double calculateExponentialMovingAverage(double prevAvg, double currVal, double smoothingFactor) {
    uassert(ErrorCodes::InvalidOptions,
            str::stream() << "The smoothing factor must be greater than 0 but it is equal to "
                          << smoothingFactor,
            smoothingFactor > 0);
    uassert(ErrorCodes::InvalidOptions,
            str::stream() << "The smoothing factor must be less than 1 but it is equal to "
                          << smoothingFactor,
            smoothingFactor < 1);
    return (1 - smoothingFactor) * prevAvg + smoothingFactor * currVal;
}

CancelableOperationContext makeReshardingOperationContext(
    const HierarchicalCancelableOperationContextFactory& factory,
    bool nonDeprioritizable,
    const boost::optional<ForwardableOperationMetadata>& fom) {
    return factory.makeOperationContext(&cc(), [nonDeprioritizable, fom](OperationContext* opCtx) {
        markInternalOperation(opCtx);
        if (nonDeprioritizable) {
            ExecutionAdmissionContext::get(opCtx).setTaskType(
                opCtx, ExecutionAdmissionContext::TaskType::NonDeprioritizable);
        }
        if (fom) {
            fom->setOn(opCtx);
        }
    });
}

VersionContext getVersionContextOrDefault(
    const boost::optional<ForwardableOperationMetadata>& fom) {
    // TODO(SERVER-99655): Simplify when 9.0 is last LTS and we always have a FOM with
    // VersionContext. Remove the default computation below and assert
    // VersionContext::hasOperationFCV.
    if (fom) {
        if (auto vc = fom->getVersionContext()) {
            return *vc;
        }
    }

    // When the ForwardableOperationMetadata carries no pinned FCV, we supply a default so that
    // participants resolve to the same FCV as the coordinator. This happens in two cases, keyed off
    // the FCV that resharding started in (resharding can never start in a transitional FCV):
    //
    // (1) Started in FCV v8.0 (so global FCV is v8.0 or v8.0 -> v9.0): the coordinator never pinned
    // an FCV in its FOM, and neither did the participants, so we default to v8.0 (kLastLTS).
    // (2) Started in FCV v8.3 (so global FCV is v8.3 or v8.3 -> v9.0): the coordinator pinned v8.3
    // in its FOM, but the participants don't have it because the coordinator reaches them via the
    //     refresh path, so we default to v8.3 (kLastContinuous).
    //
    // At FCV 9.0, the coordinator doc is always created with forwardable op metadata containing a
    // pinned FCV which is also propagated to the participants.
    using GenericFCV = multiversion::GenericFCV;
    const auto fcv = serverGlobalParams.featureCompatibility.acquireFCVSnapshot().getVersion();

    // we can't replace the ifs with a switch case, as it is possible that lastLTS ==
    // lastContinuous; when this happens, kUpgradingFromLastLTSToLatest ==
    // kUpgradingFromLastContinuousToLatest

    // (Generic FCV reference): these generic references are used to determine the default
    // FCV when no VersionContext is set in ForwardableOperationMetadata.
    // Case (1): resharding started in kLastLTS.
    if (fcv == GenericFCV::kLastLTS || fcv == GenericFCV::kUpgradingFromLastLTSToLatest) {
        return VersionContext{GenericFCV::kLastLTS};
    }
    // Case (2): resharding started in kLastContinuous.
    if (fcv == GenericFCV::kLastContinuous ||
        fcv == GenericFCV::kUpgradingFromLastContinuousToLatest) {
        return VersionContext{GenericFCV::kLastContinuous};
    }
    tasserted(13001300,
              "Expected global FCV to be kLastLTS or kLastContinuous (or upgrading from "
              "those to kLatest) when no VersionContext is set in "
              "ForwardableOperationMetadata");
}

bool isEnabledWithPinnedVersion(const boost::optional<ForwardableOperationMetadata>& fom,
                                const FCVGatedFeatureFlag& flag) {
    return flag.isEnabled(getVersionContextOrDefault(fom),
                          serverGlobalParams.featureCompatibility.acquireFCVSnapshot());
}

bool isTransitionValidationEnabled(const boost::optional<ForwardableOperationMetadata>& fom) {
    return fom && fom->getVersionContext() &&
        isEnabledWithPinnedVersion(fom,
                                   resharding::gFeatureFlagReshardingPrePostConditionsValidations);
}

// Each resharding coordinator blocks at least 3 coordinator pool threads, and 1 thread is reserved.
size_t getMaxConcurrentReshardings() {
    return std::max<size_t>(
        1, (static_cast<size_t>(resharding::gReshardingCoordinatorServiceMaxThreadCount) - 1) / 3);
}

bool isFCVTheSame(const CommonReshardingMetadata& metadata,
                  const multiversion::FeatureCompatibilityVersion& fcv) {
    // (Generic FCV reference): the coordinator doc predates the startingFCV field, so it can only
    // have been created on an older binary, which implies the FCV was not kLatest.
    using GenericFCV = multiversion::GenericFCV;

    // TODO SERVER-132341: startingFCV should always be present in post v9.0.
    auto startingFCV = metadata.getStartingFCV();
    if (!startingFCV) {
        return fcv == GenericFCV::kLastLTS || fcv == GenericFCV::kLastContinuous;
    }

    // Note: startingFCV cannot be upgrading/downgrading versions because we disallow them during
    // the creation of the coordinator document.
    return *startingFCV == fcv;
}

std::string getStartingFCVString(const CommonReshardingMetadata& metadata) {
    auto startingFCV = metadata.getStartingFCV();
    // TODO SERVER-132341: startingFCV should always be present in post v9.0.
    if (!startingFCV) {
        return "uninitialized";
    }

    return std::string{multiversion::toString(*startingFCV)};
}

boost::optional<BSONObj> determineCloneCountHint(OperationContext* opCtx,
                                                 const CollectionPtr& collection,
                                                 const boost::optional<BSONObj>& shardKeyPattern) {
    // Unsharded source: hint the '_id' index, which always exists, to keep the count covered.
    if (!shardKeyPattern) {
        return BSON("_id" << 1);
    }

    // Sharded source: orphans must be filtered out, which only stays covered with an index that
    // contains the full shard key.
    if (auto idx = findShardKeyPrefixedIndex(
            opCtx, collection, *shardKeyPattern, /*requireSingleKey=*/true)) {
        return idx->keyPattern();
    }

    return boost::none;
}

}  // namespace resharding
}  // namespace mongo
