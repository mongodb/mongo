// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/shard_role/shard_catalog/commit_collection_metadata_locally.h"

#include "mongo/db/admission/execution_control/execution_admission_context.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/generic_argument_util.h"
#include "mongo/db/global_catalog/chunk_manager.h"
#include "mongo/db/global_catalog/type_chunk.h"
#include "mongo/db/global_catalog/type_collection.h"
#include "mongo/db/op_observer/op_observer.h"
#include "mongo/db/query/collation/collator_factory_interface.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/query/write_ops/write_ops.h"
#include "mongo/db/query/write_ops/write_ops_parsers.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/collection_metadata.h"
#include "mongo/db/shard_role/shard_catalog/collection_sharding_runtime.h"
#include "mongo/db/shard_role/shard_catalog/operation_sharding_state.h"
#include "mongo/db/shard_role/shard_catalog/type_oplog_catalog_metadata_gen.h"
#include "mongo/db/sharding_environment/grid.h"
#include "mongo/db/sharding_environment/sharding_feature_flags_gen.h"
#include "mongo/db/sharding_environment/sharding_statistics.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/db/topology/sharding_state.h"
#include "mongo/db/version_context.h"
#include "mongo/db/versioning_protocol/chunk_version.h"
#include "mongo/db/versioning_protocol/shard_version_factory.h"
#include "mongo/db/versioning_protocol/stale_exception.h"
#include "mongo/logv2/log.h"

#include <algorithm>
#include <set>

#include <fmt/format.h>


#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kSharding

