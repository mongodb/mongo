// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/replicated_fast_count/replicated_fast_count_manager.h"

#include "mongo/db/collection_crud/collection_write_path.h"
#include "mongo/db/record_id_helpers.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_delta_utils.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_enabled.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_streaming_oplog_delta_accumulator.h"
#include "mongo/db/replicated_fast_count/size_count_checkpoint_coordinator.h"
#include "mongo/db/replicated_fast_count/skip_replicated_metadata_startup_oplog_scan_gen.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/collection_catalog.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/kv/kv_engine.h"
#include "mongo/db/storage/record_store.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/storage/storage_oplog_manager.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/compiler.h"

#include <limits>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kStorage

namespace mongo::replicated_fast_count {
using namespace std::literals::string_view_literals;

static const ServiceContext::Decoration<ReplicatedFastCountManager> getReplicatedFastCountManager =
    ServiceContext::declareDecoration<ReplicatedFastCountManager>();

ReplicatedFastCountManager& ReplicatedFastCountManager::get(ServiceContext* svcCtx) {
    return getReplicatedFastCountManager(svcCtx);
}

boost::optional<Timestamp> ReplicatedFastCountManager::_computeSkipTimestamp(
    OperationContext* opCtx) {
    if (!gSkipReplicatedMetadataStartupOplogScan.load()) {
        return boost::none;
    }

    // Start from the last visible oplog entry.
    auto* oplogManager =
        opCtx->getServiceContext()->getStorageEngine()->getEngine()->getOplogManager();
    if (!oplogManager) {
        return boost::none;
    }

    const Timestamp visibilityTs{oplogManager->getOplogReadTimestamp()};
    if (visibilityTs == Timestamp::min()) {
        return boost::none;
    }

    // The visibility boundary may not identify an actual oplog entry. Use it to find the last oplog
    // entry's timestamp.
    AutoGetOplogFastPath oplogRead(opCtx, OplogAccessMode::kRead);
    const auto& oplogColl = oplogRead.getCollection();
    if (!oplogColl) {
        return boost::none;
    }

    auto cursor = oplogColl->getRecordStore()->getCursor(
        opCtx, *shard_role_details::getRecoveryUnit(opCtx), false);
    const bool visibilityIsUnbounded = visibilityTs.asULL() ==
        static_cast<unsigned long long>(std::numeric_limits<int64_t>::max());
    const boost::optional<Record> record = visibilityIsUnbounded
        ? cursor->next()
        : cursor->seek(
              uassertStatusOK(record_id_helpers::keyForOptime(visibilityTs, KeyFormat::Long)),
              SeekableRecordCursor::BoundInclusion::kInclude);
    if (!record) {
        return boost::none;
    }

    return Timestamp(static_cast<unsigned long long>(record->id.getLong()));
}

void ReplicatedFastCountManager::initializeFastCountCommitFn() {
    setFastCountCommitFn([](OperationContext* opCtx, UncommittedFastCountChangeMap& changes) {
        getReplicatedFastCountManager(opCtx->getServiceContext()).commit(opCtx, changes);
    });
}

void ReplicatedFastCountManager::initializeContainerStores(OperationContext* opCtx) {
    std::lock_guard lock(_containerStoresMutex);
    if (_areContainerStoresInitialized(lock)) {
        LOGV2(14094300, "Replicated fast count container stores are already initialized; skipping");
        return;
    }

    auto* engine = opCtx->getServiceContext()->getStorageEngine()->getEngine();
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx);
    const bool hasMetadataStore = engine->hasIdent(ru, ident::kFastCountMetadataStore);
    const bool hasTimestampStore = engine->hasIdent(ru, ident::kFastCountMetadataStoreTimestamps);
    if (!hasTimestampStore) {
        LOGV2_WARNING(12743500,
                      "Internal fastcount Timestamps container did not exist during "
                      "initialization");
    }
    if (!hasMetadataStore || !hasTimestampStore) {
        return;
    }

