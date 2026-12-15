// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once


#include "mongo/bson/timestamp.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/record_id.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_committer.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_metrics.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_uncommitted_changes.h"
#include "mongo/db/replicated_fast_count/replicated_fast_size_count.h"
#include "mongo/db/replicated_fast_count/size_count_checkpoint_coordinator.h"
#include "mongo/db/replicated_fast_count/size_count_store.h"
#include "mongo/db/replicated_fast_count/size_count_timestamp_store.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/storage/container.h"
#include "mongo/db/storage/flush_all_files_observer.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/concurrency/with_lock.h"
#include "mongo/util/uuid.h"

#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

#include <boost/container/flat_map.hpp>
#include <boost/optional/optional.hpp>


namespace mongo::replicated_fast_count {

/**
 * Singleton `ServiceContext` decoration that facilitates initializing and committing collection
 * size and counts. This class also manages the lifetime of the background threads used for
 * writing collection size and count to disk.
 *
 * Terminology:
 * - Collection "count" refers to the number of documents in a collection.
 * - Collection "size" refers to the sum of the number of bytes in each documentat in a collection.
 * - The size and count are "replicated" because they are persisted in the oplog.
 * - The term "fast count" is historical but synonymous with "fast size" and "fast size count." All
 *   three terms refer to a cached, and therefore "fast," size or count value for a collection.
 *
 * Committed collection size and counts are accessible through the `Collection` and `RecordStore`
 * APIs.
 *
 * In the event of unclean shutdown, the oplog and two backing stores, `fast_count_metadata_store`
 * and `fast_count_metadata_timestamps_store`, are used to recover the correct collection size and
 * counts.
 */
class [[MONGO_MOD_PUBLIC]] ReplicatedFastCountManager : public FlushAllFilesObserver {
public:
    static ReplicatedFastCountManager& get(ServiceContext* svcCtx);

    ReplicatedFastCountManager() {
        initializeFastCountCommitFn();
    }

    /**
     * Opens and binds the metadata and timestamp RecordStores if the container stores are not yet
     * initialized and both container idents exist on disk. Must be called before startup().
     *
     * This function is idempotent and a no-op if either container ident is missing on disk.
     */
    void initializeContainerStores(OperationContext* opCtx);

    /**
     * Registers the fast count commit function that will be called on commit to apply the changes
     * to the in-memory metadata. This function is initialized in this way to avoid introducing a
     * circular dependency by having the UncommittedFastCountChanges class depend directly on
     * ReplicatedFastCountManager, since the former is depended on by the collection write path and
     * the latter depends on the collection write path.
     */
    void initializeFastCountCommitFn();

    /**
     * Creates the checkpoint coordinator and starts its background threads. Skips starting the
     * coordinator's threads when _isUnderTest is true.
     *
     * This function is idempotent when the coordinator is already running.
     */
    void startup(OperationContext* opCtx);

    /**
     * Signals the checkpoint coordinator to stop.
     *
     * This function is idempotent since shutdown() may be called when the coordinator was never
     * started or has already been shut down.
     */
    void shutdown(OperationContext* opCtx);

    /**
     * Initializes the in-memory collection size/count information stored in each collection's
     * `RecordStore`, and binds `_sizeCountStore` and `_timestampStore` via
     * `initializeContainerStores()` if they are not yet initialized and the container idents exist
     * on disk.
     *
     * This function combines the persisted size/count for each collection with any additional
     * size/count updates in the oplog since the last checkpoint.
     *
     * Call after catalog initialization. During rollback, recoverThrough bounds the scan
     * inclusively.
     */
    void initializeMetadata(OperationContext* opCtx,
                            boost::optional<Timestamp> recoverThrough = boost::none);

    /**
     * Derives every replicated-fast-count-eligible collection's in-memory `RecordStore` size/count
     * at the end of initial sync, after `populateFromInitialSync()` has seeded the local persisted
     * stores and the local oplog has been replayed.
     *
     * The caller must hold no conflicting locks; this acquires a MODE_IS GlobalLock internally.
     *
     * This runs after _sizeCountStore is initialized so it can use the SizeCountStore API directly
     * to read the fast count metadata + timestamp.
     * TODO (SERVER-133305): Can this be consolidated with initializeMetadata?
     */
    void finalizeMetadataFromInitialSync(OperationContext* opCtx);

    /**
     * Adjusts each collection's `RecordStore` by the corresponding delta in `changes`.
     *
     * This function updates the in-memory representation of each collection's size and count only.
     * It does not write anything to disk.
     */
    void commit(OperationContext* opCtx, UncommittedFastCountChangeMap& changes);

    /**
     * Returns the persisted singleton timestamp from the timestamp store, or boost::none if the
     * store is uninitialized or has no entry.
     *
     * This returns an optional because it is possible that we try find the timestamp before the
     * first flush persists one to disk.
     *
     * The caller must hold a MODE_IS GlobalLock.
     */
    boost::optional<Timestamp> findPersistedTimestampStoreTs(OperationContext* opCtx) const;