namespace mongo {
namespace shard_catalog_commit {
namespace {

// Max chunks sent to secondaries in one UpdateCollectionMetadata oplog entry. Bigger changes
// invalidate all metadata instead.
constexpr size_t kMaxChangedChunksInDeltaOplogEntry = 100;
constexpr int kMaxUpdateCollectionMetadataOplogEntryObjectSizeBytes = BSONObjMaxUserSize;

std::string serializeNss(const NamespaceString& nss) {
    return NamespaceStringUtil::serialize(nss, SerializationContext::stateDefault());
}

CollectionType fetchCollection(OperationContext* opCtx, const NamespaceString& nss) {
    auto catalogClient = Grid::get(opCtx)->catalogClient();
    auto coll = catalogClient->getCollection(opCtx, nss);
    return coll;
}

std::vector<ChunkType> fetchChunks(OperationContext* opCtx,
                                   const NamespaceString& nss,
                                   const CollectionType& coll,
                                   const boost::optional<ShardId>& shardId,
                                   const boost::optional<int>& limit = boost::none) {
    auto catalogClient = Grid::get(opCtx)->catalogClient();

    BSONObjBuilder filter;
    filter << ChunkType::collectionUUID() << coll.getUuid();
    if (shardId) {
        filter.append("$or",
                      BSON_ARRAY(BSON(ChunkType::shard(shardId->toString()))
                                 << BSON("history.shard" << shardId->toString())));
    }

    auto chunksStatus = catalogClient->getChunks(opCtx,
                                                 filter.obj(),
                                                 /*sort=*/BSON(ChunkType::min() << 1),
                                                 limit,
                                                 nullptr,
                                                 coll.getEpoch(),
                                                 coll.getTimestamp(),
                                                 repl::ReadConcernArgs::kSnapshot);
    uassertStatusOK(chunksStatus.getStatus());

    return chunksStatus.getValue();
}

std::vector<ChunkType> fetchOwnedChunks(OperationContext* opCtx,
                                        const NamespaceString& nss,
                                        const CollectionType& coll,
                                        const boost::optional<int>& limit = boost::none) {
    return fetchChunks(opCtx, nss, coll, ShardingState::get(opCtx)->shardId(), limit);
}

bool doesShardOwnChunks(OperationContext* opCtx,
                        const NamespaceString& nss,
                        const CollectionType& coll) {
    const auto chunkList = fetchOwnedChunks(opCtx, nss, coll, 1);
    return !chunkList.empty();
}

bool doesShardOwnChunks(OperationContext* opCtx, const NamespaceString& nss) {
    const auto coll = fetchCollection(opCtx, nss);
    return doesShardOwnChunks(opCtx, nss, coll);
}

std::vector<ChunkType> fetchLocalOwnedChunks(OperationContext* opCtx, const CollectionType& coll) {
    DBDirectClient client(opCtx);

    FindCommandRequest findCmd(NamespaceString::kConfigShardCatalogChunksNamespace);
    findCmd.setFilter(BSON(ChunkType::collectionUUID() << coll.getUuid()));
    findCmd.setSort(BSON(ChunkType::min() << 1));
    auto cursor = client.find(std::move(findCmd));

    std::vector<ChunkType> chunks;
    while (cursor->more()) {
        chunks.push_back(uassertStatusOK(ChunkType::parseFromConfigBSON(
            cursor->nextSafe().getOwned(), coll.getEpoch(), coll.getTimestamp())));
    }
    return chunks;
}

write_ops::UpdateOpEntry makeUpdateEntry(BSONObj filter, BSONObj replacement) {
    write_ops::UpdateOpEntry entry;
    entry.setQ(std::move(filter));
    entry.setU(std::move(replacement));
    entry.setUpsert(false);
    entry.setMulti(false);
    return entry;
}

/**
 * Builds an upsert that writes 'coll' as the `config.shard.catalog.collections` entry for 'nss',
 * replacing every field except 'shardLocal'. The shard-local fields are never stored in the global
 * catalog, so they are carried over from the existing entry as long as it describes the same
 * collection incarnation (same UUID). Any shard-local fields set on 'coll' take precedence over the
 * existing ones.
 */
write_ops::UpdateOpEntry makeCollectionEntryUpsert(const NamespaceString& nss,
                                                   const ShardCatalogCollectionTypeBase& coll) {
    constexpr auto kShardLocal = ShardCatalogCollectionTypeBase::kShardLocalFieldName;

    const auto newDoc = coll.toBSON();
    const auto newDocWithoutShardLocal = newDoc.removeField(kShardLocal);

    auto existingShardLocal =
        BSON("$cond" << BSON_ARRAY(
                 BSON("$eq" << BSON_ARRAY(
                          "$" + std::string{ShardCatalogCollectionTypeBase::kUuidFieldName}
                          << BSON("$literal" << coll.getUuid())))
                 << "$" + std::string{kShardLocal} << "$$REMOVE"));

    const auto shardLocalExpr = [&] {
        if (const auto newShardLocal = newDoc[kShardLocal]; !newShardLocal.eoo()) {
            return BSON("$mergeObjects" << BSON_ARRAY(existingShardLocal
                                                      << BSON("$literal" << newShardLocal.Obj())));
        }
        return existingShardLocal;
    }();

    const auto pipeline = std::vector<BSONObj>{
        BSON("$replaceWith" << BSON("$mergeObjects"
                                    << BSON_ARRAY(BSON("$literal" << newDocWithoutShardLocal)
                                                  << BSON(kShardLocal << shardLocalExpr))))};

    write_ops::UpdateOpEntry entry;
    entry.setQ(BSON(ShardCatalogCollectionTypeBase::kNssFieldName << serializeNss(nss)));
    entry.setU(write_ops::UpdateModification(pipeline));
    entry.setUpsert(true);
    entry.setMulti(false);
    return entry;
}

void executeLocalUpdates(DBDirectClient& dbClient,
                         const NamespaceString& nss,
                         std::vector<write_ops::UpdateOpEntry> updates) {
    write_ops::UpdateCommandRequest req(nss);
    req.setUpdates(std::move(updates));
    req.setWriteConcern(defaultMajorityWriteConcern());
    write_ops::checkWriteErrors(dbClient.update(req));
}

void executeLocalDelete(DBDirectClient& dbClient,
                        const NamespaceString& nss,
                        BSONObj query,
                        bool multi) {
    write_ops::DeleteCommandRequest req(nss);
    write_ops::DeleteOpEntry entry;
    entry.setQ(std::move(query));
    entry.setMulti(multi);
    req.setDeletes({std::move(entry)});
    req.setWriteConcern(defaultMajorityWriteConcern());
    write_ops::checkWriteErrors(dbClient.remove(std::move(req)));
}

void executeLocalDeletes(DBDirectClient& dbClient,
                         const NamespaceString& nss,
                         std::vector<write_ops::DeleteOpEntry> deletes) {
    for (auto it = deletes.begin(); it != deletes.end();) {
        std::vector<write_ops::DeleteOpEntry> batch;
        while (it != deletes.end() && batch.size() < write_ops::kMaxWriteBatchSize) {
            batch.push_back(std::move(*it));
            ++it;
        }

        write_ops::DeleteCommandRequest req(nss);
        req.setDeletes(std::move(batch));
        req.setWriteConcern(defaultMajorityWriteConcern());
        write_ops::checkWriteErrors(dbClient.remove(std::move(req)));
    }
}

void writeCollectionAllowChunkOperationsLocally(OperationContext* opCtx,
                                                const NamespaceString& nss,
                                                bool allowChunkOperations) {
    DBDirectClient dbClient(opCtx);

    executeLocalUpdates(
        dbClient,
        NamespaceString::kConfigShardCatalogCollectionsNamespace,
        {makeUpdateEntry(
            BSON(CollectionType::kNssFieldName << serializeNss(nss)),
            allowChunkOperations
                ? BSON("$unset" << BSON(CollectionType::kAllowChunkOperationsFieldName << ""))
                : BSON("$set" << BSON(CollectionType::kAllowChunkOperationsFieldName << false)))});
}

void writeCollectionMetadataLocally(OperationContext* opCtx,
                                    const NamespaceString& nss,
                                    const ShardCatalogCollectionTypeBase& coll,
                                    const std::vector<ChunkType>& chunks,
                                    bool rewritePersistedChunks) {
    DBDirectClient dbClient(opCtx);

    if (rewritePersistedChunks) {
        // Persist Chunk Metadata, we do this in batches because of the 16MB BSON limit.
        for (auto it = chunks.begin(); it != chunks.end();) {
            size_t updateSize = 0;
            std::vector<write_ops::UpdateOpEntry> chunkUpdates;

            while (it != chunks.end()) {
                const auto& chunk = *it;

                auto q = BSON(ChunkType::name() << chunk.getName());
                updateSize += q.objsize();
                auto u = chunk.toConfigBSON();
                updateSize += u.objsize();

                write_ops::UpdateOpEntry entry;
                entry.setQ(std::move(q));
                entry.setU(std::move(u));
                entry.setUpsert(true);
                entry.setMulti(false);
                chunkUpdates.push_back(std::move(entry));

                it++;

                // In principle we could do a better approximation of the update request size in
                // order to be closer to the 16MB limit. However, after a certain batch size the
                // speedup improvement reaches a limit as can be seen with batched deletes. 10MB is
                // a reasonable limit that will accommodate all batched update requests comfortably
                // under the 16MB limit while offering the same advantages.
                static constexpr auto k10MbLimit = 10 * 1024 * 1024;
                if (updateSize >= k10MbLimit ||
                    chunkUpdates.size() >= write_ops::kMaxWriteBatchSize) {
                    break;
                }
            }

            executeLocalUpdates(dbClient,
                                NamespaceString::kConfigShardCatalogChunksNamespace,
                                std::move(chunkUpdates));
        }
    }

    executeLocalUpdates(dbClient,
                        NamespaceString::kConfigShardCatalogCollectionsNamespace,
                        {makeCollectionEntryUpsert(nss, coll)});
}

/**
 * Returns the raw 'shardLocal' subobject of the `config.shard.catalog.collections` entry for 'nss',
 * or boost::none if there is no such entry, it belongs to a different UUID, or it has no
 * shard-local fields.
 */
boost::optional<BSONObj> fetchLocalShardLocalFields(OperationContext* opCtx,
                                                    const NamespaceString& nss,
                                                    const UUID& uuid) {
    DBDirectClient dbClient(opCtx);
    const auto doc = dbClient.findOne(
        NamespaceString::kConfigShardCatalogCollectionsNamespace,
        BSON(ShardCatalogCollectionTypeBase::kNssFieldName
             << serializeNss(nss) << ShardCatalogCollectionTypeBase::kUuidFieldName << uuid));
    const auto shardLocal = doc[ShardCatalogCollectionTypeBase::kShardLocalFieldName];
    if (shardLocal.type() != BSONType::object) {
        return boost::none;
    }
    return shardLocal.Obj().getOwned();
}

void writeShardLocalFieldsLocally(OperationContext* opCtx,
                                  const NamespaceString& nss,
                                  const UUID& uuid,
                                  const BSONObj& shardLocal) {
    DBDirectClient dbClient(opCtx);
    executeLocalUpdates(
        dbClient,
        NamespaceString::kConfigShardCatalogCollectionsNamespace,
        {makeUpdateEntry(BSON(ShardCatalogCollectionTypeBase::kNssFieldName
                              << serializeNss(nss) << ShardCatalogCollectionTypeBase::kUuidFieldName
                              << uuid),
                         BSON("$set" << BSON(ShardCatalogCollectionTypeBase::kShardLocalFieldName
                                             << shardLocal)))});
}

void deleteCollectionEntryLocally(OperationContext* opCtx, const NamespaceString& nss) {
    DBDirectClient dbClient(opCtx);

    executeLocalDelete(dbClient,
                       NamespaceString::kConfigShardCatalogCollectionsNamespace,
                       BSON(CollectionType::kNssFieldName << serializeNss(nss)),
                       /*multi=*/false);
}

void upsertCollectionEntryLocally(OperationContext* opCtx,
                                  const NamespaceString& nss,
                                  const CollectionType& coll) {
    DBDirectClient dbClient{opCtx};

    executeLocalUpdates(dbClient,
                        NamespaceString::kConfigShardCatalogCollectionsNamespace,
                        {makeCollectionEntryUpsert(nss, coll.asShardCatalogType())});
}

void deleteEntireCollectionChunksMetadataLocally(OperationContext* opCtx, const UUID& uuid) {
    DBDirectClient dbClient(opCtx);
    executeLocalDelete(dbClient,
                       NamespaceString::kConfigShardCatalogChunksNamespace,
                       BSON(ChunkType::collectionUUID() << uuid),
                       /*multi=*/true);
}

void deleteAllCollectionMetadataLocally(OperationContext* opCtx,
                                        const NamespaceString& nss,
                                        const UUID& uuid) {
    deleteCollectionEntryLocally(opCtx, nss);
    deleteEntireCollectionChunksMetadataLocally(opCtx, uuid);
}

repl::MutableOplogEntry makeShardCatalogCommandOplogEntry(OperationContext* opCtx,
                                                          const NamespaceString& nss,
                                                          const UUID& uuid,
                                                          BSONObj object) {
    repl::MutableOplogEntry oplogEntry;
    oplogEntry.setOpType(repl::OpTypeEnum::kCommand);
    oplogEntry.setVersionContextIfHasOperationFCV(VersionContext::getDecoration(opCtx));
    oplogEntry.setNss(nss.getCommandNS());
    oplogEntry.setUuid(uuid);
    oplogEntry.setObject(std::move(object));
    oplogEntry.setOpTime(OplogSlot());
    oplogEntry.setWallClockTime(opCtx->fastClockSource().now());
    return oplogEntry;
}

void invalidateCollectionMetadata(
    OperationContext* opCtx,
    const NamespaceString& nss,
    const UUID& uuid,
    bool forDroppedCollection,
    const boost::optional<ChunkVersion>& diskShardVersion = boost::none,
    bool onlyClearIfShardDoesntOwnChunks = false) {
    auto entry = InvalidateCollectionMetadataOplogEntry{std::string(nss.coll())};
    entry.setForDroppedCollection(forDroppedCollection);
    if (onlyClearIfShardDoesntOwnChunks) {
        entry.setOnlyClearIfShardDoesntOwnChunks(true);
    }
    if (diskShardVersion) {
        entry.setShardVersion(*diskShardVersion);
    }

    // Replicate the invalidation through the oplog to secondaries via a 'c' entry.
    auto oplogEntry = makeShardCatalogCommandOplogEntry(opCtx, nss, uuid, entry.toBSON());
    logShardCatalogCommandOplogEntry(opCtx, oplogEntry, "invalidateCollectionMetadata");

    // Apply the invalidation on the current (primary) node after the timestamp has been assigned.
    opCtx->getServiceContext()->getOpObserver()->onInvalidateCollectionMetadata(
        opCtx, repl::OplogEntry(oplogEntry.toBSON()));
}

void setAllowChunkOperationsOnSecondaries(OperationContext* opCtx,
                                          const NamespaceString& nss,
                                          const UUID& uuid,
                                          bool allowChunkOperations) {
    auto entry = SetAllowChunkOperationsOplogEntry{std::string(nss.coll()), allowChunkOperations};
    auto oplogEntry = makeShardCatalogCommandOplogEntry(opCtx, nss, uuid, entry.toBSON());
    logShardCatalogCommandOplogEntry(opCtx, oplogEntry, "setAllowChunkOperations");
}

repl::MutableOplogEntry makeGlobalShardCatalogCommandOplogEntry(OperationContext* opCtx,
                                                                BSONObj object) {
    repl::MutableOplogEntry oplogEntry;
    oplogEntry.setOpType(repl::OpTypeEnum::kCommand);
    oplogEntry.setVersionContextIfHasOperationFCV(VersionContext::getDecoration(opCtx));
    oplogEntry.setNss(NamespaceString::makeCommandNamespace(DatabaseName::kAdmin));
    oplogEntry.setObject(std::move(object));
    oplogEntry.setOpTime(OplogSlot());
    oplogEntry.setWallClockTime(opCtx->fastClockSource().now());
    return oplogEntry;
}

CollectionMetadata buildOwnedCollectionMetadata(OperationContext* opCtx,
                                                const NamespaceString& nss,
                                                const CollectionType& coll,
                                                const std::vector<ChunkType>& chunks) {
    auto thisShardId = ShardingState::get(opCtx)->shardId();
    auto rt = [&] {
        auto defaultCollator = [&]() -> std::unique_ptr<CollatorInterface> {
            if (!coll.getDefaultCollation().isEmpty()) {
                return uassertStatusOK(CollatorFactoryInterface::get(opCtx->getServiceContext())
                                           ->makeFromBSON(coll.getDefaultCollation()));
            }
            return nullptr;
        }();

        // No history floor: 'chunks' comes from fetchOwnedChunks(), which selects on {shard: me} OR
        // {history.shard: me} with no filter to `onCurrentShardSince`.
        return RoutingTableHistory::makeNewAllowingGaps(nss,
                                                        coll.getUuid(),
                                                        coll.getKeyPattern(),
                                                        coll.getUnsplittable().value_or(false),
                                                        std::move(defaultCollator),
                                                        coll.getUnique(),
                                                        coll.getEpoch(),
                                                        coll.getTimestamp(),
                                                        coll.getTimeseriesFields(),
                                                        chunks,
                                                        boost::none /*historyFloor*/);
    }();

    auto version = rt.getVersion();
    auto rtHandle =
        RoutingTableHistoryValueHandle(std::make_shared<RoutingTableHistory>(std::move(rt)),
                                       ComparableChunkVersion::makeComparableChunkVersion(version));

    return CollectionMetadata(CurrentChunkManager(std::move(rtHandle)), thisShardId);
}

void updateShardCatalogCache(OperationContext* opCtx,
                             const NamespaceString& nss,
                             const CollectionType& coll,
                             const std::vector<ChunkType>& chunks,
                             bool commitAllowChunkOperations) {
    auto ownedMetadata = buildOwnedCollectionMetadata(opCtx, nss, coll, chunks);

    boost::optional<CollectionShardingRuntime::ScopedExclusiveCollectionShardingRuntime> scopedCsr =
        CollectionShardingRuntime::acquireExclusive(opCtx, nss);
    (*scopedCsr)->setCollectionMetadata(opCtx, std::move(ownedMetadata));
    if (commitAllowChunkOperations) {
        const bool allowChunkOperations = coll.getAllowChunkOperations();
        (*scopedCsr)->setAllowChunkOperations(allowChunkOperations);
        // Avoid holding the CSR lock while writing the "c" oplog entry.
        scopedCsr = boost::none;
        setAllowChunkOperationsOnSecondaries(opCtx, nss, coll.getUuid(), allowChunkOperations);
    }
}

void updateCollectionMetadata(OperationContext* opCtx,
                              const NamespaceString& nss,
                              const CollectionType& coll,
                              const std::vector<ChunkType>& changedChunks) {
    const auto& uuid = coll.getUuid();
    if (changedChunks.size() > kMaxChangedChunksInDeltaOplogEntry) {
        invalidateCollectionMetadata(opCtx, nss, uuid, /*forDroppedCollection=*/false);
        return;
    }

    std::vector<BSONObj> changedChunkDocs;
    changedChunkDocs.reserve(changedChunks.size());
    for (const auto& chunk : changedChunks) {
        changedChunkDocs.push_back(chunk.toConfigBSON());
    }

    auto entry =
        UpdateCollectionMetadataOplogEntry{std::string(nss.coll()), std::move(changedChunkDocs)};

    auto oplogEntry = makeShardCatalogCommandOplogEntry(opCtx, nss, uuid, entry.toBSON());
    if (oplogEntry.toBSON().objsize() > kMaxUpdateCollectionMetadataOplogEntryObjectSizeBytes) {
        invalidateCollectionMetadata(opCtx, nss, uuid, /*forDroppedCollection=*/false);
        return;
    }

    // This function is only reached for a shard that already owns chunks for the collection at the
    // current generation; a shard receiving its first chunk bootstraps its metadata instead (see
    // commitChunkOperationsMetadataLocally). The in-memory base, if present, is therefore always
    // for the same generation as the delta, so the delta can be applied directly without a
    // generation-mismatch check. A legacy full routing table (same generation but does not allow
    // gaps, which can linger after an FCV upgrade) is a compatible base once converted to allow
    // gaps, which onUpdateCollectionMetadata does on each node before merging the delta.

    // Apply the incremental metadata update on the secondary nodes.
    logShardCatalogCommandOplogEntry(opCtx, oplogEntry, "updateCollectionMetadata");

    // Apply the incremental metadata update on the primary node.
    opCtx->getServiceContext()->getOpObserver()->onUpdateCollectionMetadata(
        opCtx, repl::OplogEntry(oplogEntry.toBSON()));
}

struct CommitCollectionMetadataOptions {
    // Whether to rewrite chunk documents in config.shard.catalog.chunks. When false, the caller
    // guarantees the durable chunk documents are already correct (e.g., UUID-preserving rename)
    // and only the collection entry needs to be updated.
    bool rewritePersistedChunks = true;