    LOGV2(12231710, "Initializing container stores");
    auto metadataRS = engine->getRecordStore(opCtx,
                                             NamespaceString::kAdminCommandNamespace,
                                             ident::kFastCountMetadataStore,
                                             RecordStore::Options{.keyFormat = KeyFormat::String},
                                             /*uuid=*/boost::none);
    massert(12231700, "Storage engine returned a null RecordStore", metadataRS);
    auto timestampsRS = engine->getRecordStore(opCtx,
                                               NamespaceString::kAdminCommandNamespace,
                                               ident::kFastCountMetadataStoreTimestamps,
                                               RecordStore::Options{.keyFormat = KeyFormat::Long},
                                               /*uuid=*/boost::none);
    massert(12580002, "Storage engine returned a null RecordStore for timestamps", timestampsRS);

    _sizeCountStore =
        std::make_unique<replicated_fast_count::SizeCountStore>(std::move(metadataRS));
    _timestampStore =
        std::make_unique<replicated_fast_count::SizeCountTimestampStore>(std::move(timestampsRS));
}

bool ReplicatedFastCountManager::_areContainerStoresInitialized(WithLock) const {
    if (_sizeCountStore || _timestampStore) {
        invariant(_sizeCountStore && _timestampStore,
                  "Replicated fast count stores must be initialized together");
        return true;
    }
    return false;
}

std::pair<SizeCountStore*, SizeCountTimestampStore*> ReplicatedFastCountManager::_getStores()
    const {
    std::lock_guard lock(_containerStoresMutex);
    return {_sizeCountStore.get(), _timestampStore.get()};
}

void ReplicatedFastCountManager::startup(OperationContext* opCtx) {
    auto [sizeCountStore, timestampStore] = _getStores();
    const UUID oplogUuid = [&] {
        AutoGetOplogFastPath oplogRead(opCtx, OplogAccessMode::kRead);
        const auto& oplogColl = oplogRead.getCollection();
        massert(12912600, "oplog collection not found", oplogColl);
        return oplogColl->uuid();
    }();

    const Timestamp lastPersistedCheckpointTS = [&] {
        Lock::GlobalLock readLock(opCtx, MODE_IS, {.skipRSTLLock = opCtx->isLockFreeReadsOp()});
        return timestampStore->read(opCtx).value_or(Timestamp{});
    }();

    // Scan from the persisted valid-as-of timestamp. If 'skipReplicatedMetadataStartupOplogScan' is
    // set, scan from latest oplog entry's timestamp.
    const Timestamp startCheckpointingAfterTS = [&] {
        if (const auto skipTimestamp = _computeSkipTimestamp(opCtx); skipTimestamp) {
            LOGV2(13060000,
                  "Skipping replicated metadata startup oplog scan and starting the checkpoint "
                  "tailer from the latest visible oplog entry",
                  "startCheckpointingAfterTs"_attr = *skipTimestamp);
            return *skipTimestamp;
        }
        return lastPersistedCheckpointTS;
    }();

    std::lock_guard lock(_checkpointerMutex);

    if (_checkpointer) {
        LOGV2(12542400, "ReplicatedFastCountManager already running; skipping startup");
        return;
    }

    LOGV2(12051100, "Starting up ReplicatedFastCountManager checkpoint coordinator");
    _checkpointer = std::make_unique<SizeCountCheckpointCoordinator>(
        *sizeCountStore, *timestampStore, oplogUuid, startCheckpointingAfterTS);
    if (!_isUnderTest) {
        _checkpointer->startup(opCtx->getServiceContext());
    }
    gSkipReplicatedMetadataStartupOplogScan.store(false);
}

void ReplicatedFastCountManager::shutdown(OperationContext* opCtx) {
    LOGV2(11648800, "Shutting down ReplicatedFastCountManager");

    std::unique_ptr<SizeCountCheckpointCoordinator> checkpointer;
    {
        std::lock_guard lock(_checkpointerMutex);
        checkpointer = std::move(_checkpointer);
        if (!checkpointer) {
            return;
        }
    }

    if (!_isUnderTest) {
        // Join the checkpointer threads.
        checkpointer.reset();
    }

    LOGV2(12101800, "ReplicatedFastCountManager stopped");
}

