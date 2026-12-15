// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/s/resharding/resharding_coordinator_service_util.h"

#include "mongo/base/checked_cast.h"
#include "mongo/base/error_codes.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bson_field.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/simple_bsonobj_comparator.h"
#include "mongo/db/client.h"
#include "mongo/db/database_name.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/feature_flag.h"
#include "mongo/db/generic_argument_util.h"
#include "mongo/db/global_catalog/chunk_manager.h"
#include "mongo/db/global_catalog/ddl/drop_collection_if_uuid_not_matching_gen.h"
#include "mongo/db/global_catalog/ddl/notify_sharding_event_gen.h"
#include "mongo/db/global_catalog/ddl/sharding_catalog_manager.h"
#include "mongo/db/global_catalog/ddl/sharding_util.h"
#include "mongo/db/global_catalog/shard_key_pattern.h"
#include "mongo/db/global_catalog/sharding_catalog_client.h"
#include "mongo/db/global_catalog/type_chunk.h"
#include "mongo/db/global_catalog/type_chunk_range.h"
#include "mongo/db/global_catalog/type_collection_gen.h"
#include "mongo/db/global_catalog/type_namespace_placement_gen.h"
#include "mongo/db/global_catalog/type_tags.h"
#include "mongo/db/keypattern.h"
#include "mongo/db/logical_time.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/query/collation/collation_spec.h"
#include "mongo/db/repl/optime_with.h"
#include "mongo/db/repl/primary_only_service.h"
#include "mongo/db/repl/repl_client_info.h"
#include "mongo/db/repl/wait_for_majority_service.h"
#include "mongo/db/router_role/routing_cache/catalog_cache.h"
#include "mongo/db/router_role/routing_cache/routing_information_cache.h"
#include "mongo/db/s/balancer/balance_stats.h"
#include "mongo/db/s/balancer/balancer_policy.h"
#include "mongo/db/s/resharding/local_resharding_operations_registry.h"
#include "mongo/db/s/resharding/recipient_document_gen.h"
#include "mongo/db/s/resharding/resharding_metrics.h"
#include "mongo/db/s/resharding/resharding_runtime_server_parameters_gen.h"
#include "mongo/db/s/resharding/resharding_util.h"
#include "mongo/db/server_options.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/sharding_environment/grid.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/db/sharding_environment/sharding_feature_flags_gen.h"
#include "mongo/db/sharding_environment/sharding_logging.h"
#include "mongo/db/topology/shard_registry.h"
#include "mongo/db/topology/vector_clock/vector_clock.h"
#include "mongo/db/version_context.h"
#include "mongo/db/write_concern_options.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/atomic.h"
#include "mongo/rpc/get_status_from_command_result.h"
#include "mongo/s/analyze_shard_key_documents_gen.h"
#include "mongo/s/request_types/abort_reshard_collection_gen.h"
#include "mongo/s/request_types/commit_reshard_collection_gen.h"
#include "mongo/s/request_types/update_zone_key_range_gen.h"
#include "mongo/s/resharding/common_types_gen.h"
#include "mongo/s/resharding/resharding_coordinator_service_conflicting_op_in_progress_info.h"
#include "mongo/s/resharding/resharding_feature_flag_gen.h"
#include "mongo/s/resharding/type_collection_fields_gen.h"
#include "mongo/s/write_ops/batched_command_request.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/clock_source.h"
#include "mongo/util/decorable.h"
#include "mongo/util/duration.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/functional.h"
#include "mongo/util/future_util.h"
#include "mongo/util/out_of_line_executor.h"
#include "mongo/util/str.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <mutex>
#include <set>
#include <string>
#include <tuple>

#include <absl/container/node_hash_map.h>
#include <boost/cstdint.hpp>
#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>
#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kResharding