    enum class NotifyMode {
        // Don't touch the in-memory CSR or the oplog at all.
        kNone,
        // Emit the oplog 'c' entry and apply it locally right away, clearing the CSR. If the
        // collection ends up with a durable entry, eagerly reinstall the metadata afterwards via
        // updateShardCatalogCache so the next query doesn't have to recover it from disk.
        kInvalidateThenReinstallOnPrimary,
        // Emit an oplog 'c' entry carrying the disk shard version just written to disk. Each node
        // clears its in-memory metadata only if that metadata is known and older than the durable
        // shard version; nodes that are unknown or already up to date are left untouched, and the
        // metadata is never eagerly reinstalled. Only meaningful when the collection has a durable
        // entry on this shard.
        kInvalidateIfStale,
    };
    NotifyMode notifyMode = NotifyMode::kInvalidateThenReinstallOnPrimary;
};

void commitCollectionMetadataLocallyImpl(OperationContext* opCtx,
                                         const NamespaceString& nss,
                                         const CollectionType& coll,
                                         const std::vector<ChunkType>& ownedChunks,
                                         bool isDbPrimaryShard,
                                         bool commitAllowChunkOperations,
                                         const CommitCollectionMetadataOptions& options) {
    if (options.rewritePersistedChunks) {
        // Drop any prior chunks for this collection so repeated calls don't accumulate stale rows.
        deleteEntireCollectionChunksMetadataLocally(opCtx, coll.getUuid());
    }

    const bool hasCollectionEntry = isDbPrimaryShard || !ownedChunks.empty();
    if (hasCollectionEntry) {
        // Write to `config.shard.catalog.collections` and, when requested, `chunks`.
        writeCollectionMetadataLocally(
            opCtx, nss, coll.asShardCatalogType(), ownedChunks, options.rewritePersistedChunks);
    } else {
        // If the shard owns no chunks AND is not the dbPrimary then it really doesn't know
        // anything about the collection. Make sure to delete any existing collection entry.
        deleteCollectionEntryLocally(opCtx, nss);
    }

    switch (options.notifyMode) {
        case CommitCollectionMetadataOptions::NotifyMode::kNone:
            return;
        case CommitCollectionMetadataOptions::NotifyMode::kInvalidateThenReinstallOnPrimary:
            // Emit the oplog 'c' entry and clear the in-memory state.
            invalidateCollectionMetadata(
                opCtx, nss, coll.getUuid(), /*forDroppedCollection=*/!hasCollectionEntry);
            if (hasCollectionEntry) {
                // Update this node's CSR with collection metadata and chunks as an optimization,
                // so the next query doesn't have to recover it from disk.
                updateShardCatalogCache(opCtx, nss, coll, ownedChunks, commitAllowChunkOperations);
            }
            return;
        case CommitCollectionMetadataOptions::NotifyMode::kInvalidateIfStale:
            if (hasCollectionEntry) {
                // Advertise the shard version we just persisted so each node clears its in-memory
                // metadata only if it is known and older than this version. Nodes without a durable
                // entry (owns no chunks and not the DB primary) knew nothing about the collection,
                // so there is nothing to reconcile.
                const auto diskShardVersion =
                    buildOwnedCollectionMetadata(opCtx, nss, coll, ownedChunks)
                        .getShardPlacementVersion();
                invalidateCollectionMetadata(
                    opCtx, nss, coll.getUuid(), /*forDroppedCollection=*/false, diskShardVersion);
                if (commitAllowChunkOperations) {
                    {
                        auto scopedCsr = CollectionShardingRuntime::acquireExclusive(opCtx, nss);
                        scopedCsr->setAllowChunkOperations(coll.getAllowChunkOperations());
                    }
                    setAllowChunkOperationsOnSecondaries(
                        opCtx, nss, coll.getUuid(), coll.getAllowChunkOperations());
                }
            }
            return;
    }
}

// Joins the ranges of `newChunks` that touch or overlap into fewer [min, max) ranges. Searching
// with these few ranges is cheaper than one search per chunk.
std::vector<ChunkRange> mergeChunkRanges(const std::vector<ChunkType>& newChunks) {
    std::vector<ChunkRange> ranges;
    ranges.reserve(newChunks.size());
    for (const auto& chunk : newChunks) {
        ranges.push_back(chunk.getRange());
    }
    std::sort(ranges.begin(), ranges.end(), [](const ChunkRange& a, const ChunkRange& b) {
        return a.getMin().woCompare(b.getMin()) < 0;
    });

    std::vector<ChunkRange> merged;
    for (auto& range : ranges) {
        // If the next range starts at or before the current range's end, grow the current range.
        if (!merged.empty() && range.getMin().woCompare(merged.back().getMax()) <= 0) {
            if (range.getMax().woCompare(merged.back().getMax()) > 0) {
                merged.back() = ChunkRange(merged.back().getMin(), range.getMax());
            }
        } else {
            merged.push_back(std::move(range));
        }
    }
    return merged;
}

// Finds the on-disk chunks for `coll` that overlap any chunk in `newChunks` and returns the
// deletes needed to remove them. This ensures the persisted chunks remain non-overlapping after
// inserting the new ones.
//
// Stored chunks are already non-overlapping and indexed by `min`, so we only read the small set
// that could overlap instead of scanning them all. A chunk overlaps `[qmin, qmax)` if
// `min < qmax` and `max > qmin`.
//
// For each new chunk `[qmin, qmax)`, we check two cases:
// 1. The single chunk whose `min` is before `qmin` but whose range extends past `qmin`.
// 2. Any chunks whose `min` falls within `[qmin, qmax)`.
std::vector<write_ops::DeleteOpEntry> reconcileOverlappingChunks(
    OperationContext* opCtx, const CollectionType& coll, const std::vector<ChunkType>& newChunks) {
    DBDirectClient dbClient(opCtx);

    // We only need the chunk id (to delete it) and max (to test the first chunk); min comes from
    // the index. Reading just these keeps the returned documents small.
    const BSONObj projection =
        BSON(ChunkType::name() << 1 << ChunkType::min() << 1 << ChunkType::max() << 1);

    // Track ids already added so a chunk found by more than one range is deleted only once.
    std::set<OID> seen;
    std::vector<write_ops::DeleteOpEntry> deletes;

    const auto addDelete = [&](const OID& name) {
        if (!seen.insert(name).second) {
            return;
        }
        write_ops::DeleteOpEntry del;
        del.setQ(BSON(ChunkType::name() << name << ChunkType::collectionUUID() << coll.getUuid()));
        del.setMulti(false);
        deletes.push_back(std::move(del));
    };

    for (const auto& range : mergeChunkRanges(newChunks)) {
        const auto& qMin = range.getMin();
        const auto& qMax = range.getMax();

        // The chunk with the largest min below qMin. It overlaps only if its max reaches past qMin.
        // There is at most one such chunk.
        {
            FindCommandRequest findCmd(NamespaceString::kConfigShardCatalogChunksNamespace);
            findCmd.setFilter(BSON(ChunkType::collectionUUID()
                                   << coll.getUuid() << ChunkType::min() << BSON("$lt" << qMin)));
            findCmd.setSort(BSON(ChunkType::min() << -1));
            findCmd.setLimit(1);
            findCmd.setProjection(projection);
            auto cursor = dbClient.find(std::move(findCmd));
            if (cursor->more()) {
                const auto doc = cursor->next();
                if (doc[ChunkType::max.name()].Obj().woCompare(qMin) > 0) {
                    addDelete(doc[ChunkType::name.name()].OID());
                }
            }
        }

        // Every chunk whose min is inside [qMin, qMax) overlaps the range.
        {
            FindCommandRequest findCmd(NamespaceString::kConfigShardCatalogChunksNamespace);
            findCmd.setFilter(BSON(ChunkType::collectionUUID()
                                   << coll.getUuid() << ChunkType::min()
                                   << BSON("$gte" << qMin << "$lt" << qMax)));
            findCmd.setSort(BSON(ChunkType::min() << 1));
            findCmd.setProjection(projection);
            auto cursor = dbClient.find(std::move(findCmd));
            while (cursor->more()) {
                addDelete(cursor->next()[ChunkType::name.name()].OID());
            }
        }
    }

    return deletes;
}

void deleteOverlappingChunksLocally(OperationContext* opCtx,
                                    const CollectionType& coll,
                                    const std::vector<ChunkType>& newChunks) {
    // Delete any stored chunk that overlaps a new chunk, so the stored chunks do not overlap once
    // the new ones are inserted.
    auto deletes = reconcileOverlappingChunks(opCtx, coll, newChunks);
    if (deletes.empty()) {
        return;
    }
    DBDirectClient dbClient(opCtx);
    executeLocalDeletes(
        dbClient, NamespaceString::kConfigShardCatalogChunksNamespace, std::move(deletes));
}

}  // namespace

void logShardCatalogCommandOplogEntry(OperationContext* opCtx,
                                      repl::MutableOplogEntry& oplogEntry,
                                      const char* opName) {
    repl::OpTime slot;
    writeConflictRetry(opCtx, opName, NamespaceString::kRsOplogNamespace, [&] {
        AutoGetOplogFastPath oplogWrite(opCtx, OplogAccessMode::kWrite);
        WriteUnitOfWork wuow(opCtx);
        slot = repl::logOp(opCtx, &oplogEntry);
        uassert(10281501,
                str::stream() << "Failed to create new oplog entry for " << opName
                              << " with opTime: " << oplogEntry.getOpTime().toString() << ": "
                              << redact(oplogEntry.toBSON()),
                !slot.isNull());
        wuow.commit();
    });

    // repl::logOp() clears the mutable oplog entry's OpTime before returning so the entry can be
    // reused on a write-conflict retry. Restore the OpTime to the actual value after the oplog
    // entry is successfully committed; otherwise, it will remain 0.
    oplogEntry.setOpTime(slot);
}

void commitInvalidateAllCollectionMetadata(OperationContext* opCtx) {
    LOGV2_DEBUG(13169803, 1, "Emitting invalidateAllCollectionMetadata oplog entry");

    InvalidateAllCollectionMetadataOplogEntry entry;
    entry.setInvalidateAllCollectionMetadata(1);
    auto oplogEntry = makeGlobalShardCatalogCommandOplogEntry(opCtx, entry.toBSON());

    logShardCatalogCommandOplogEntry(opCtx, oplogEntry, "invalidateAllCollectionMetadata");

    opCtx->getServiceContext()->getOpObserver()->onInvalidateAllCollectionMetadata(
        opCtx, repl::OplogEntry(oplogEntry.toBSON()));
}

void commitDropCollectionLocally(OperationContext* opCtx,
                                 const NamespaceString& nss,
                                 const UUID& uuid) {
    // The shard catalog commit holds the critical section blocking reads and writes, so it must not
    // be deprioritized by execution control.
    admission::execution_control::ScopedTaskTypeNonDeprioritizable deprioGuard(opCtx);

    ShardingStatistics::get(opCtx)
        .collectionShardingMetadataStatistics.registerLocalCollectionMetadataDrop();

    // Write to `config.shard.catalog.(collections|chunks)` to delete collection metadata.
    deleteAllCollectionMetadataLocally(opCtx, nss, uuid);

    // Write an oplog 'c' entry to invalidate the CSR and clear it on this node and secondaries.
    invalidateCollectionMetadata(opCtx, nss, uuid, /*forDroppedCollection=*/true);

    LOGV2_INFO(12295703,
               "Dropped all shard catalog metadata for collection",
               "nss"_attr = nss,
               "uuid"_attr = uuid);
}

void commitDropOfStaleChunksForRename(OperationContext* opCtx, const UUID& uuid) {
    // Note that this runs outside of the critical section, so it does not need to be protected from
    // execution control deprioritization.

    // Delete the old chunks from `config.shard.catalog.chunks`. The deletion/replacement of the
    // collection entry happened before as part of calling commitRenameOfCollectionMetadata.
    deleteEntireCollectionChunksMetadataLocally(opCtx, uuid);

    LOGV2_INFO(12721500, "Dropped stale chunks metadata for rename", "uuid"_attr = uuid);
}

void commitRenameOfCollectionMetadata(OperationContext* opCtx,
                                      const NamespaceString& fromNss,
                                      const boost::optional<UUID>& fromUUID,
                                      const NamespaceString& toNss,
                                      const boost::optional<UUID>& targetUUID,
                                      const boost::optional<UUID>& newTargetUUID,
                                      bool isUpgrading,
                                      bool isDbPrimaryShard) {
    // The shard catalog commit holds the critical section blocking reads and writes, so it must not
    // be deprioritized by execution control.
    admission::execution_control::ScopedTaskTypeNonDeprioritizable deprioGuard(opCtx);

    LOGV2_DEBUG(12721501,
                1,
                "Committing rename of collection shard catalog metadata locally",
                "fromNss"_attr = fromNss,
                "toNss"_attr = toNss,
                "isUpgrading"_attr = isUpgrading,
                "isDbPrimaryShard"_attr = isDbPrimaryShard);

    ShardingStatistics::get(opCtx)
        .collectionShardingMetadataStatistics.registerLocalCollectionMetadataRename();

    // The shard-local fields of the source collection are not stored in the global catalog, so they
    // must be read before its entry is deleted in order to carry them over to the target namespace.
    const auto fromShardLocal = fromUUID ? fetchLocalShardLocalFields(opCtx, fromNss, *fromUUID)
                                         : boost::optional<BSONObj>{};

    // Shard-local fields are preserved only if the rename preserves the UUID (i.e. it is not across
    // databases). The update is filtered by the source UUID, so it is a no-op if the renamed
    // collection got a new UUID or if no entry was written for toNss. Must be called after the
    // final toNss entry has been written, which never contains shard-local fields since it comes
    // from the global catalog.
    auto carryOverShardLocalFields = [&] {
        if (fromShardLocal) {
            writeShardLocalFieldsLocally(opCtx, toNss, *fromUUID, *fromShardLocal);
        }
    };

    // Delete the old collection entries if any exist since they'll be replaced by the final state.
    deleteCollectionEntryLocally(opCtx, fromNss);
    deleteCollectionEntryLocally(opCtx, toNss);

    auto cleanupInMemoryState = [&](bool clearFromNss, bool clearToNss) {
        // At this point we've fully modified the durable state to reflect the final state. We have
        // to clear out the in-memory state if the collection got replaced.
        if (clearFromNss && fromUUID) {
            // Emit the oplog 'c' entry and clear the in-memory state.
            invalidateCollectionMetadata(opCtx, fromNss, *fromUUID, /*forDroppedCollection=*/true);
        }

        if (clearToNss && targetUUID) {
            // Emit the oplog 'c' entry and clear the in-memory state.
            invalidateCollectionMetadata(opCtx, toNss, *targetUUID, /*forDroppedCollection=*/true);
        }
    };

    // Fetches the target collection's entry from the CSRS. If it's untracked, the rename left
    // nothing to persist in the local shard catalog: log it, clear the target's in-memory state
    // (the durable collection entry was already deleted above), and return boost::none so the
    // caller can bail out.
    auto fetchTargetCollectionOrCleanup = [&]() -> boost::optional<CollectionType> {
        try {
            return fetchCollection(opCtx, toNss);
        } catch (const ExceptionFor<ErrorCodes::NamespaceNotFound>& ex) {
            LOGV2_DEBUG(12721502,
                        1,
                        "Nothing to persist in the local shard catalog since the renamed "
                        "collection is untracked",
                        "toNss"_attr = toNss,
                        "error"_attr = ex.toStatus());
            cleanupInMemoryState(/*clearFromNss=*/false, /*clearToNss=*/true);
            return boost::none;
        }
    };

    if (isUpgrading || newTargetUUID.has_value()) {
        // If it's upgrading then we just need to fetch the entire filtering metadata from the CSRS
        // and durably persist it since the local state may be incomplete. This means that we have
        // to first drop the old collection metadata and subsequently fetch the new one, replacing
        // the existing entries if necessary.
        //
        // We also perform this if the collection has undergone a UUID change since that invalidates
        // all previous chunks as well and the new chunks aren't present in the shard yet.
        LOGV2_DEBUG(12295702,
                    1,
                    "Renaming metadata during an FCV upgrade, forcing a full refresh of the data "
                    "on the shard",
                    "fromNss"_attr = fromNss,
                    "toNss"_attr = toNss);

        if (fromUUID) {
            commitDropCollectionLocally(opCtx, fromNss, *fromUUID);
        }
        auto coll = fetchTargetCollectionOrCleanup();
        if (!coll) {
            return;
        }
        commitCollectionMetadataLocally(
            opCtx, toNss, isDbPrimaryShard, /*commitAllowChunkOperations=*/true);
        carryOverShardLocalFields();
        return;
    }

    // The source namespace no longer exists after the rename, so its in-memory state must be
    // invalidated and cleared regardless of what happens to the target namespace.
    cleanupInMemoryState(/*clearFromNss=*/true, /*clearToNss=*/false);

    // At this point we can assume that the shard catalog metadata is durably persisted on this
    // shard, so all the chunk entries are stored locally for both from/target collections if they
    // are owned by this shard.
    //
    // There are two paths to take here:
    // 1. Either the new collection state is tracked (there's a collection entry on the CSRS)
    // 2. Or it's untracked (No collection entry on the CSRS)

    auto entryFromCSRS = fetchTargetCollectionOrCleanup();
    if (!entryFromCSRS) {
        return;
    }

    // For the first case we must delete the collection entries for both fromNss and toNss
    // namespaces and then insert the final entry for toNss. We've already deleted the first
    // collection entry so we must upsert the new entry to end up in the final form.
    auto newEntry = *entryFromCSRS;

    // The chunks for the renamed collection are already durable in the local shard catalog: the
    // rename preserves the source UUID and never rewrites chunk documents, so the owned chunks
    // can be read straight from disk without re-fetching them from the global catalog.
    const auto ownedChunks = fetchLocalOwnedChunks(opCtx, newEntry);

    // Skip re-deleting/rewriting the chunk documents (they haven't changed) and, since the final
    // metadata is already known here, install it directly instead of clearing then reinstalling.
    // This mirrors the eager install performed by the FCV-upgrade path above, but avoids both the
    // global-catalog re-fetch and the redundant local invalidate/reinstall dance.
    commitCollectionMetadataLocallyImpl(
        opCtx,
        toNss,
        newEntry,
        ownedChunks,
        isDbPrimaryShard,
        /*commitAllowChunkOperations=*/true,
        {.rewritePersistedChunks = false,
         .notifyMode =
             CommitCollectionMetadataOptions::NotifyMode::kInvalidateThenReinstallOnPrimary});

    carryOverShardLocalFields();

    // The old chunks will now get cleaned up outside of the critical section if the rename actually
    // replaced an existing sharded collection.
}

void commitCollectionMetadataLocally(OperationContext* opCtx,
                                     const NamespaceString& nss,
                                     bool isDbPrimaryShard,
                                     bool commitAllowChunkOperations) {
    // The shard catalog commit holds the critical section blocking reads and writes, so it must not
    // be deprioritized by execution control.
    admission::execution_control::ScopedTaskTypeNonDeprioritizable deprioGuard(opCtx);

    auto coll = fetchCollection(opCtx, nss);
    const auto ownedChunks = fetchOwnedChunks(opCtx, nss, coll);
    commitCollectionMetadataLocallyImpl(
        opCtx, nss, coll, ownedChunks, isDbPrimaryShard, commitAllowChunkOperations, {});

    ShardingStatistics::get(opCtx)
        .collectionShardingMetadataStatistics.registerLocalCollectionMetadataCommit();

    LOGV2_INFO(12721503,
               "Committed collection metadata to the local shard catalog",
               "nss"_attr = nss,
               "uuid"_attr = coll.getUuid(),
               "numOwnedChunks"_attr = ownedChunks.size());
}

void cloneCollectionMetadataLocally(OperationContext* opCtx,
                                    const NamespaceString& nss,
                                    bool isDbPrimaryShard) {
    // Note that this runs outside of the critical section, so it does not need to be protected from
    // execution control deprioritization.

    auto coll = fetchCollection(opCtx, nss);
    // The clone does not bump the shard version, so routers can reach any gap left by chunks whose
    // history no longer includes this shard (the CSRS trims history on migrations and resets it on
    // merges). Fetch every chunk, so that the local routing table has no gaps and a PIT read before
    // a chunk's oldest history entry fails with StaleChunkHistory instead of treating the range as
    // not owned.
    const auto chunks = fetchChunks(opCtx, nss, coll, /*shardId=*/boost::none);
    // The clone does not change placement, so a node whose CSR is already up to date (or unknown)
    // needs no attention: reinstalling the metadata or unconditionally invalidating would only
    // trigger a redundant and expensive refresh.
    // However, a node may still hold stale in-memory metadata (e.g. legacy split or merge). Emit an
    // invalidate carrying the freshly persisted shard version so that only nodes whose known
    // metadata is older than disk clear and re-recover.
    commitCollectionMetadataLocallyImpl(
        opCtx,
        nss,
        coll,
        chunks,
        isDbPrimaryShard,
        /*commitAllowChunkOperations=*/false,
        {.notifyMode = CommitCollectionMetadataOptions::NotifyMode::kInvalidateIfStale});

    ShardingStatistics::get(opCtx)
        .collectionShardingMetadataStatistics.registerLocalCollectionMetadataClone();

    LOGV2_INFO(12721504,
               "Cloned collection metadata into the local shard catalog",
               "nss"_attr = nss,
               "uuid"_attr = coll.getUuid(),
               "isDbPrimaryShard"_attr = isDbPrimaryShard);
}

void commitChunklessCollectionMetadataLocally(OperationContext* opCtx, const NamespaceString& nss) {
    // The shard catalog commit holds the critical section blocking reads and writes, so it must not
    // be deprioritized by execution control.
    admission::execution_control::ScopedTaskTypeNonDeprioritizable deprioGuard(opCtx);

    auto coll = fetchCollection(opCtx, nss);

    // Upsert the collection entry into the shard catalog. A concurrent migration may issue the same
    // upsert, but because it writes an identical document the two operations do not conflict.
    upsertCollectionEntryLocally(opCtx, nss, coll);

    // Emit an invalidation carrying the "clear if this node owns no chunks" precondition. Each node
    // (primary and secondaries) evaluates it against its own in-memory metadata. A node that owns
    // no chunks -- unowned, untracked, or tracked with zero owned chunks -- may hold a stale
    // leftover entry: another shard may have changed the collection (for example
    // refineCollectionShardKey) while this node was not involved, and this node then became the DB
    // primary again via movePrimary. Such a node clears and re-recovers the fresh entry from the
    // on-disk catalog we just wrote. A node that owns chunks keeps its metadata: it is kept up to
    // date by its own commit path and may be a migration donor.
    invalidateCollectionMetadata(opCtx,
                                 nss,
                                 coll.getUuid(),
                                 /*forDroppedCollection=*/false,
                                 /*diskShardVersion=*/boost::none,
                                 /*onlyClearIfShardDoesntOwnChunks=*/true);

    LOGV2_INFO(12721505,
               "Committed chunkless collection shard catalog metadata locally",
               "nss"_attr = nss,
               "uuid"_attr = coll.getUuid());
}

void commitSetAllowChunkOperationsLocally(OperationContext* opCtx,
                                          const NamespaceString& nss,
                                          bool allowChunkOperations,
                                          const boost::optional<UUID>& uuid) {
    const auto [metadata, isUnowned] = [&] {
        const auto csr = CollectionShardingRuntime::acquireShared(opCtx, nss);
        return std::make_tuple(csr->getCurrentMetadataIfKnown(), csr->isUnowned());
    }();

    // The in-memory metadata could be unknown, throwing this StaleConfig forces a refresh.
    uassert(StaleConfigInfo(nss,
                            OperationShardingState::get(opCtx).getShardVersion(nss).value_or(
                                ShardVersionFactory::make(ChunkVersion::IGNORED())),
                            /*wanted=*/boost::none,
                            ShardingState::get(opCtx)->shardId()),
            fmt::format("commitSetAllowChunkOperationsLocally: collection metadata for {} is "
                        "not currently known and needs to be recovered",
                        nss.toStringForErrorMsg()),
            metadata);

    if (isUnowned || !metadata->hasRoutingTable()) {
        // If the collection is unowned, we know that we don't own metadata for this collection
        // at all, so just do nothing.
        // If the collection doesn't have a routing table, then it's either untracked or
        // unsplittable, in any case just return.
        return;
    }

    if (uuid) {
        uassert(
            ErrorCodes::InvalidUUID,
            fmt::format(
                "Collection uuid {} in the request does not match the current uuid {} for ns {}",
                uuid->toString(),
                metadata->getUUID().toString(),
                nss.toStringForErrorMsg()),
            *uuid == metadata->getUUID());
    }

    writeCollectionAllowChunkOperationsLocally(opCtx, nss, allowChunkOperations);

    // Write an oplog 'c' entry to send the new value to secondaries.
    setAllowChunkOperationsOnSecondaries(opCtx, nss, metadata->getUUID(), allowChunkOperations);

    auto scopedCsr = CollectionShardingRuntime::acquireExclusive(opCtx, nss);
    scopedCsr->setAllowChunkOperations(allowChunkOperations);

    LOGV2_INFO(12120905,
               "commitSetAllowChunkOperationsLocally authoritatively",
               "nss"_attr = nss,
               "allowChunkOperations"_attr = allowChunkOperations);
}

void commitChunkOperationsMetadataLocally(OperationContext* opCtx,
                                          const NamespaceString& nss,
                                          const std::vector<BSONObj>& newChunks,
                                          bool receivingFirstChunk) {
    // The shard catalog commit holds the critical section blocking reads and writes, so it must not
    // be deprioritized by execution control.
    admission::execution_control::ScopedTaskTypeNonDeprioritizable deprioGuard(opCtx);

    if (receivingFirstChunk) {
        // This shard owned no chunks for the collection before this operation, so there is no valid
        // in-memory base to apply an incremental delta on top of.
        //
        // The value of isDbPrimaryShard is irrelevant here because it is only used when the shard
        // does not own any chunks, which cannot be the case since this shard is receiving a chunk.
        ShardingStatistics::get(opCtx)
            .chunkOperationsStatistics.registerMoveRangeFirstChunkReceived();
        commitCollectionMetadataLocally(opCtx, nss, /*isDbPrimaryShard=*/false);
        return;
    }

    auto coll = fetchCollection(opCtx, nss);

    auto chunksToInsert = ChunkType::parseConfigBSONDocuments(
        newChunks, coll.getUuid(), coll.getEpoch(), coll.getTimestamp());

    tassert(1269803,
            "Expected chunk operations metadata to contain at least one new chunk",
            !chunksToInsert.empty());

    // Remove from the durable catalog any pre-existing chunks that overlap with newChunks.
    // Note that this can discard PIT history. To avoid that, moveChunk checks up front whether the
    // recipient already owns chunks in the moved range whose history must be preserved.
    deleteOverlappingChunksLocally(opCtx, coll, chunksToInsert);

    writeCollectionMetadataLocally(
        opCtx, nss, coll.asShardCatalogType(), chunksToInsert, /*rewritePersistedChunks=*/true);

    updateCollectionMetadata(opCtx, nss, coll, chunksToInsert);

    ShardingStatistics::get(opCtx)
        .chunkOperationsStatistics.registerLocalChunkOperationsMetadataCommit(
            chunksToInsert.size());

    LOGV2_INFO(12721506,
               "Committed chunk operations metadata to the local shard catalog",
               "nss"_attr = nss,
               "uuid"_attr = coll.getUuid(),
               "numNewChunks"_attr = chunksToInsert.size(),
               "receivingFirstChunk"_attr = receivingFirstChunk);
}

bool commitHistoryFloorLocally(const txn_api::TransactionClient& txnClient,
                               const UUID& uuid,
                               Timestamp historyFloor) {
    const auto historyFloorField = fmt::format("{}.{}",
                                               ShardCatalogCollectionTypeBase::kShardLocalFieldName,
                                               ShardLocalFields::kHistoryFloorFieldName);

    write_ops::UpdateOpEntry updateEntry;
    updateEntry.setQ(BSON(ShardCatalogCollectionTypeBase::kUuidFieldName << uuid));
    updateEntry.setU(write_ops::UpdateModification::parseFromClassicUpdate(
        BSON("$max" << BSON(historyFloorField << historyFloor))));
    updateEntry.setMulti(false);
    write_ops::UpdateCommandRequest updateRequest(
        NamespaceString::kConfigShardCatalogCollectionsNamespace, {std::move(updateEntry)});

    const auto updateReply =
        txnClient.runCommandSync(DatabaseName::kConfig, updateRequest.toBSON());
    uassertStatusOK(getStatusFromWriteCommandReply(updateReply));
    return updateReply["n"].numberInt() != 0;
}

}  // namespace shard_catalog_commit

namespace shard_catalog_commit_for_resharding {
void commitCreateCollection(OperationContext* opCtx,
                            const NamespaceString& tempReshardingNss,
                            bool isDbPrimaryShard) {
    const bool commitAllowChunkOperations =
        feature_flags::gCreateRenameNewSetAllowChunkOperationsBehavior.isEnabled(
            VersionContext::getDecoration(opCtx),
            serverGlobalParams.featureCompatibility.acquireFCVSnapshot());
    return shard_catalog_commit::commitCollectionMetadataLocally(
        opCtx, tempReshardingNss, isDbPrimaryShard, commitAllowChunkOperations);
}

void commitDropCollection(OperationContext* opCtx, const NamespaceString& nss, const UUID& uuid) {
    return shard_catalog_commit::commitDropCollectionLocally(opCtx, nss, uuid);
}

void commitRenameOfTemporaryCollection(OperationContext* opCtx,
                                       const NamespaceString& tempReshardingNss,
                                       const UUID& tempReshardingUUID,
                                       const NamespaceString& sourceNss,
                                       const UUID& sourceUUID,
                                       bool isDbPrimaryShard) {
    return shard_catalog_commit::commitRenameOfCollectionMetadata(opCtx,
                                                                  tempReshardingNss,
                                                                  tempReshardingUUID,
                                                                  sourceNss,
                                                                  sourceUUID,
                                                                  tempReshardingUUID,
                                                                  /*isUpgrading=*/false,
                                                                  isDbPrimaryShard);
}

void commitDropOfStaleChunksForRename(OperationContext* opCtx,
                                      const NamespaceString& nss,
                                      const UUID& oldUuid) {
    // Sanity check: Ensure the old collection does not exist anymore in the global catalog
    const auto coll = Grid::get(opCtx)->catalogClient()->getCollection(opCtx, nss);
    tassert(ErrorCodes::IllegalOperation,
            "Found collection with stale UUID in the global catalog while dropping stale chunks",
            coll.getUuid() != oldUuid);

    // This function gets called without holding a critical section but the DDL lock as well as
    // migrations are disabled. The order of operations here is quite deliberate in order to make
    // PIT readers view either the entire old metadata (and therefore let the read through with a
    // consistent view of the data) or none (and thus fail the read):
    // * Dropping the collection entry first means that either the disk recovery sees all previous
    //   metadata or nothing.
    // * The invalidate is done first in order to inform concurrent metadata synchronizers that the
    //   data they read is no longer valid.
    // * And finally the last clear ensures that if any recovery succeeded before the invalidate got
    //   received by the synchronizer then it will leave the CSR in the cleared state for future
    //   readers.
    //
    // This is exclusively a problem for PIT readers on shards that no longer own any chunk and
    // getting called by a stale router after resharding since:
    // 1. Owning shards will trigger a StaleConfig to the stale router.
    // 2. PIT readers of shards that don't own chunks will see either the correct documents
    //    (pre-resharding) or none at all as per the comment above.
    // 3. non-PIT readers would see nothing if this shard has no owned chunks and therefore doesn't
    //    matter whether the metadata is stale or not since the end result is the same on both
    //    scenarios (no documents).
    {
        DBDirectClient dbClient(opCtx);
        shard_catalog_commit::executeLocalDelete(
            dbClient,
            NamespaceString::kConfigShardCatalogCollectionsNamespace,
            BSON(CollectionType::kNssFieldName << shard_catalog_commit::serializeNss(nss)
                                               << CollectionType::kUuidFieldName << oldUuid),
            /*multi=*/false);
    }
    shard_catalog_commit::commitDropOfStaleChunksForRename(opCtx, oldUuid);

    // This invalidation will only be done by shards that were only donors or shards that didn't
    // participate in resharding. On both of these it's safe to do an invalidation since there's no
    // data present on the shard.
    bool shardOwnsChunks = shard_catalog_commit::doesShardOwnChunks(opCtx, nss);
    if (!shardOwnsChunks) {
        shard_catalog_commit::invalidateCollectionMetadata(
            opCtx, nss, oldUuid, /*forDroppedCollection=*/true);
    }

    LOGV2_DEBUG(12721507,
                1,
                "Dropped stale shard catalog chunks after rename",
                "nss"_attr = nss,
                "oldUuid"_attr = oldUuid,
                "shardOwnsChunks"_attr = shardOwnsChunks);
}

}  // namespace shard_catalog_commit_for_resharding

}  // namespace mongo