int ReplicatedFastCountManager::_hydrateMetadataFromContainer(
    OperationContext* opCtx,
    SizeCountAccumulator& accumulator,
    const RecordStore::RecordStoreContainer& containerVariant) {
    int numRecordsScanned = 0;

    auto& ru = *shard_role_details::getRecoveryUnit(opCtx);
    massert(12231702,
            "Expected replicated fast count metadata record store to hold a StringKeyedContainer",
            std::holds_alternative<std::reference_wrapper<StringKeyedContainer>>(containerVariant));
    auto& container =
        std::get<std::reference_wrapper<StringKeyedContainer>>(containerVariant).get();
    auto cursor = container.getCursor(ru);

    while (auto record = cursor->next()) {
        const auto& [keySpan, valueSpan] = *record;
        const auto uuid = UUID::fromCDR(ConstDataRange(keySpan.data(), keySpan.size()));
        const BSONObj data(valueSpan);

        BSONObj metadataField = data.getField(replicated_fast_count::kMetadataKey).Obj();
        accumulator[uuid].size += metadataField.getField(kSizeKey).Long();
        accumulator[uuid].count += metadataField.getField(kCountKey).Long();

        ++numRecordsScanned;
    }

    return numRecordsScanned;
}

int ReplicatedFastCountManager::_hydrateMetadataFromCollection(
    OperationContext* opCtx,
    SizeCountAccumulator& accumulator,
    const CollectionOrViewAcquisition& acquisition) {
    int numRecordsScanned = 0;
    auto cursor = acquisition.getCollectionPtr()->getCursor(opCtx);
    while (auto record = cursor->next()) {
        const UUID uuid = _UUIDForKey(record->id);
        const BSONObj data = record->data.releaseToBson();

        accumulator[uuid].size += data.getField(kMetadataKey).Obj().getField(kSizeKey).Long();
        accumulator[uuid].count += data.getField(kMetadataKey).Obj().getField(kCountKey).Long();

        ++numRecordsScanned;
    }
    return numRecordsScanned;
}

