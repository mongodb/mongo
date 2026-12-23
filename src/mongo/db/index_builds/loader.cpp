// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/index_builds/loader.h"

#include "mongo/base/error_codes.h"
#include "mongo/db/collection_crud/container_write.h"
#include "mongo/db/curop.h"
#include "mongo/db/index_builds/index_build_key_metrics.h"
#include "mongo/db/record_id_helpers.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/shard_role/shard_catalog/index_descriptor.h"
#include "mongo/db/storage/index_entry_comparison.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/progress_meter.h"
#include "mongo/util/str.h"

#include <algorithm>
#include <span>
#include <tuple>
#include <vector>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kCommand

namespace mongo {

MONGO_FAIL_POINT_DEFINE(hangIndexBuildDuringBulkLoadPhase);
MONGO_FAIL_POINT_DEFINE(hangIndexBuildDuringBulkLoadPhaseSecond);

namespace index_builds::loader {
namespace {

void debugEnsureSorted(const IndexState& state, const SortedKeyData& data) {
    if (data.first.compare(state.previousKey) < 0) {
        LOGV2_FATAL_NOTRACE(31171,
                            "Expected the next key to be greater than or equal to the previous key",
                            "nextKey"_attr = data.first.toString(),
                            "previousKey"_attr = state.previousKey.toString(),
                            "index"_attr = state.indexName);
    }
}

/**
 * Returns true if 'data' is a duplicate of the previously loaded key. May write to repair the state
 * of a duplicate, which can fail.
 */
bool duplicateCheck(OperationContext* opCtx,
                    const IndexState& state,
                    const Callbacks& callbacks,
                    const IndexCatalogEntry* entry,
                    const SortedKeyData& data,
                    bool dupsAllowed) {
    // Duplicate checking is only applicable to unique (including id) indexes
    if (!entry->descriptor()->unique()) {
        return false;
    }

    auto& key = data.first;
    int cmpData = key.compareWithoutRecordId(state.previousKey, state.keyFormat);
    if (cmpData != 0) {
        invariant(cmpData > 0);
        return false;
    }

    if (dupsAllowed) {
        return true;
    }

    RecordId recordId = key_string::decodeRecordIdAtEnd(key.getView(), state.keyFormat);

    if (callbacks.onDuplicateRecord) {
        uassertStatusOK(callbacks.onDuplicateRecord(recordId));
        return true;
    }

    // Otherwise we just report the duplicate error
    BSONObj dupKey = key_string::toBson(key, state.sortedDataInterface.getOrdering());
    uassertStatusOK(buildDupKeyErrorStatus(dupKey.getOwned(),
                                           entry->getNSSFromCatalog(opCtx),
                                           entry->descriptor()->indexName(),
                                           entry->descriptor()->keyPattern(),
                                           entry->descriptor()->collation()));
    MONGO_COMPILER_UNREACHABLE;  // The status will never be OK
}

/**
 * Inserts key into the index. Returns true if successfully inserted, or false on a KeyExists
 * error.
 */
bool addKey(OperationContext* opCtx,
            RecoveryUnit& ru,
            IndexState& state,
            const key_string::View& key,
            boost::optional<container_write::CanAcceptContainerWritesGuarantee> wg) {
    if (state.replicateContainerWrites) {
        auto status = container_write::insert(opCtx,
                                              ru,
                                              state.sortedDataInterface.getContainer(),
                                              key.getKeyAndRecordIdView(),
                                              key.getTypeBitsView(),
                                              wg,
                                              state.nonexistentKeyGuarantee);
        if (status == ErrorCodes::KeyExists) {
            // The key was already inserted by a previous loader on this same container.
            return false;
        } else if (!state.nonexistentKeyGuarantee && status.isOK()) {
            // We've reached the end of any keys previously inserted. From this point forward, we
            // can assume that the keys we're inserting do not already exist in the container.
            state.nonexistentKeyGuarantee.emplace();
        }
        uassertStatusOK(status);
        return true;
    }

    if (!state.builder) {
        state.builder = state.sortedDataInterface.makeBulkBuilder(opCtx, ru);
    }
    state.builder->addKey(ru, key);
    return true;
}

/**
 * Inserts a range of keys into the index. Returns the number of keys inserted, which is less than
 * 'keys.size()' if any of them was already present in the container. 'keyViews' and
 * 'typeBitsViews' are scratch space, reused across calls.
 */
int64_t addKeys(OperationContext* opCtx,
                RecoveryUnit& ru,
                IndexState& state,
                std::span<const key_string::Value> keys,
                std::vector<std::span<const char>>& keyViews,
                std::vector<std::span<const char>>& typeBitsViews) {
    int64_t keysAdded = 0;
    size_t i = 0;
    const auto writeGuarantee = state.replicateContainerWrites
        ? boost::make_optional(
              container_write::CanAcceptContainerWritesGuarantee::assertCanAcceptContainerWrites(
                  opCtx))
        : boost::none;
    // Until the NonexistentKeyGuarantee is established the keys have to go in one at a time, via
    // the single-key path.
    for (; !state.nonexistentKeyGuarantee && i < keys.size(); ++i) {
        if (addKey(opCtx, ru, state, keys[i], writeGuarantee)) {
            ++keysAdded;
        }
    }

    // Early exit if this inserted all keys.
    if (i == keys.size()) {
        return keysAdded;
    }

    // Past that point the writes are blind, so the whole remaining range can go in as one batched
    // insert sharing a single cursor.
    keyViews.clear();
    typeBitsViews.clear();
    keyViews.reserve(keys.size() - i);
    typeBitsViews.reserve(keys.size() - i);

    for (const auto& key : keys.subspan(i)) {
        // The View borrows from the Value, which lives in the caller's batch for the duration of
        // this call, so the spans collected here stay valid through the insert below.
        key_string::View view{key};
        keyViews.push_back(view.getKeyAndRecordIdView());
        typeBitsViews.push_back(view.getTypeBitsView());
    }

    uassertStatusOK(container_write::insert(opCtx,
                                            ru,
                                            state.sortedDataInterface.getContainer(),
                                            keyViews,
                                            typeBitsViews,
                                            writeGuarantee,
                                            state.nonexistentKeyGuarantee));

    return keysAdded + static_cast<int64_t>(keyViews.size());
}

}  // namespace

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
                      size_t keyBatchBytes) {
    uassert(ErrorCodes::BadValue,
            "onNKeysLoadedFnInterval must be >= 1",
            callbacks.onNKeysLoadedFnInterval >= 1);

    state.ns = entry->getNSSFromCatalog(opCtx);

    ProgressMeterHolder pm;
    {
        std::unique_lock<Client> lk(*opCtx->getClient());
        pm.set(lk,
               CurOp::get(opCtx)->setProgress(
                   lk, state.progressMessage, state.keysInserted, /*secondsBetween=*/3),
               opCtx);
    }

    RecordId wildcardMultikeyMetadataRecordId = record_id_helpers::reservedIdFor(
        record_id_helpers::ReservationId::kWildcardMultikeyMetadataId, state.keyFormat);

    int64_t iterations = 0;

    std::vector<key_string::Value> batch;
    std::vector<std::span<const char>> keyViews;
    std::vector<std::span<const char>> typeBitsViews;
    size_t bytesInBatch = 0;
    int64_t nKeys = 0;
    int64_t keysCounted = 0;
    int64_t bytesCounted = 0;
    Microseconds durationLastUpdated{0};

    auto loadBatch = [&]() {
        if (batch.empty()) {
            return;
        }
        auto keysInserted = writeConflictRetry(opCtx, "addingKey", state.ns, [&] {
            WriteUnitOfWork wunit(opCtx);
            int64_t keysAdded = addKeys(opCtx, ru, state, batch, keyViews, typeBitsViews);
            wunit.commit();
            return keysAdded;
        });
        nKeys += keysInserted;
        keysCounted += batch.size();
        bytesCounted += bytesInBatch;
        callbacks.onBatchCommitted(static_cast<int64_t>(batch.size()),
                                   static_cast<int64_t>(bytesInBatch));
        batch.clear();
        bytesInBatch = 0;
        updateProcessedMetrics(IndexBuildPhaseEnum::kBulkLoad,
                               timer,
                               &keysCounted,
                               &bytesCounted,
                               &durationLastUpdated,
                               false);
        if (nKeys >= callbacks.onNKeysLoadedFnInterval) {
            callbacks.onNKeysLoaded();
            nKeys = 0;
        }
    };

    ON_BLOCK_EXIT([&] {
        updateProcessedMetrics(IndexBuildPhaseEnum::kBulkLoad,
                               timer,
                               &keysCounted,
                               &bytesCounted,
                               &durationLastUpdated,
                               true);
    });

    while (it.more()) {
        opCtx->checkForInterrupt();

        auto failPointHang = [opCtx, iterations, &indexName = state.indexName](FailPoint& fp) {
            fp.executeIf(
                [&fp, opCtx, iterations, &indexName](const BSONObj& data) {
                    LOGV2(4924400,
                          "Hanging index build during bulk load phase",
                          "iteration"_attr = iterations,
                          "index"_attr = indexName);

                    fp.pauseWhileSet(opCtx);
                },
                [iterations, &indexName](const BSONObj& data) {
                    auto indexNames = data.getObjectField("indexNames");
                    return iterations == data["iteration"].numberLong() &&
                        std::any_of(indexNames.begin(),
                                    indexNames.end(),
                                    [&indexName](const auto& elem) {
                                        return indexName == elem.String();
                                    });
                });
        };
        failPointHang(hangIndexBuildDuringBulkLoadPhase);
        failPointHang(hangIndexBuildDuringBulkLoadPhaseSecond);

        auto data = it.next();
        if (kDebugBuild) {
            debugEnsureSorted(state, data);
        }

        // If any multikey metadata keys were created, there could be duplicates if two documents
        // have the same shapes resulting in identical multikey paths. Compare the full KeyString
        // because all these keys share the same dummy RecordId.
        if (state.hasMultiKeyMetadataKeys && data.first.compare(state.previousKey) == 0) {
            RecordId recordId =
                key_string::decodeRecordIdAtEnd(data.first.getView(), state.keyFormat);
            tassert(11480600,
                    str::stream() << "Duplicate key " << data.first.toString()
                                  << " with unexpected RecordId " << recordId.toString(),
                    recordId == wildcardMultikeyMetadataRecordId);
            continue;
        }

        // Before attempting to insert, check if this key is a duplicate of the previous one
        // inserted. The duplicate check may attempt to perform a write to repair the state, which
        // can potentially fail.
        bool isDup;
        try {
            isDup = duplicateCheck(opCtx, state, callbacks, entry, data, dupsAllowed);
        } catch (DBException& e) {
            return e.toStatus();
        }

        if (isDup && !dupsAllowed) {
            // The duplicate check took care of processing this duplicate key, so we don't need to
            // do anything.
            continue;
        }

        state.previousKey = data.first;

        if (isDup) {
            if (auto status = callbacks.onDuplicateKeyInserted(*collection, data.first);
                !status.isOK())
                return status;
        }

        try {
            bytesInBatch += data.first.getSize();
            batch.push_back(std::move(data.first));
            if (batch.size() >= keyBatchSize || bytesInBatch >= keyBatchBytes || !it.more()) {
                loadBatch();
            }
        } catch (DBException& e) {
            batch.clear();
            bytesInBatch = 0;
            Status status = e.toStatus();
            // Duplicates are checked before inserting.
            invariant(status.code() != ErrorCodes::DuplicateKey);
            return status;
        }

        // Yield locks every 'callbacks.yieldIterations' key insertions.
        if (callbacks.yieldIterations > 0 && (++iterations % callbacks.yieldIterations == 0)) {
            loadBatch();
            std::tie(collection, entry) = callbacks.yield(opCtx);
        }

        {
            std::unique_lock<Client> lk(*opCtx->getClient());
            // If we're here either it's a dup and we're cool with it or the addKey went
            // just fine.
            pm.get(lk)->hit();
        }
    }

    // Final flush of any remaining batched keys.
    loadBatch();

    {
        std::unique_lock<Client> lk(*opCtx->getClient());
        pm.get(lk)->finished();
    }

    state.builder.reset();

    LOGV2(20685,
          "Index build: inserted keys from external sorter into index",
          logAttrs(state.ns),
          "index"_attr = state.indexName,
          "keysInserted"_attr = state.keysInserted,
          "duration"_attr = duration_cast<Milliseconds>(timer.elapsed()));
    return Status::OK();
}

}  // namespace index_builds::loader
}  // namespace mongo
