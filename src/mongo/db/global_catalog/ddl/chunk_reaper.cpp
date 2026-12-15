// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/global_catalog/ddl/chunk_reaper.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/client/dbclient_cursor.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/global_catalog/ddl/sharding_catalog_manager.h"
#include "mongo/db/global_catalog/type_chunk.h"
#include "mongo/db/global_catalog/type_collection.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/pipeline/aggregate_command_gen.h"
#include "mongo/db/server_options.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/db/sharding_environment/sharding_feature_flags_gen.h"
#include "mongo/db/sharding_environment/sharding_runtime_d_params_gen.h"
#include "mongo/db/topology/sharding_state.h"
#include "mongo/db/topology/vector_clock/vector_clock.h"
#include "mongo/db/version_context.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/decorable.h"
#include "mongo/util/duration.h"

#include <memory>
#include <string>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kSharding

namespace mongo {
namespace {

const auto chunkReaperDecorator = ServiceContext::declareDecoration<ChunkReaper>();

/**
 * Returns the filter that matches the chunks that can be reaped as of 'cutTimestamp', across all
 * collections: the ones that this shard stopped owning before 'cutTimestamp'.
 *
 * Chunks without 'onCurrentShardSince' are also matched so that they can be reported: they are not
 * supposed to exist, and it is unknown when this shard stopped owning them.
 */
BSONObj makeReapableChunksFilter(const ShardId& shardId, Timestamp cutTimestamp) {
    return BSON(ChunkType::shard.name()
                << BSON("$ne" << shardId.toString()) << "$or"
                << BSON_ARRAY(
                       BSON(ChunkType::onCurrentShardSince.name() << BSON("$lt" << cutTimestamp))
                       << BSON(ChunkType::onCurrentShardSince.name() << BSON("$exists" << false))));
}

}  // namespace

const ReplicaSetAwareServiceRegistry::Registerer<ChunkReaper> chunkReaperRegistryRegisterer(
    "ChunkReaper", {"ShardingInitializationMongoDRegistry"});

ChunkReaper* ChunkReaper::get(ServiceContext* serviceContext) {
    return &chunkReaperDecorator(serviceContext);
}

ChunkReaper* ChunkReaper::get(OperationContext* opCtx) {
    return get(opCtx->getServiceContext());
}

void ChunkReaper::runOnce_forTest(OperationContext* opCtx) {
    runOnce(opCtx);
}

void ChunkReaper::runOnce(OperationContext* opCtx) {
    if (!feature_flags::gChunkReaper.isEnabled(
            VersionContext::getDecoration(opCtx),
            serverGlobalParams.featureCompatibility.acquireFCVSnapshot())) {
        LOGV2_DEBUG(14038502, 1, "Skipping ChunkReaper round: feature flag is disabled");
        return;
    }

    // A shard server that hasn't been added to a cluster yet doesn't know its shard id.
    if (!ShardingState::get(opCtx)->enabled()) {
        LOGV2_DEBUG(
            14038508, 1, "Skipping ChunkReaper round: the sharding state is not initialized");
        return;
    }

    const auto historyWindowSecs = ShardingCatalogManager::getHistoryWindowInSeconds();
    const auto vectorClockTime = VectorClock::get(opCtx)->getTime();
    const auto clusterTimeSecs = vectorClockTime.clusterTime().asTimestamp().getSecs();
    if (clusterTimeSecs <= historyWindowSecs) {
        LOGV2_DEBUG(14038503,
                    1,
                    "ChunkReaper: nothing to reap, the cluster time is within the history window");
        return;
    }

    // Chunks that this shard stopped owning before this timestamp are no longer reachable by PIT
    // queries.
    const Timestamp cutTimestamp(clusterTimeSecs - historyWindowSecs, 0);

    int remainingChunksToReap = chunkReaperBatchSize.load();
    int numReapedChunks = 0;
    Status firstError = Status::OK();
    for (const auto& [nss, uuid] : _findCollectionsWithChunksToReap(opCtx, cutTimestamp)) {
        if (remainingChunksToReap <= 0) {
            break;
        }
        opCtx->checkForInterrupt();

        try {
            const auto numReapedCollectionChunks =
                _reapCollectionChunks(opCtx, nss, uuid, cutTimestamp, remainingChunksToReap);
            remainingChunksToReap -= numReapedCollectionChunks;
            numReapedChunks += numReapedCollectionChunks;
        } catch (const DBException& ex) {
            // Move on to the remaining collections, so that a collection whose chunks can't be
            // reaped doesn't prevent reaping the others.
            LOGV2_WARNING(14038504,
                          "ChunkReaper: failed to reap the chunks of a collection",
                          logAttrs(nss),
                          "collectionUuid"_attr = uuid,
                          "error"_attr = redact(ex.toStatus()));
            opCtx->checkForInterrupt();
            if (firstError.isOK()) {
                firstError = ex.toStatus();
            }
        }
    }

    if (numReapedChunks == 0) {
        LOGV2_DEBUG(14038505, 1, "ChunkReaper: nothing to reap");
    }

    uassertStatusOK(firstError);
}

std::vector<std::pair<NamespaceString, UUID>> ChunkReaper::_findCollectionsWithChunksToReap(
    OperationContext* opCtx, Timestamp cutTimestamp) {
    std::vector<BSONObj> pipeline;
    pipeline.emplace_back(BSON(
        "$match" << makeReapableChunksFilter(ShardingState::get(opCtx)->shardId(), cutTimestamp)));
    pipeline.emplace_back(
        BSON("$group" << BSON("_id" << "$" + std::string{ChunkType::collectionUUID.name()})));
    // Chunks of collections without a document in the shard catalog are not supposed to exist, so
    // they are ignored ('$unwind' drops the collections without a match).
    pipeline.emplace_back(BSON(
        "$lookup" << BSON("from" << NamespaceString::kConfigShardCatalogCollectionsNamespace.coll()
                                 << "localField" << "_id"
                                 << "foreignField" << CollectionType::kUuidFieldName << "as"
                                 << "collection")));
    pipeline.emplace_back(BSON("$unwind" << "$collection"));
    pipeline.emplace_back(BSON("$replaceRoot" << BSON("newRoot" << "$collection")));
    pipeline.emplace_back(BSON("$project" << BSON(CollectionType::kNssFieldName
                                                  << 1 << CollectionType::kUuidFieldName << 1)));

    AggregateCommandRequest aggRequest(NamespaceString::kConfigShardCatalogChunksNamespace,
                                       std::move(pipeline));

    DBDirectClient client(opCtx);
    auto cursor = uassertStatusOK(DBClientCursor::fromAggregationRequest(
        &client, aggRequest, /*secondaryOk=*/false, /*useExhaust=*/false));

    std::vector<std::pair<NamespaceString, UUID>> collections;
    while (cursor->more()) {
        const auto doc = cursor->next();
        collections.emplace_back(
            NamespaceStringUtil::deserialize(boost::none,
                                             doc[CollectionType::kNssFieldName].str(),
                                             SerializationContext::stateDefault()),
            uassertStatusOK(UUID::parse(doc[CollectionType::kUuidFieldName])));
    }
    return collections;
}

int ChunkReaper::_reapCollectionChunks(OperationContext* opCtx,
                                       const NamespaceString& nss,
                                       const UUID& uuid,
                                       Timestamp cutTimestamp,
                                       int maxChunksToReap) {
    // TODO (SERVER-140386): Reap the chunks of the collection with a ChunkReaperCoordinator.
    LOGV2_DEBUG(14038506,
                2,
                "ChunkReaper: found a collection with chunks to reap",
                logAttrs(nss),
                "collectionUuid"_attr = uuid,
                "cutTimestamp"_attr = cutTimestamp,
                "maxChunksToReap"_attr = maxChunksToReap);
    return 0;
}

void ChunkReaper::runOnce(Client* client) {
    auto opCtxHolder = client->makeOperationContext();
    try {
        runOnce(opCtxHolder.get());
    } catch (const DBException& ex) {
        LOGV2_WARNING(14038507, "ChunkReaper: round failed", "error"_attr = ex.toStatus());
    }
}

void ChunkReaper::onStepUpComplete(OperationContext* opCtx, long long term) {
    _start(opCtx);
}

void ChunkReaper::onStepDown() {
    _stop();
}

void ChunkReaper::onShutdown() {
    _stop();
}

void ChunkReaper::_start(OperationContext* opCtx) {
    LOGV2(14038500, "Starting ChunkReaper");
    std::lock_guard<std::mutex> scopedLock(_mutex);

    if (_anchor.isValid()) {
        return;
    }

    auto periodicRunner = opCtx->getServiceContext()->getPeriodicRunner();
    invariant(periodicRunner);

    PeriodicRunner::PeriodicJob chunkReaperJob(
        "ChunkReaperJob",
        [this](Client* client) {
            runOnce(client);

            // Pick up runtime changes to the interval.
            const Seconds interval{chunkReaperIntervalSecs.load()};
            if (_anchor.getPeriod() != interval) {
                _anchor.setPeriod(interval);
            }
        },
        Seconds{chunkReaperIntervalSecs.load()},
        true);

    _anchor = periodicRunner->makeJob(std::move(chunkReaperJob));
    _anchor.start();
}

void ChunkReaper::_stop() {
    LOGV2(14038501, "Stopping ChunkReaper");
    std::lock_guard<std::mutex> scopedLock(_mutex);

    if (_anchor.isValid()) {
        _anchor.stop();
        _anchor.detach();
    }
}

}  // namespace mongo