void ReplicatedFastCountManager::initializeMetadata(OperationContext* opCtx,
                                                    boost::optional<Timestamp> recoverThrough) {
    // Accumulates size/count values per collection UUID. Entries may be inserted by the fast count
    // collection scan and/or the oplog scan.
    SizeCountAccumulator accumulator;

    Lock::GlobalLock readLock(opCtx, MODE_IS, {.skipRSTLLock = opCtx->isLockFreeReadsOp()});
    initializeContainerStores(opCtx);

    {
        // Initialize the in-memory map by loading all persisted container size/count information.
        const auto startTime = Date_t::now();
        auto [sizeCountStore, _] = _getStores();
        const int numRecordsScanned = sizeCountStore
            ? _hydrateMetadataFromContainer(opCtx, accumulator, sizeCountStore->getContainer())
            : 0;

        LOGV2(11648801,
              "ReplicatedFastCountManager persisted size/count information read complete",
              "storeType"_attr = "container"sv,
              "numRecordsScanned"_attr = numRecordsScanned,
              "duration"_attr = Date_t::now() - startTime);
    }

    const boost::optional<Timestamp> persistedTimestamp = findPersistedTimestampStoreTs(opCtx);

    invariant(!recoverThrough || !persistedTimestamp || *recoverThrough >= *persistedTimestamp,
              "Recovery endpoint must not precede the persisted valid-as-of timestamp");

    const Date_t oplogScanStartTime = Date_t::now();

    // The oplog collection itself may not exist yet at cold boot.
    const bool oplogExists = [&] {
        AutoGetOplogFastPath oplogRead(opCtx, OplogAccessMode::kRead);
        return static_cast<bool>(oplogRead.getCollection());
    }();

    // Ignore the persisted valid-as-of timestamp if 'skipReplicatedMetadataStartupOplogScan' is
    // set.
    const boost::optional<Timestamp> seekAfterTimestamp = [&]() -> boost::optional<Timestamp> {
        if (!oplogExists) {
            return boost::none;
        }
        if (!recoverThrough && MONGO_unlikely(gSkipReplicatedMetadataStartupOplogScan.load())) {
            LOGV2(13060001,
                  "Skipping replicated metadata startup oplog scan while initializing in-memory "
                  "metadata; fast size and count may be inaccurate");
            return boost::none;
        }
        if (persistedTimestamp) {
            return *persistedTimestamp;
        }
        return Timestamp::min();
    }();

    // Scan the oplog from seekAfterTimestamp and accumulate size and count deltas for every UUID
    // that has been updated since the last checkpoint. If we do not have a timestamp to seek from,
    // skip this phase entirely.
    if (seekAfterTimestamp) {
        const auto scanResult = [&]() -> OplogScanResult {
            AutoGetOplogFastPath oplogRead(opCtx, OplogAccessMode::kRead);
            const auto& oplogColl = oplogRead.getCollection();
            massert(12554000, "oplog collection not found", oplogColl);

            auto oplogCursor = oplogColl->getRecordStore()->getCursor(
                opCtx, *shard_role_details::getRecoveryUnit(opCtx));
            // We pass the oplog UUID here to include the oplog's own size and count in the
            // aggregation.
            return aggregateReplicatedMetadataDeltasInOplog(*oplogCursor,
                                                            *seekAfterTimestamp,
                                                            oplogColl->uuid(),
                                                            /*isCheckpoint=*/false,
                                                            recoverThrough);
        }();

        for (const auto& [uuid, delta] : scanResult.deltas) {
            accumulator[uuid].count += delta.metadata.sizeCount.count;
            accumulator[uuid].size += delta.metadata.sizeCount.size;
        }

        LOGV2(12554001,
              "ReplicatedFastCountManager oplog scan during initialization complete",
              "seekAfterTimestamp"_attr = *seekAfterTimestamp,
              "metadataEntriesUpdated"_attr = scanResult.deltas.size(),
              "duration"_attr = Date_t::now() - oplogScanStartTime);
    }

    const auto catalog = CollectionCatalog::latest(opCtx->getServiceContext());
    int numInitialized = 0;
    for (const auto& dbName : catalog->getAllDbNames()) {
        for (const auto& coll : catalog->range(dbName)) {
            if (!isReplicatedFastCountEligible(coll->ns())) {
                continue;
            }

            if (auto it = accumulator.find(coll->uuid()); it != accumulator.end()) {
                coll->getRecordStore()->setSizeCount(it->second.size, it->second.count);
            } else {
                // The oplog collection can have a different UUID on every node. When this happens,
                // the accumulator will not contain an entry for this node's oplog UUID because the
                // UUID will not be tracked in the fast count store or the oplog.
                if (coll->ns() != NamespaceString::kRsOplogNamespace) {
                    LOGV2_WARNING(
                        12580001,
                        "Replicated fast count eligible namespace found in the collection "
                        "catalog but not tracked in the metadata store or the oplog",
                        "nss"_attr = coll->ns().toStringForErrorMsg(),
                        "uuid"_attr = coll->uuid());
                }
            }

            ++numInitialized;
        }
    }

    LOGV2(12580000,
          "Initialized RecordStore replicated size counts from fast count metadata",
          "numCollectionsInitialized"_attr = numInitialized,
          "numEntriesInAccumulator"_attr = accumulator.size());

    // Seed the in-memory checkpoint timestamp from disk so the `oplog_lag_secs` gauge has a real
    // baseline on warm restart. Without this, the gauge would stay at 0 until the first post-boot
    // checkpoint flush (primary) or the first oplog-applied write to the timestamp store
    // (secondary).
    if (persistedTimestamp) {
        recordCheckpointAdvanced(*persistedTimestamp);
    }
}