    /**
     * Returns the persisted size/count and validation hash, along with its `validAsOf` timestamp,
     * for the collection with `uuid`, or boost::none if the store is uninitialized or no entry
     * exists for that UUID.
     *
     * This returns an optional because it is possible that we try to find a uuid that is present in
     * the catalog but doesn't have a persisted fast count entry because it hasn't been flushed yet.
     * The returned hash is absent for an entry persisted without one.
     *
     * The caller must hold a MODE_IS GlobalLock.
     */
    boost::optional<std::pair<CollectionReplicatedMetadata, Timestamp>> findPersisted(
        OperationContext* opCtx, UUID uuid) const;

    /**
     * Returns a read-only cursor over every entry in the size/count store, keyed by collection
     * UUID, or nullptr if the store is uninitialized.
     *
     * The spans the cursor returns are unowned views and only valid until the next cursor call. The
     * caller must hold a MODE_IS GlobalLock for the lifetime of the cursor.
     */
    std::unique_ptr<StringKeyedContainer::Cursor> getSizeCountStoreCursor(
        OperationContext* opCtx) const;

    /**
     * Same as getSizeCountStoreCursor(), but over the timestamp store with an integer based key, or
     * nullptr if the store is uninitialized.
     */
    std::unique_ptr<IntegerKeyedContainer::Cursor> getTimestampStoreCursor(
        OperationContext* opCtx) const;

    /**
     * Public representation of a collection's persisted replicated fast count metadata.
     */
    struct FastCountEntry {
        Timestamp timestamp{0, 0};
        int64_t size{0};
        int64_t count{0};
        bool operator==(const FastCountEntry&) const = default;
    };

    /**
     * Populates the persisted `_sizeCountStore` and `_timestampStore` from data fetched during
     * initial sync. The provided entries overwrite any existing entries for the same UUIDs. If
     * `timestampStoreTs` is provided, `recordCheckpointAdvanced` is invoked after the WUOW commits
     * so the in-memory checkpoint gauge reflects the freshly persisted timestamp.
     *
     * The caller must hold a MODE_IX GlobalLock.
     */
    void populateFromInitialSync(OperationContext* opCtx,
                                 const std::vector<std::pair<UUID, FastCountEntry>>& entries,
                                 boost::optional<Timestamp> timestampStoreTs);

    /**
     * Signals the background thread to perform a flush.
     */
    void flushAsync();

    /**
     * FlushAllFilesObserver hook. Triggers an asynchronous flush when invoked.
     */
    void onFlushAllFiles() override {
        flushAsync();
    }

    /**
     * Disables periodic background writes of metadata for testing purposes. Must be called before
     * startup().
     */
    void disablePeriodicWrites_ForTest();

    /**
     * Returns true if the checkpoint coordinator has been started and not yet shut down.
     */
    bool isRunning_ForTest();

    /**
     * Returns raw pointers to the metadata and timestamp SizeCount[Timestamp]Store's. Intended for
     * tests that need access to the underlying RecordStore objects when testing the container path.
     */
    std::pair<SizeCountStore*, SizeCountTimestampStore*> getSizeCountStores_ForTest() const;

private:
    using SizeCountAccumulator = absl::flat_hash_map<UUID, CollectionSizeCount>;

    /**
     * Populates the `accumulator` with the values persisted in the internal fast count collection.
     * Returns the number of records that were scanned.
     */
    int _hydrateMetadataFromCollection(OperationContext* opCtx,
                                       SizeCountAccumulator& accumulator,
                                       const CollectionOrViewAcquisition& acquisition);

    /**
     * Same as _hydrateMetadataFromCollection, but reads from the container's backing RecordStore.
     */
    int _hydrateMetadataFromContainer(OperationContext* opCtx,
                                      SizeCountAccumulator& accumulator,
                                      const RecordStore::RecordStoreContainer& recordStore);

    UUID _UUIDForKey(RecordId key) const;

    /**
     * Returns oplog visible timestamp if 'gSkipReplicatedMetadataStartupOplogScan' is set.
     * Otherwise, returns none.
     */
    boost::optional<Timestamp> _computeSkipTimestamp(OperationContext* opCtx);

    /**
     * Used to force synchronous writes in tests.
     */
    bool _isUnderTest = false;

    /**
     * Returns true if both `_sizeCountStore` and `_timestampStore` are initialized. Must be called
     * while holding `_containerStoresMutex`.
     */
    bool _areContainerStoresInitialized(WithLock) const;

    /**
     * Returns raw pointers to `_sizeCountStore` and `_timestampStore` (or `{nullptr, nullptr}` if
     * uninitialized) under `_containerStoresMutex`. Once bound, the stores live for the lifetime
     * of the manager.
     */
    std::pair<SizeCountStore*, SizeCountTimestampStore*> _getStores() const;

    /**
     * Guards initialization and lookup of _sizeCountStore and _timestampStore.
     */
    mutable std::mutex _containerStoresMutex;

    /**
     * Interface for reads / writes to the fast count metadata store.
     */
    std::unique_ptr<SizeCountStore> _sizeCountStore = nullptr;

    /**
     * Interface for reads / writes to the fast count timestamp store.
     */
    std::unique_ptr<SizeCountTimestampStore> _timestampStore = nullptr;

    /**
     * Guards _checkpointer.
     */
    mutable std::mutex _checkpointerMutex;

    /**
     * Maintains the oplog tailer and checkpoint flusher threads. The lifetime of _checkpointer
     * is equal to one primary term.
     */
    std::unique_ptr<SizeCountCheckpointCoordinator> _checkpointer;
};

}  // namespace mongo::replicated_fast_count