namespace mongo {

namespace {

const ReadPreferenceSetting kPrimaryOnlyReadPreference{ReadPreference::PrimaryOnly};

void assertNumDocsMatchedEqualsExpected(const BatchedCommandRequest& request,
                                        const BSONObj& response,
                                        int expected) {
    auto numDocsMatched = response.getIntField("n");
    uassert(5030401,
            str::stream() << "Expected to match " << expected << " docs, but only matched "
                          << numDocsMatched << " for write request " << request.toString(),
            expected == numDocsMatched);
}

void appendDonorShardEntriesToSetBuilder(const ReshardingCoordinatorDocument& coordinatorDoc,
                                         BSONObjBuilder& setBuilder) {
    BSONArrayBuilder donorShards(
        setBuilder.subarrayStart(ReshardingCoordinatorDocument::kDonorShardsFieldName));
    for (const auto& donorShard : coordinatorDoc.getDonorShards()) {
        donorShards.append(donorShard.toBSON());
    }
    donorShards.doneFast();
}

void appendRecipientShardEntriesToSetBuilder(const ReshardingCoordinatorDocument& coordinatorDoc,
                                             BSONObjBuilder& setBuilder) {
    BSONArrayBuilder recipientShards(
        setBuilder.subarrayStart(ReshardingCoordinatorDocument::kRecipientShardsFieldName));
    for (const auto& recipientShard : coordinatorDoc.getRecipientShards()) {
        recipientShards.append(recipientShard.toBSON());
    }
    recipientShards.doneFast();
}

void appendShardEntriesToSetBuilder(const ReshardingCoordinatorDocument& coordinatorDoc,
                                    BSONObjBuilder& setBuilder) {
    appendDonorShardEntriesToSetBuilder(coordinatorDoc, setBuilder);
    appendRecipientShardEntriesToSetBuilder(coordinatorDoc, setBuilder);
}

void unsetInitializingFields(BSONObjBuilder& updateBuilder) {
    BSONObjBuilder unsetBuilder(updateBuilder.subobjStart("$unset"));
    unsetBuilder.append(ReshardingCoordinatorDocument::kPresetReshardedChunksFieldName, "");
    unsetBuilder.append(ReshardingCoordinatorDocument::kZonesFieldName, "");
    unsetBuilder.doneFast();
}

using resharding_metrics::getIntervalEndFieldName;
using resharding_metrics::getIntervalStartFieldName;
using DocT = ReshardingCoordinatorDocument;
const auto metricsPrefix = resharding_metrics::getMetricsPrefix<DocT>();


void buildStateDocumentCloneMetricsForUpdate(BSONObjBuilder& bob, Date_t timestamp) {
    bob.append(getIntervalStartFieldName<DocT>(ReshardingRecipientMetrics::kDocumentCopyFieldName),
               timestamp);
}

void buildStateDocumentApplyMetricsForUpdate(BSONObjBuilder& bob, Date_t timestamp) {
    bob.append(getIntervalEndFieldName<DocT>(ReshardingRecipientMetrics::kDocumentCopyFieldName),
               timestamp);

    bob.append(
        getIntervalStartFieldName<DocT>(ReshardingRecipientMetrics::kOplogApplicationFieldName),
        timestamp);
}

void buildStateDocumentBlockingWritesMetricsForUpdate(BSONObjBuilder& bob, Date_t timestamp) {
    bob.append(
        getIntervalEndFieldName<DocT>(ReshardingRecipientMetrics::kOplogApplicationFieldName),
        timestamp);
}

// TODO SERVER-102424: Remove once we can delete writeToCoordinatorStateNss().
void buildStateDocumentMetricsForUpdate(BSONObjBuilder& bob,
                                        CoordinatorStateEnum newState,
                                        Date_t timestamp) {
    switch (newState) {
        case CoordinatorStateEnum::kCloning:
            buildStateDocumentCloneMetricsForUpdate(bob, timestamp);
            return;
        case CoordinatorStateEnum::kApplying:
            buildStateDocumentApplyMetricsForUpdate(bob, timestamp);
            return;
        case CoordinatorStateEnum::kBlockingWrites:
            buildStateDocumentBlockingWritesMetricsForUpdate(bob, timestamp);
            return;
        default:
            return;
    }
}

void setMeticsAfterWrite(ReshardingMetrics* metrics,
                         CoordinatorStateEnum newState,
                         Date_t timestamp) {
    switch (newState) {
        case CoordinatorStateEnum::kCloning:
            metrics->setStartFor(ReshardingMetrics::TimedPhase::kCloning, timestamp);
            return;
        case CoordinatorStateEnum::kApplying:
            metrics->setEndFor(ReshardingMetrics::TimedPhase::kCloning, timestamp);
            metrics->setStartFor(ReshardingMetrics::TimedPhase::kApplying, timestamp);
            return;
        case CoordinatorStateEnum::kBlockingWrites:
            metrics->setEndFor(ReshardingMetrics::TimedPhase::kApplying, timestamp);
            return;
        default:
            return;
    }
}

/*
 * Updates the collection UUID of the QueryAnalyzerDocument for a collection being resharded if
 * query sampling is enabled.
 */
void updateQueryAnalyzerMetadata(OperationContext* opCtx,
                                 const ReshardingCoordinatorDocument& coordinatorDoc,
                                 TxnNumber txnNumber) {

    auto writeOp =
        BSON("$set" << BSON(analyze_shard_key::QueryAnalyzerDocument::kCollectionUuidFieldName
                            << coordinatorDoc.getReshardingUUID()));

    auto request = BatchedCommandRequest::buildUpdateOp(
        NamespaceString::kConfigQueryAnalyzersNamespace,
        BSON(analyze_shard_key::QueryAnalyzerDocument::kCollectionUuidFieldName
             << coordinatorDoc.getSourceUUID()),  // query
        writeOp,
        false,  // upsert
        /*multi=*/false);

    auto res = ShardingCatalogManager::get(opCtx)->writeToConfigDocumentInTxn(
        opCtx, NamespaceString::kConfigQueryAnalyzersNamespace, request, txnNumber);
}

void writeToConfigPlacementHistoryForOriginalNss(
    OperationContext* opCtx,
    const ReshardingCoordinatorDocument& coordinatorDoc,
    const Timestamp& newCollectionTimestamp,
    const std::vector<ShardId>& reshardedCollectionPlacement,
    TxnNumber txnNumber) {
    tassert(12567200,
            "New placement data on the collection being resharded can only be persisted at "
            "commit time",
            coordinatorDoc.getState() == CoordinatorStateEnum::kCommitting);

    NamespacePlacementType placementInfo(
        coordinatorDoc.getSourceNss(), newCollectionTimestamp, reshardedCollectionPlacement);
    placementInfo.setUuid(coordinatorDoc.getReshardingUUID());

    auto request = BatchedCommandRequest::buildInsertOp(
        NamespaceString::kConfigsvrPlacementHistoryNamespace, {placementInfo.toBSON()});

    auto response = ShardingCatalogManager::get(opCtx)->writeToConfigDocumentInTxn(
        opCtx, NamespaceString::kConfigsvrPlacementHistoryNamespace, request, txnNumber);

    assertNumDocsMatchedEqualsExpected(request, response, 1);
}

void insertChunksForTempNss(OperationContext* opCtx, const std::vector<ChunkType>& initialChunks) {
    // Insert new initial chunk documents for temp nss
    std::vector<BSONObj> initialChunksBSON(initialChunks.size());
    std::transform(initialChunks.begin(),
                   initialChunks.end(),
                   initialChunksBSON.begin(),
                   [](ChunkType chunk) { return chunk.toConfigBSON(); });

    ShardingCatalogManager::get(opCtx)->insertConfigDocuments(
        opCtx, NamespaceString::kConfigsvrChunksNamespace, std::move(initialChunksBSON));
}

void setupZonesForTempNss(OperationContext* opCtx,
                          const NamespaceString& nss,
                          const ShardKeyPattern& shardKey,
                          const std::vector<ReshardingZoneType>& newZones) {
    // Validate and extend every zone before writing any. Errors only detectable on the extended
    // ranges (e.g. overlap, ZoneNotFound) are caught by the config server command and may leave a
    // partial set of tags, which abort cleanup removes.
    std::vector<ChunkRange> ranges;
    ranges.reserve(newZones.size());
    for (const auto& zone : newZones) {
        ranges.emplace_back(extendAndValidateZoneRange(
            nss, shardKey.getKeyPattern(), zone.getMin(), zone.getMax()));
    }

    for (size_t i = 0; i < newZones.size(); ++i) {
        BSONObjBuilder cmdBuilder;
        ConfigsvrUpdateZoneKeyRange cmd(
            nss, ranges[i].getMin(), ranges[i].getMax(), std::string{newZones[i].getZone()});
        cmd.serialize(&cmdBuilder);
        cmdBuilder.append("writeConcern", resharding::kMajorityWriteConcern.toBSON());

        auto configShard = Grid::get(opCtx)->shardRegistry()->getConfigShard();
        auto cmdResponseStatus =
            uassertStatusOK(configShard->runCommand(opCtx,
                                                    kPrimaryOnlyReadPreference,
                                                    DatabaseName::kAdmin,
                                                    cmdBuilder.obj(),
                                                    Shard::RetryPolicy::kIdempotent));
        uassertStatusOK(cmdResponseStatus.commandStatus);
    }
}

void removeTagsDocs(OperationContext* opCtx, const BSONObj& tagsQuery, TxnNumber txnNumber) {
    // Remove tag documents with the specified tagsQuery.
    const auto tagDeleteOperationHint = BSON(TagsType::ns() << 1 << TagsType::min() << 1);
    ShardingCatalogManager::get(opCtx)->writeToConfigDocumentInTxn(
        opCtx,
        TagsType::ConfigNS,
        BatchedCommandRequest::buildDeleteOp(TagsType::ConfigNS,
                                             tagsQuery,  // query
                                             true,       // multi
                                             /*hint=*/tagDeleteOperationHint),
        txnNumber);
}

// Requires that there be no session information on the opCtx.
void removeChunkAndTagsDocs(OperationContext* opCtx,
                            const BSONObj& tagsQuery,
                            const UUID& collUUID) {
    // Remove all chunk documents and specified tag documents.
    resharding::removeChunkDocs(opCtx, collUUID);

    const auto tagDeleteOperationHint = BSON(TagsType::ns() << 1 << TagsType::min() << 1);
    const auto catalogClient = ShardingCatalogManager::get(opCtx)->localCatalogClient();
    uassertStatusOK(catalogClient->removeConfigDocuments(opCtx,
                                                         TagsType::ConfigNS,
                                                         tagsQuery,
                                                         resharding::kMajorityWriteConcern,
                                                         tagDeleteOperationHint));
}

}  // namespace

namespace resharding {

BSONObj createReshardedCollectionEntryUpdate(OperationContext* opCtx,
                                             const ReshardingCoordinatorDocument& coordinatorDoc,
                                             OID newCollectionEpoch,
                                             boost::optional<Timestamp> newCollectionTimestamp) {
    invariant(coordinatorDoc.getState() == CoordinatorStateEnum::kCommitting);
    BSONObj setFields = BSON("uuid" << coordinatorDoc.getReshardingUUID() << "key"
                                    << coordinatorDoc.getReshardingKey().toBSON() << "lastmodEpoch"
                                    << newCollectionEpoch << "lastmod"
                                    << opCtx->getServiceContext()->getPreciseClockSource()->now());
    if (newCollectionTimestamp.has_value()) {
        setFields = setFields.addFields(BSON("timestamp" << newCollectionTimestamp.value()));
    }
    auto provenance = coordinatorDoc.getCommonReshardingMetadata().getProvenance();
    if (provenance && provenance.get() == ReshardingProvenanceEnum::kUnshardCollection) {
        setFields = setFields.addFields(BSON("unsplittable" << true));
    }
    return BSON("$set" << setFields);
}

namespace {
void issueConfigCollectionsUpdate(OperationContext* opCtx,
                                  const NamespaceString& sourceNss,
                                  const BSONObj& update,
                                  TxnNumber txnNumber) {
    auto request = BatchedCommandRequest::buildUpdateOp(
        NamespaceString::kConfigsvrCollectionsNamespace,
        BSON(CollectionType::kNssFieldName
             << NamespaceStringUtil::serialize(sourceNss, SerializationContext::stateDefault())),
        update,
        false,  // upsert
        /*multi=*/false);

    auto res = ShardingCatalogManager::get(opCtx)->writeToConfigDocumentInTxn(
        opCtx, NamespaceString::kConfigsvrCollectionsNamespace, request, txnNumber);

    assertNumDocsMatchedEqualsExpected(request, res, /*expected=*/1);
}

// Runs changeMetadataFunc in a transaction. On the non-authoritative path, also bumps the
// placement version for each namespace in namespacesToBump so that participants learn about
// resharding state changes via shard-version refreshes. On the authoritative path, participants
// receive explicit commands instead, so the bump is skipped to avoid advancing the config server
// version ahead of the owning shard's authoritative catalog (which would cause it to reject the
// next chunk migration).
void runCoordinatorCatalogTxn(
    OperationContext* opCtx,
    ReshardingAuthoritativeMetadataAccessLevelEnum authoritativeLevel,
    std::vector<NamespaceString> namespacesToBump,
    unique_function<void(OperationContext*, TxnNumber)> changeMetadataFunc) {
    if (authoritativeLevel >= ReshardingAuthoritativeMetadataAccessLevelEnum::kWritesAllowed) {
        executeMetadataChangesInTxn(opCtx, std::move(changeMetadataFunc));
    } else {
        // TODO (SERVER-98118): remove once featureFlagAuthoritativeShardsDDL is last LTS.
        ShardingCatalogManager::get(opCtx)
            ->bumpMultipleCollectionPlacementVersionsAndChangeMetadataInTxn(
                opCtx,
                std::move(namespacesToBump),
                std::move(changeMetadataFunc),
                ShardingCatalogClient::writeConcernLocalHavingUpstreamWaiter());
    }
}
}  // namespace

void updateConfigCollectionsForOriginalNss(OperationContext* opCtx,
                                           const ReshardingCoordinatorDocument& coordinatorDoc,
                                           boost::optional<OID> newCollectionEpoch,
                                           boost::optional<Timestamp> newCollectionTimestamp,
                                           TxnNumber txnNumber) {
    if (coordinatorDoc.getState() == CoordinatorStateEnum::kCommitting) {
        invariant(newCollectionEpoch.has_value());
        issueConfigCollectionsUpdate(
            opCtx,
            coordinatorDoc.getSourceNss(),
            resharding::createReshardedCollectionEntryUpdate(
                opCtx, coordinatorDoc, *newCollectionEpoch, newCollectionTimestamp),
            txnNumber);
    }
}

/**
 * Creates reshardingFields.recipientFields for the resharding operation. Note: these should not
 * change once the operation has begun.
 */
TypeCollectionRecipientFields constructRecipientFields(
    const ReshardingCoordinatorDocument& coordinatorDoc) {
    std::vector<DonorShardFetchTimestamp> donorShards;

    for (const auto& donor : coordinatorDoc.getDonorShards()) {
        DonorShardFetchTimestamp donorFetchTimestamp(donor.getId());
        donorFetchTimestamp.setMinFetchTimestamp(donor.getMutableState().getMinFetchTimestamp());
        donorShards.push_back(std::move(donorFetchTimestamp));
    }

    TypeCollectionRecipientFields recipientFields(
        std::move(donorShards),
        coordinatorDoc.getSourceUUID(),
        coordinatorDoc.getSourceNss(),
        coordinatorDoc.getDemoMode()
            ? 0
            : resharding::gReshardingMinimumOperationDurationMillis.load());

    resharding::emplaceCloneTimestampIfExists(recipientFields, coordinatorDoc.getCloneTimestamp());
    resharding::emplaceApproxBytesToCopyIfExists(
        recipientFields, coordinatorDoc.getReshardingApproxCopySizeStruct());
    resharding::emplaceOplogBatchTaskCountIfExists(
        recipientFields, coordinatorDoc.getRecipientOplogBatchTaskCount());
    resharding::emplaceRelaxedIfExists(recipientFields, coordinatorDoc.getRelaxed());
    return recipientFields;
}

CollectionType createTempReshardingCollectionType(
    OperationContext* opCtx,
    const ReshardingCoordinatorDocument& coordinatorDoc,
    const ChunkVersion& chunkVersion,
    const BSONObj& collation,
    boost::optional<bool> isUnsplittable) {
    CollectionType collType(coordinatorDoc.getTempReshardingNss(),
                            chunkVersion.epoch(),
                            chunkVersion.getTimestamp(),
                            opCtx->getServiceContext()->getPreciseClockSource()->now(),
                            coordinatorDoc.getReshardingUUID(),
                            coordinatorDoc.getReshardingKey());
    collType.setDefaultCollation(collation);

    if (isUnsplittable.has_value() && isUnsplittable.get()) {
        collType.setUnsplittable(isUnsplittable.get());
    }

    auto provenance = coordinatorDoc.getCommonReshardingMetadata().getProvenance();

    // Block chunk operations on the temporary resharding collection until resharding completes.
    // unshardCollection and moveCollection produce unsplittable collections, which are not subject
    // to chunk operations.
    if (isOrdinaryReshardCollection(provenance) || isRewriteCollection(provenance)) {
        if (coordinatorDoc.getAuthoritativeMetadataAccessLevel() >=
            ReshardingAuthoritativeMetadataAccessLevelEnum::kWritesAllowed) {
            collType.setAllowChunkOperations(false);
        } else {
            collType.setAllowMigrations(false);
        }
    }

    return collType;
}

void removeChunkDocs(OperationContext* opCtx, const UUID& collUUID) {
    // Remove all chunk documents for the specified collUUID. We do not know how many chunk docs
    // currently exist, so cannot pass a value for expectedNumModified
    const auto chunksQuery = BSON(ChunkType::collectionUUID() << collUUID);
    const auto catalogClient = ShardingCatalogManager::get(opCtx)->localCatalogClient();

    uassertStatusOK(catalogClient->removeConfigDocuments(opCtx,
                                                         NamespaceString::kConfigsvrChunksNamespace,
                                                         chunksQuery,
                                                         resharding::kMajorityWriteConcern));
}

void writeDecisionPersistedState(OperationContext* opCtx,
                                 ReshardingMetrics* metrics,
                                 const ReshardingCoordinatorDocument& coordinatorDoc,
                                 OID newCollectionEpoch,
                                 Timestamp newCollectionTimestamp,
                                 const std::vector<ShardId>& reshardedCollectionPlacement,
                                 DecisionPreWriteCheck preWriteCheck) {

    // No need to bump originalNss version because its epoch will be changed.
    executeMetadataChangesInTxn(
        opCtx,
        [&metrics,
         &coordinatorDoc,
         &newCollectionEpoch,
         &newCollectionTimestamp,
         &reshardedCollectionPlacement,
         &preWriteCheck](OperationContext* opCtx, TxnNumber txnNumber) {
            if (preWriteCheck) {
                auto beforeDoc = ShardingCatalogManager::get(opCtx)->findOneConfigDocumentInTxn(
                    opCtx,
                    NamespaceString::kConfigReshardingOperationsNamespace,
                    txnNumber,
                    BSON(ReshardingCoordinatorDocument::kReshardingUUIDFieldName
                         << coordinatorDoc.getReshardingUUID()));
                uassert(
                    13840200,
                    str::stream()
                        << "Could not find the coordinator document for the resharding operation "
                        << coordinatorDoc.getReshardingUUID().toString(),
                    beforeDoc);
                preWriteCheck(opCtx,
                              txnNumber,
                              ReshardingCoordinatorDocument::parse(
                                  *beforeDoc, IDLParserContext("ReshardingCoordinatorDocument")));
            }

            // Update the config.reshardingOperations entry
            writeToCoordinatorStateNss(opCtx, metrics, coordinatorDoc, txnNumber);

            // Remove the config.collections entry for the temporary collection
            writeToConfigCollectionsForTempNss(
                opCtx, coordinatorDoc, boost::none, boost::none, boost::none, txnNumber);

            // Update the config.collections entry for the original namespace to reflect the new
            // shard key, new epoch, and new UUID
            updateConfigCollectionsForOriginalNss(
                opCtx, coordinatorDoc, newCollectionEpoch, newCollectionTimestamp, txnNumber);

            // Insert the list of recipient shard IDs (together with the new timestamp and UUID) as
            // the latest entry in config.placementHistory about the original namespace
            writeToConfigPlacementHistoryForOriginalNss(opCtx,
                                                        coordinatorDoc,
                                                        newCollectionTimestamp,
                                                        reshardedCollectionPlacement,
                                                        txnNumber);

            // Update the QueryAnalyzerDocument for the resharded collection with the new collection
            // UUID.
            updateQueryAnalyzerMetadata(opCtx, coordinatorDoc, txnNumber);

            // Delete all of the config.tags entries for the source collection namespace.
            const auto& sourceNss = coordinatorDoc.getSourceNss();
            const auto removeTagsQuery = BSON(TagsType::ns(
                NamespaceStringUtil::serialize(sourceNss, SerializationContext::stateDefault())));
            removeTagsDocs(opCtx, removeTagsQuery, txnNumber);

            // reshardCollection operates on the bucket namespace for viewful timeseries
            // collections, while updateZoneKeyRange and sh.addTagRange() store zones under the
            // user-facing namespace. Clean up any tags under the user-facing namespace to prevent
            // orphaned zone docs.
            if (sourceNss.isTimeseriesBucketsCollection()) {
                const auto viewNss = sourceNss.getTimeseriesViewNamespace();
                const auto removeViewNsTagsQuery = BSON(TagsType::ns(
                    NamespaceStringUtil::serialize(viewNss, SerializationContext::stateDefault())));
                removeTagsDocs(opCtx, removeViewNsTagsQuery, txnNumber);
            }

            // Update all of the config.tags entries for the temporary resharding namespace
            // to refer to the user collection namespace.
            updateTagsDocsForTempNss(opCtx, coordinatorDoc, txnNumber);
        });
}

void updateTagsDocsForTempNss(OperationContext* opCtx,
                              const ReshardingCoordinatorDocument& coordinatorDoc,
                              TxnNumber txnNumber) {
    auto hint = BSON("ns" << 1 << "min" << 1);
    auto tagsRequest = BatchedCommandRequest::buildUpdateOp(
        TagsType::ConfigNS,
        BSON(TagsType::ns(
            NamespaceStringUtil::serialize(coordinatorDoc.getTempReshardingNss(),
                                           SerializationContext::stateDefault()))),  // query
        BSON("$set" << BSON("ns" << NamespaceStringUtil::serialize(
                                coordinatorDoc.getSourceNss(),
                                SerializationContext::stateDefault()))),  // update
        false,                                                            // upsert
        true,                                                             // multi
        /*hint=*/hint);

    // Update the 'ns' field to be the original collection namespace for all tags documents that
    // currently have 'ns' as the temporary collection namespace.
    auto tagsRes = ShardingCatalogManager::get(opCtx)->writeToConfigDocumentInTxn(
        opCtx, TagsType::ConfigNS, tagsRequest, txnNumber);
}

void insertCoordDocAndChangeOrigCollEntry(OperationContext* opCtx,
                                          ReshardingMetrics* metrics,
                                          const ReshardingCoordinatorDocument& coordinatorDoc) {
    runCoordinatorCatalogTxn(
        opCtx,
        coordinatorDoc.getAuthoritativeMetadataAccessLevel(),
        {coordinatorDoc.getSourceNss()},
        [&](OperationContext* opCtx, TxnNumber txnNumber) {
            auto doc = ShardingCatalogManager::get(opCtx)->findOneConfigDocumentInTxn(
                opCtx,
                NamespaceString::kConfigsvrCollectionsNamespace,
                txnNumber,
                BSON(CollectionType::kNssFieldName << NamespaceStringUtil::serialize(
                         coordinatorDoc.getSourceNss(), SerializationContext::stateDefault())));

            uassert(5808200,
                    str::stream() << "config.collection entry not found for "
                                  << coordinatorDoc.getSourceNss().toStringForErrorMsg(),
                    doc);

            CollectionType configCollDoc(*doc);
            uassert(5808201,
                    str::stream() << "collection " << CollectionType::kAllowMigrationsFieldName
                                  << " setting is already set to false",
                    configCollDoc.getAllowMigrations());
            uassert(13050500,
                    str::stream() << "collection " << CollectionType::kAllowChunkOperationsFieldName
                                  << " setting is already set to false",
                    configCollDoc.getAllowChunkOperations());

            // Insert the coordinator document to config.reshardingOperations.
            writeToCoordinatorStateNss(opCtx, metrics, coordinatorDoc, txnNumber);
        });
}

void writeParticipantShardsAndTempCollInfo(OperationContext* opCtx,
                                           ReshardingMetrics* metrics,
                                           const ReshardingCoordinatorDocument& coordinatorDoc,
                                           PhaseTransitionFn phaseTransitionFn,
                                           std::vector<ChunkType> initialChunks,
                                           std::vector<ReshardingZoneType> zones,
                                           boost::optional<bool> isUnsplittable) {
    const auto tagsQuery = BSON(TagsType::ns(NamespaceStringUtil::serialize(
        coordinatorDoc.getTempReshardingNss(), SerializationContext::stateDefault())));

    removeChunkAndTagsDocs(opCtx, tagsQuery, coordinatorDoc.getReshardingUUID());
    insertChunksForTempNss(opCtx, initialChunks);

    // Zones need to be setup before the coordinator document is updated for idempotency.
    setupZonesForTempNss(opCtx,
                         coordinatorDoc.getTempReshardingNss(),
                         ShardKeyPattern(coordinatorDoc.getReshardingKey()),
                         zones);

    runCoordinatorCatalogTxn(opCtx,
                             coordinatorDoc.getAuthoritativeMetadataAccessLevel(),
                             {coordinatorDoc.getSourceNss()},
                             [&](OperationContext* opCtx, TxnNumber txnNumber) {
                                 // Update on-disk state to reflect latest state transition.
                                 ReshardingCoordinatorDocument updatedCoordinatorDoc =
                                     phaseTransitionFn(opCtx, txnNumber);

                                 // Insert the config.collections entry for the temporary resharding
                                 // collection. The chunks all have the same epoch, so picking the
                                 // last chunk here is arbitrary.
                                 invariant(initialChunks.size() != 0);
                                 auto chunkVersion = initialChunks.back().getVersion();
                                 writeToConfigCollectionsForTempNss(opCtx,
                                                                    updatedCoordinatorDoc,
                                                                    chunkVersion,
                                                                    CollationSpec::kSimpleSpec,
                                                                    isUnsplittable,
                                                                    txnNumber);
                             });
}

void writeStateTransitionAndCatalogUpdatesThenBumpCollectionPlacementVersions(
    OperationContext* opCtx,
    ReshardingMetrics* metrics,
    const ReshardingCoordinatorDocument& coordinatorDoc,
    boost::optional<PhaseTransitionFn> phaseTransitionFn) {
    // Run updates to config.reshardingOperations and config.collections in a transaction
    auto nextState = coordinatorDoc.getState();

    std::vector<NamespaceString> collNames = {coordinatorDoc.getSourceNss()};
    if (nextState < CoordinatorStateEnum::kCommitting) {
        collNames.emplace_back(coordinatorDoc.getTempReshardingNss());
    }

    runCoordinatorCatalogTxn(
        opCtx,
        coordinatorDoc.getAuthoritativeMetadataAccessLevel(),
        std::move(collNames),
        [&](OperationContext* opCtx, TxnNumber txnNumber) {
            // Update the config.reshardingOperations entry

            // TODO SERVER-103243 - once this ticket is done we can remove if statement and
            // directly call the phase transition function.
            ReshardingCoordinatorDocument updatedCoordinatorDoc = coordinatorDoc;
            if (phaseTransitionFn) {
                updatedCoordinatorDoc = (*phaseTransitionFn)(opCtx, txnNumber);
            } else {
                writeToCoordinatorStateNss(opCtx, metrics, coordinatorDoc, txnNumber);
            }

            // Update the config.collections entry for the temporary resharding collection. If
            // we've already successfully committed that the operation will succeed, we've
            // removed the entry for the temporary collection and updated the entry with
            // original namespace to have the new shard key, UUID, and epoch.
            if (nextState < CoordinatorStateEnum::kCommitting) {
                writeToConfigCollectionsForTempNss(
                    opCtx, updatedCoordinatorDoc, boost::none, boost::none, boost::none, txnNumber);
            }
        });
}

CoordinatorCleanupOutcome removeOrQuiesceCoordinatorDocAndRemoveReshardingFields(
    OperationContext* opCtx,
    ReshardingMetrics* metrics,
    const ReshardingCoordinatorDocument& coordinatorDoc,
    boost::optional<Status> abortReason) {
    // If the coordinator needs to abort and isn't in kInitializing, additional collections need to
    // be cleaned up in the final transaction. Otherwise, cleanup for abort and success are the
    // same.
    const bool wasDecisionPersisted =
        coordinatorDoc.getState() >= CoordinatorStateEnum::kCommitting;
    invariant((wasDecisionPersisted && !abortReason) || abortReason);

    if (coordinatorDoc.getState() > CoordinatorStateEnum::kQuiesced) {
        return {boost::none, coordinatorDoc};
    }

    const auto tagsQuery = BSON(TagsType::ns(NamespaceStringUtil::serialize(
        coordinatorDoc.getTempReshardingNss(), SerializationContext::stateDefault())));
    // Once the decision has been persisted, the coordinator would have modified the
    // config.chunks and config.collections entry. This means that the UUID of the
    // non-temp collection is now the UUID of what was previously the UUID of the temp
    // collection. So don't try to call remove as it will end up removing the metadata
    // for the real collection.
    if (!wasDecisionPersisted) {
        const auto catalogClient = ShardingCatalogManager::get(opCtx)->localCatalogClient();

        uassertStatusOK(catalogClient->removeConfigDocuments(
            opCtx,
            NamespaceString::kConfigsvrCollectionsNamespace,
            BSON(CollectionType::kNssFieldName << NamespaceStringUtil::serialize(
                     coordinatorDoc.getTempReshardingNss(), SerializationContext::stateDefault())),
            resharding::kMajorityWriteConcern));

        removeChunkAndTagsDocs(opCtx, tagsQuery, coordinatorDoc.getReshardingUUID());
    }
    CoordinatorCleanupOutcome outcome;
    runCoordinatorCatalogTxn(
        opCtx,
        coordinatorDoc.getAuthoritativeMetadataAccessLevel(),
        {coordinatorDoc.getSourceNss()},
        [&](OperationContext* opCtx, TxnNumber txnNumber) {
            auto durableDoc = ShardingCatalogManager::get(opCtx)->findOneConfigDocumentInTxn(
                opCtx,
                NamespaceString::kConfigReshardingOperationsNamespace,
                txnNumber,
                BSON(ReshardingCoordinatorDocument::kReshardingUUIDFieldName
                     << coordinatorDoc.getReshardingUUID()));
            outcome.before = durableDoc
                ? boost::optional<ReshardingCoordinatorDocument>(
                      ReshardingCoordinatorDocument::parse(
                          *durableDoc, IDLParserContext("ReshardingCoordinatorDocument")))
                : boost::none;

            auto updatedCoordinatorDoc = outcome.before.value_or(coordinatorDoc);
            // If a user resharding ID was provided, move the coordinator doc to "quiesced" rather
            // than "done".
            const auto nextState = updatedCoordinatorDoc.getUserReshardingUUID()
                ? CoordinatorStateEnum::kQuiesced
                : CoordinatorStateEnum::kDone;
            updatedCoordinatorDoc.setState(nextState);
            if (nextState == CoordinatorStateEnum::kQuiesced) {
                updatedCoordinatorDoc.setQuiescePeriodEnd(
                    opCtx->fastClockSource().now() +
                    Milliseconds(resharding::gReshardingCoordinatorQuiescePeriodMillis.load()));
            }
            emplaceTruncatedAbortReasonIfExists(updatedCoordinatorDoc, abortReason);

            // Remove entry for this resharding operation from config.reshardingOperations
            writeToCoordinatorStateNss(opCtx, metrics, updatedCoordinatorDoc, txnNumber);

            outcome.after = std::move(updatedCoordinatorDoc);
        });

    metrics->onStateTransition(outcome.before.value_or(coordinatorDoc).getState(),
                               outcome.after.getState());
    return outcome;
}

void readCoordinatorCatalog(OperationContext* opCtx,
                            const CommonReshardingMetadata& metadata,
                            CoordinatorTransitionFacts* facts) {
    DBDirectClient client(opCtx);
    const auto findCollection =
        [&client](const NamespaceString& nss) -> boost::optional<CollectionType> {
        auto doc =
            client.findOne(NamespaceString::kConfigsvrCollectionsNamespace,
                           BSON(CollectionType::kNssFieldName << NamespaceStringUtil::serialize(
                                    nss, SerializationContext::stateDefault())));
        if (doc.isEmpty()) {
            return boost::none;
        }
        return CollectionType(doc);
    };

    facts->originalColl = findCollection(metadata.getSourceNss());
    facts->tempColl = findCollection(metadata.getTempReshardingNss());
    facts->tempChunksExist =
        !client
             .findOne(NamespaceString::kConfigsvrChunksNamespace,
                      BSON(ChunkType::collectionUUID() << metadata.getReshardingUUID()))
             .isEmpty();
    facts->sourceChunksExist =
        !client
             .findOne(NamespaceString::kConfigsvrChunksNamespace,
                      BSON(ChunkType::collectionUUID() << metadata.getSourceUUID()))
             .isEmpty();
    facts->tempTagsCount = client.count(
        NamespaceString::kConfigsvrTagsNamespace,
        BSON(TagsType::ns() << NamespaceStringUtil::serialize(
                 metadata.getTempReshardingNss(), SerializationContext::stateDefault())));
}

void writeToCoordinatorStateNss(OperationContext* opCtx,
                                ReshardingMetrics* metrics,
                                const ReshardingCoordinatorDocument& coordinatorDoc,
                                TxnNumber txnNumber) {
    Date_t timestamp = resharding::getCurrentTime();
    auto nextState = coordinatorDoc.getState();

    // We only need to check one donorShardEntry for 'documentsToCopy' because it will either be set
    // on all entries or on none of them.
    auto shouldUpdateDonorShardEntriesDocumentsToCopy =
        nextState == CoordinatorStateEnum::kCloning &&
        coordinatorDoc.getDonorShards().front().getDocumentsToCopy();

    // We only need to check one donorShardEntry for 'documentsFinal' because it will either be set
    // on all entries or on none of them.
    auto shouldUpdateDonorShardEntriesDocumentsFinal =
        nextState == CoordinatorStateEnum::kBlockingWrites &&
        coordinatorDoc.getDonorShards().front().getDocumentsFinal();

    BatchedCommandRequest request([&] {
        switch (nextState) {
            case CoordinatorStateEnum::kInitializing:
                // Insert the new coordinator document.
                return BatchedCommandRequest::buildInsertOp(
                    NamespaceString::kConfigReshardingOperationsNamespace,
                    std::vector<BSONObj>{coordinatorDoc.toBSON()});
            case CoordinatorStateEnum::kDone:
                // Remove the coordinator document.
                return BatchedCommandRequest::buildDeleteOp(
                    NamespaceString::kConfigReshardingOperationsNamespace,
                    BSON("_id" << coordinatorDoc.getReshardingUUID()),  // query
                    /*multiDelete=*/false);
            default: {
                // Partially update the coordinator document.
                BSONObjBuilder updateBuilder;
                {
                    BSONObjBuilder setBuilder(updateBuilder.subobjStart("$set"));

                    // Always update the state field.
                    setBuilder.append(ReshardingCoordinatorDocument::kStateFieldName,
                                      idl::serialize(coordinatorDoc.getState()));

                    if (auto cloneTimestamp = coordinatorDoc.getCloneTimestamp()) {
                        // If the cloneTimestamp exists, include it in the update.
                        setBuilder.append(ReshardingCoordinatorDocument::kCloneTimestampFieldName,
                                          *cloneTimestamp);
                    }

                    if (auto abortReason = coordinatorDoc.getAbortReason()) {
                        // If the abortReason exists, include it in the update.
                        setBuilder.append(ReshardingCoordinatorDocument::kAbortReasonFieldName,
                                          *abortReason);
                    }

                    if (auto approxBytesToCopy = coordinatorDoc.getApproxBytesToCopy()) {
                        // If the approxBytesToCopy exists, include it in the update.
                        setBuilder.append(
                            ReshardingCoordinatorDocument::kApproxBytesToCopyFieldName,
                            *approxBytesToCopy);
                    }

                    if (auto approxDocumentsToCopy = coordinatorDoc.getApproxDocumentsToCopy()) {
                        // If the approxDocumentsToCopy exists, include it in the update.
                        setBuilder.append(
                            ReshardingCoordinatorDocument::kApproxDocumentsToCopyFieldName,
                            *approxDocumentsToCopy);
                    }

                    if (auto quiescePeriodEnd = coordinatorDoc.getQuiescePeriodEnd()) {
                        // If the quiescePeriodEnd exists, include it in the update.
                        setBuilder.append(ReshardingCoordinatorDocument::kQuiescePeriodEndFieldName,
                                          *quiescePeriodEnd);
                    }

                    if (auto criticalSectionExpiresAt =
                            coordinatorDoc.getCriticalSectionExpiresAt()) {
                        // If the criticalSectionExpiresAt exists, include it in the update.
                        setBuilder.append(
                            ReshardingCoordinatorDocument::kCriticalSectionExpiresAtFieldName,
                            *criticalSectionExpiresAt);
                    }

                    buildStateDocumentMetricsForUpdate(setBuilder, nextState, timestamp);

                    if (nextState == CoordinatorStateEnum::kPreparingToDonate) {
                        appendShardEntriesToSetBuilder(coordinatorDoc, setBuilder);
                        setBuilder.doneFast();
                        unsetInitializingFields(updateBuilder);
                    }

                    if (shouldUpdateDonorShardEntriesDocumentsToCopy ||
                        shouldUpdateDonorShardEntriesDocumentsFinal) {
                        appendDonorShardEntriesToSetBuilder(coordinatorDoc, setBuilder);
                        setBuilder.doneFast();
                    }
                }

                return BatchedCommandRequest::buildUpdateOp(
                    NamespaceString::kConfigReshardingOperationsNamespace,
                    BSON("_id" << coordinatorDoc.getReshardingUUID()),
                    updateBuilder.obj(),
                    false,  // upsert
                    /*multi=*/false);
            }
        }
    }());

    auto res = ShardingCatalogManager::get(opCtx)->writeToConfigDocumentInTxn(
        opCtx, NamespaceString::kConfigReshardingOperationsNamespace, request, txnNumber);

    assertResultIsValidForUpdatesAndDeletes(request, res);

    // We don't have metrics when moving from quiescing to done and when we are in the cloning state
    // or blocking state and are updating the donor shard entries.
    invariant(metrics || shouldUpdateDonorShardEntriesDocumentsToCopy ||
              shouldUpdateDonorShardEntriesDocumentsFinal ||
              (nextState == CoordinatorStateEnum::kDone));
    if (metrics) {
        setMeticsAfterWrite(metrics, nextState, timestamp);
    }
}

/**
 * Executes metadata changes in a transaction without bumping the collection placement version.
 */
void executeMetadataChangesInTxn(
    OperationContext* opCtx,
    unique_function<void(OperationContext*, TxnNumber)> changeMetadataFunc) {
    ShardingCatalogManager::withTransaction(
        opCtx,
        NamespaceString::kConfigReshardingOperationsNamespace,
        std::move(changeMetadataFunc),
        ShardingCatalogClient::writeConcernLocalHavingUpstreamWaiter());
}

ShardOwnership computeRecipientChunkOwnership(OperationContext* opCtx,
                                              const ReshardingCoordinatorDocument& coordinatorDoc) {
    const auto cm =
        uassertStatusOK(RoutingInformationCache::get(opCtx)->getCollectionPlacementInfoWithRefresh(
            opCtx, coordinatorDoc.getTempReshardingNss()));
    std::set<ShardId> shardsOwningChunks;
    cm.getAllShardIds(&shardsOwningChunks);

    auto recipientShardIds =
        resharding::extractShardIdsFromParticipantEntries(coordinatorDoc.getRecipientShards());

    std::set<ShardId> shardsNotOwningChunks;
    std::copy_if(recipientShardIds.begin(),
                 recipientShardIds.end(),
                 std::inserter(shardsNotOwningChunks, shardsNotOwningChunks.end()),
                 [&shardsOwningChunks](const ShardId& shard) {
                     return !shardsOwningChunks.contains(shard);
                 });

    invariant(recipientShardIds.size() == shardsOwningChunks.size() + shardsNotOwningChunks.size());

    return ShardOwnership{shardsOwningChunks, shardsNotOwningChunks};
}

void assertResultIsValidForUpdatesAndDeletes(const BatchedCommandRequest& request,
                                             const BSONObj& result) {
    if (request.getBatchType() == BatchedCommandRequest::BatchType_Delete) {
        auto numDocsMatched = result.getIntField("n");
        uassert(10541700,
                str::stream() << "Expected to match 0 or 1 docs, but matched " << numDocsMatched
                              << " for delete request " << request.toString(),
                0 == numDocsMatched || 1 == numDocsMatched);
    } else if (request.getBatchType() == BatchedCommandRequest::BatchType_Update) {
        assertNumDocsMatchedEqualsExpected(request, result, 1);
    }
}

boost::optional<BatchedCommandRequest> createTempCollectionLifecycleRequest(
    OperationContext* opCtx,
    const ReshardingCoordinatorDocument& coordinatorDoc,
    boost::optional<ChunkVersion> chunkVersion,
    boost::optional<const BSONObj&> collation,
    boost::optional<bool> isUnsplittable) {
    switch (coordinatorDoc.getState()) {
        case CoordinatorStateEnum::kPreparingToDonate: {
            // Insert new entry for the temporary nss into config.collections.
            auto collType = resharding::createTempReshardingCollectionType(
                opCtx, coordinatorDoc, chunkVersion.value(), collation.value(), isUnsplittable);
            return BatchedCommandRequest::buildInsertOp(
                NamespaceString::kConfigsvrCollectionsNamespace,
                std::vector<BSONObj>{collType.toBSON()});
        }
        case CoordinatorStateEnum::kCommitting:
            // Remove the entry for the temporary nss.
            return BatchedCommandRequest::buildDeleteOp(
                NamespaceString::kConfigsvrCollectionsNamespace,
                BSON(CollectionType::kNssFieldName
                     << NamespaceStringUtil::serialize(coordinatorDoc.getTempReshardingNss(),
                                                       SerializationContext::stateDefault())),
                /*multiDelete=*/false);
        default:
            return boost::none;
    }
}

void writeToConfigCollectionsForTempNss(OperationContext* opCtx,
                                        const ReshardingCoordinatorDocument& coordinatorDoc,
                                        boost::optional<ChunkVersion> chunkVersion,
                                        boost::optional<const BSONObj&> collation,
                                        boost::optional<bool> isUnsplittable,
                                        TxnNumber txnNumber) {
    auto runRequest = [&](const BatchedCommandRequest& request) {
        auto res = ShardingCatalogManager::get(opCtx)->writeToConfigDocumentInTxn(
            opCtx, NamespaceString::kConfigsvrCollectionsNamespace, request, txnNumber);
        assertResultIsValidForUpdatesAndDeletes(request, res);
    };

    if (auto lifecycleRequest = createTempCollectionLifecycleRequest(
            opCtx, coordinatorDoc, chunkVersion, collation, isUnsplittable)) {
        runRequest(*lifecycleRequest);
    }
}

boost::optional<UUID> tryRetrieveReshardingUUID(const NamespaceString& ns) {
    if (auto op = LocalReshardingOperationsRegistry::get().getOperation(ns)) {
        return op->metadata.getReshardingUUID();
    }

    return boost::none;
}

UUID retrieveReshardingUUID(const NamespaceString& ns) {
    auto reshardingUUID = tryRetrieveReshardingUUID(ns);

    uassert(ErrorCodes::NoSuchReshardCollection,
            "Could not find resharding-related metadata that matches the given namespace",
            reshardingUUID);
    return *reshardingUUID;
}

NamespaceString resolveReshardingSourceNss(OperationContext* opCtx, const NamespaceString& ns) {
    if (ns.isTimeseriesBucketsCollection()) {
        return ns;
    }

    auto bucketNss = ns.makeTimeseriesBucketsNamespace();
    if (sharding_util::isTrackedTimeseries(opCtx, bucketNss)) {
        return bucketNss;
    }
    return ns;
}

Date_t computeVerificationDeadline(const ReshardingCoordinatorDocument& coordinatorDoc,
                                   Date_t reachedStrictConsistencyTime) {
    auto criticalSectionExpiresAt = coordinatorDoc.getCriticalSectionExpiresAt();
    tassert(12178801,
            "Expected criticalSectionExpiresAt to be set when computing the verification deadline; "
            "the coordinator only launches the delta collectors after engaging the critical "
            "section",
            criticalSectionExpiresAt.has_value());
    const auto percent = gReshardingVerificationDeltaWaitRemainingCriticalSectionPercent.load();
    const int64_t remainingMs =
        durationCount<Milliseconds>(*criticalSectionExpiresAt - reachedStrictConsistencyTime);
    const int64_t timeoutMs = (remainingMs > 0 ? remainingMs : 0) * percent / 100;
    return reachedStrictConsistencyTime + Milliseconds(timeoutMs);
}

}  // namespace resharding
}  // namespace mongo