void ReplicatedFastCountManager::finalizeMetadataFromInitialSync(OperationContext* opCtx) {
    Lock::GlobalLock readLock(opCtx, MODE_IS, {.skipRSTLLock = opCtx->isLockFreeReadsOp()});
    auto [sizeCountStore, timestampStore] = _getStores();

    // The bound _timestampStore reflects the donor's checkpoint timestamp seeded during initial
    // sync. All seeded per-collection entries are consistent as of this timestamp, so it is the
    // correct point to begin accumulating oplog deltas from.
    const boost::optional<Timestamp> persistedTimestamp = timestampStore->read(opCtx);
    const Timestamp seekAfterTimestamp = persistedTimestamp.value_or(Timestamp::min());

    // Scan the oplog once, accumulating size/count deltas per UUID since the checkpoint. Done in a
    // dedicated scope before any collection handles are acquired below, to avoid the lock-cycle
    // fassert in the collection-backed metadata read path.
    SizeCountAccumulator deltasByUuid;
    {
        const Date_t oplogScanStartTime = Date_t::now();
        const auto scanResult = [&]() -> OplogScanResult {
            AutoGetOplogFastPath oplogRead(opCtx, OplogAccessMode::kRead);
            const auto& oplogColl = oplogRead.getCollection();
            massert(12554004, "oplog collection not found", oplogColl);

            auto oplogCursor = oplogColl->getRecordStore()->getCursor(
                opCtx, *shard_role_details::getRecoveryUnit(opCtx));
            // Pass the oplog UUID so the oplog's own size and count are included in the
            // aggregation.
            return aggregateReplicatedMetadataDeltasInOplog(*oplogCursor,
                                                            seekAfterTimestamp,
                                                            oplogColl->uuid(),
                                                            /*isCheckpoint=*/false);
        }();
        for (const auto& [uuid, delta] : scanResult.deltas) {
            deltasByUuid[uuid].count += delta.metadata.sizeCount.count;
            deltasByUuid[uuid].size += delta.metadata.sizeCount.size;
        }
        LOGV2(12554005,
              "ReplicatedFastCountManager oplog scan during initial sync finalization complete",
              "seekAfterTimestamp"_attr = seekAfterTimestamp,
              "metadataEntriesUpdated"_attr = scanResult.deltas.size(),
              "duration"_attr = Date_t::now() - oplogScanStartTime);
    }

    // Gather the eligible collections up front so the per-collection persisted reads below do not
    // acquire a collection (collection-backed read path) while iterating the catalog. The catalog
    // snapshot keeps each RecordStore alive for the duration of this function.
    const auto catalog = CollectionCatalog::latest(opCtx->getServiceContext());
    int numFromCheckpoint = 0;
    for (const auto& dbName : catalog->getAllDbNames()) {
        for (const auto& coll : catalog->range(dbName)) {
            if (!isReplicatedFastCountEligible(coll->ns())) {
                continue;
            }
            const auto& uuid = coll->uuid();
            auto recordStore = coll->getRecordStore();
            const auto persisted = sizeCountStore->read(opCtx, uuid);
            // The persisted entry is authoritative as of the checkpoint timestamp; add every oplog
            // delta since then to obtain the final count, avoiding a full collection scan. If there
            // is no persisted entry, that collection's size and count haven't been flushed yet so
            // treat that as 0 size/0 count.
            int64_t size = 0;
            int64_t count = 0;
            if (persisted) {
                size = persisted->size;
                count = persisted->count;
            }

            if (auto it = deltasByUuid.find(uuid); it != deltasByUuid.end()) {
                size += it->second.size;
                count += it->second.count;
            }
            recordStore->setSizeCount(size, count);
            ++numFromCheckpoint;
        }
    }

    LOGV2(12554006,
          "Reconciled in-memory replicated fast count after initial sync",
          "numCollectionsFromCheckpoint"_attr = numFromCheckpoint,
          "numOplogDeltas"_attr = deltasByUuid.size());
}

