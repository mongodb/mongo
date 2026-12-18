// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#pragma once

#include "mongo/base/status.h"
#include "mongo/db/collection_crud/container_write.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog_entry.h"
#include "mongo/db/sorter/sorter.h"
#include "mongo/db/storage/key_string/key_string.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/storage/sorted_data_interface.h"
#include "mongo/util/duration.h"
#include "mongo/util/modules.h"
#include "mongo/util/timer.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <boost/optional.hpp>

[[MONGO_MOD_PUBLIC]];
namespace mongo::index_builds::loader {

using SortedKeyData = std::pair<key_string::Value, NullValue>;
using SortedKeyIterator = sorter::Iterator<key_string::Value, NullValue>;

/**
 * State of an index build that loadSortedKeys() reads or updates.
 */
struct IndexState {
    NamespaceString& ns;
    key_string::Value& previousKey;
    std::unique_ptr<SortedDataBuilderInterface>& builder;
    const std::string_view progressMessage;
    const std::string& indexName;
    const int64_t keysInserted;
    const bool hasMultiKeyMetadataKeys;
    const KeyFormat keyFormat;

    // The index being loaded.
    SortedDataInterface& sortedDataInterface;
    // True if keys are written through replicated container writes, as in a primary-driven index
    // build. Otherwise they are written through 'builder'.
    const bool replicateContainerWrites;
    // Unset until the load is past any keys that were already written, after which writes can be
    // blind. Kept here so it persists across batches and calls.
    boost::optional<container_write::NonexistentKeyGuarantee>& nonexistentKeyGuarantee;
};

/**
 * Operations on the caller's index that loadSortedKeys() delegates to.
 */
struct Callbacks {
    std::function<Status(const RecordId&)> onDuplicateRecord;
    std::function<void(
        const Timer&, int64_t* keys, int64_t* bytes, Microseconds* lastUpdated, bool force)>
        updateMetrics;
    // Called for a duplicate key that is inserted because duplicates are allowed.
    std::function<Status(const CollectionPtr&, const key_string::View&)> onDuplicateKeyInserted;
    // Number of key insertions between calls to 'yield'. Zero means never yield.
    int32_t yieldIterations;
    // Called to release and reacquire locks. Returns the collection and index entry to continue
    // with.
    std::function<std::pair<const CollectionPtr*, const IndexCatalogEntry*>(OperationContext*)>
        yield;
    int64_t onNKeysLoadedFnInterval;
    std::function<void()> onNKeysLoaded;
    // Called after each batch is committed with the number of keys and bytes in it.
    std::function<void(int64_t keysWritten, int64_t bytesWritten)> onBatchCommitted;
};

/**
 * Drains the sorted keys in 'it' into the index, in batches, yielding every
 * 'callbacks.yieldIterations' keys.
 */
Status loadSortedKeys(OperationContext* opCtx,
                      RecoveryUnit& ru,
                      const CollectionPtr* collection,
                      const IndexCatalogEntry* entry,
                      IndexState& state,
                      SortedKeyIterator& it,
                      const Callbacks& callbacks,
                      const Timer& timer,
                      bool dupsAllowed,
                      size_t keyBatchSize,
                      size_t keyBatchBytes);

}  // namespace mongo::index_builds::loader