void ReplicatedFastCountManager::commit(OperationContext* opCtx,
                                        UncommittedFastCountChangeMap& changes) {
    for (auto& [uuid, change] : changes) {
        if (change.delta.count == 0 && change.delta.size == 0) {
            continue;
        }
        invariant(change.recordStore,
                  fmt::format("Missing RecordStore for fast count change on collection {}",
                              uuid.toString()));
        change.recordStore->adjustSizeCount(change.delta.size, change.delta.count);
        // TODO SERVER-120203: Re-enable this invariant once outstanding bugs are fixed.
        // invariant(stored.metadata.sizeCount.size >= 0 && stored.metadata.sizeCount.count >= 0,
        //           fmt::format("Expected fast count size and count to be non-negative, but saw
        //           size "
        //                       "{} and count {}",
        //                       stored.metadata.sizeCount.size,
        //                       stored.metadata.sizeCount.count));
    }
}

boost::optional<std::pair<CollectionReplicatedMetadata, Timestamp>>
ReplicatedFastCountManager::findPersisted(OperationContext* opCtx, UUID uuid) const {
    auto [sizeCountStore, _] = _getStores();
    if (!sizeCountStore) {
        return boost::none;
    }
    const auto entry = sizeCountStore->read(opCtx, uuid);
    if (!entry) {
        return boost::none;
    }
    return std::pair{
        CollectionReplicatedMetadata{
            .sizeCount = CollectionSizeCount{.size = entry->size, .count = entry->count},
            .hash = entry->hash},
        entry->timestamp};
}

boost::optional<Timestamp> ReplicatedFastCountManager::findPersistedTimestampStoreTs(
    OperationContext* opCtx) const {
    auto [_, timestampStore] = _getStores();
    if (!timestampStore) {
        return boost::none;
    }
    return timestampStore->read(opCtx);
}

std::unique_ptr<StringKeyedContainer::Cursor> ReplicatedFastCountManager::getSizeCountStoreCursor(
    OperationContext* opCtx) const {
    auto [sizeCountStore, _] = _getStores();
    if (!sizeCountStore) {
        return nullptr;
    }
    return sizeCountStore->getCursor(opCtx);
}

std::unique_ptr<IntegerKeyedContainer::Cursor> ReplicatedFastCountManager::getTimestampStoreCursor(
    OperationContext* opCtx) const {
    auto [_, timestampStore] = _getStores();
    if (!timestampStore) {
        return nullptr;
    }
    return timestampStore->getCursor(opCtx);
}

void ReplicatedFastCountManager::populateFromInitialSync(
    OperationContext* opCtx,
    const std::vector<std::pair<UUID, FastCountEntry>>& entries,
    boost::optional<Timestamp> timestampStoreTs) {
    LOGV2(12549701,
          "Populating replicated fast count stores from initial sync",
          "numEntries"_attr = entries.size(),
          "timestampStoreTs"_attr = timestampStoreTs);
    auto [sizeCountStore, timestampStore] = _getStores();
    {
        // Use writeToTable() rather than write() here: this node is still in INITIAL_SYNC, so it
        // cannot accept replicated writes and these entries are seeded locally without going
        // through the oplog.
        WriteUnitOfWork wuow(opCtx);
        for (const auto& [uuid, entry] : entries) {
            sizeCountStore->writeToTable(
                opCtx, uuid, SizeCountStore::Entry{entry.timestamp, entry.size, entry.count});
        }
        if (timestampStoreTs) {
            timestampStore->writeToTable(opCtx, *timestampStoreTs);
        }
        wuow.commit();
    }
}

void ReplicatedFastCountManager::flushAsync() {
    std::lock_guard lock(_checkpointerMutex);
    if (_checkpointer) {
        _checkpointer->requestFlush();
    }
}

void ReplicatedFastCountManager::disablePeriodicWrites_ForTest() {
    _isUnderTest = true;
}

bool ReplicatedFastCountManager::isRunning_ForTest() {
    std::lock_guard lock(_checkpointerMutex);
    return _checkpointer && _checkpointer->isRunning_ForTest();
}

std::pair<SizeCountStore*, SizeCountTimestampStore*>
ReplicatedFastCountManager::getSizeCountStores_ForTest() const {
    return _getStores();
}

UUID ReplicatedFastCountManager::_UUIDForKey(const RecordId key) const {
    return UUID::parse(record_id_helpers::toBSONAs(key, "").firstElement()).getValue();
}

}  // namespace mongo::replicated_fast_count
