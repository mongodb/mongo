// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/db/validate/key_string_index_consistency.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/util/builder.h"
#include "mongo/bson/util/builder_fwd.h"
#include "mongo/db/client.h"
#include "mongo/db/index/geo/geo_key_extraction_failure_info.h"
#include "mongo/db/index/index_access_method.h"
#include "mongo/db/index/preallocated_container_pool.h"
#include "mongo/db/index_names.h"
#include "mongo/db/index_repair.h"
#include "mongo/db/multi_key_path_tracker.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/record_id_helpers.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog.h"
#include "mongo/db/shard_role/shard_catalog/index_descriptor.h"
#include "mongo/db/storage/index_entry_comparison.h"
#include "mongo/db/storage/key_format.h"
#include "mongo/db/storage/key_string/key_string.h"
#include "mongo/db/storage/record_store.h"
#include "mongo/db/storage/sorted_data_interface.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/db/validate/validate_gen.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/compiler.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/decorable.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/shared_buffer_fragment.h"
#include "mongo/util/str.h"
#include "mongo/util/string_map.h"
#include "mongo/util/testing_proctor.h"
#include "mongo/util/uuid.h"

#include <algorithm>
#include <cstdint>

#include <absl/container/node_hash_map.h>
#include <boost/container/flat_set.hpp>
#include <boost/container/small_vector.hpp>
#include <boost/container/vector.hpp>
#include <boost/move/algo/move.hpp>
#include <boost/move/utility_core.hpp>
#include <boost/optional/optional.hpp>
#include <fmt/format.h>
// IWYU pragma: no_include "boost/container/detail/flat_tree.hpp"
// IWYU pragma: no_include "boost/intrusive/detail/algorithm.hpp"
// IWYU pragma: no_include "boost/intrusive/detail/iterator.hpp"
// IWYU pragma: no_include "boost/move/algo/detail/set_difference.hpp"
// IWYU pragma: no_include "boost/move/detail/iterator_to_raw_pointer.hpp"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kStorage


namespace mongo {

namespace {

MONGO_FAIL_POINT_DEFINE(crashOnMultikeyValidateFailure);
MONGO_FAIL_POINT_DEFINE(failIndexKeyOrdering);
MONGO_FAIL_POINT_DEFINE(failIndexTraversal);

StringSet::hasher hash;

BSONObj _rehydrateKey(const BSONObj& keyPattern, const BSONObj& indexKey) {
    // We need to rehydrate the indexKey for improved readability.
    // {"": ObjectId(...)} -> {"_id": ObjectId(...)}
    auto keysIt = keyPattern.begin();
    auto valuesIt = indexKey.begin();

    BSONObjBuilder b;
    while (keysIt != keyPattern.end()) {
        // keysIt and valuesIt must have the same number of elements.
        invariant(valuesIt != indexKey.end());
        b.appendAs(*valuesIt, keysIt->fieldName());
        keysIt++;
        valuesIt++;
    }

    return b.obj();
}

// Keys built in a shared pool pin the whole pool block, so anything retained past the traversal
// gets a copy sized to the key alone.
key_string::Value ownedCopy(const key_string::Value& ks) {
    return key_string::Value::makeValue(
        ks.getVersion(), ks.getViewWithoutRecordId(), ks.getRecordIdView(), ks.getTypeBitsView());
}

KeyStringEntry copyToPool(const SortedDataKeyValueView& view, SharedBufferFragmentBuilder& pool) {
    const auto ks = view.getKeyStringWithoutRecordIdView();
    const auto rid = view.getRecordIdView();
    const auto typeBits = view.getTypeBitsView();
    const size_t size = ks.size() + rid.size() + typeBits.size();

    const RecordId* id = view.getRecordId();
    tassert(11910100, "Index cursor view is missing its RecordId", id && id->isValid());

    pool.start(size);
    char* out = std::copy(ks.begin(), ks.end(), pool.get());
    out = std::copy(rid.begin(), rid.end(), out);
    std::copy(typeBits.begin(), typeBits.end(), out);

    return KeyStringEntry(key_string::Value(view.getVersion(),
                                            static_cast<int32_t>(ks.size() + rid.size()),
                                            static_cast<int32_t>(rid.size()),
                                            pool.finish(size)),
                          *id);
}

}  // namespace

IndexInfo::IndexInfo(const IndexCatalogEntry& entry)
    : _entry(entry.shared_from_this()),
      _indexNameHash(hash(entry.descriptor()->indexName())),
      _ord(Ordering::make(entry.descriptor()->keyPattern())) {}

void KeyStringIndexConsistency::setSecondPhase() {
    invariant(_phase == Phase::kFirst);
    _phase = Phase::kSecond;
}

KeyStringIndexConsistency::KeyStringIndexConsistency(
    OperationContext* opCtx,
    collection_validation::ValidateState* validateState,
    size_t numHashBuckets)
    : _validateState(validateState), _indexKeyBuckets(numHashBuckets) {
    invariant(validateState);
    for (const auto& indexIdent : _validateState->getIndexIdents()) {
        const auto entry =
            validateState->getCollection()->getIndexCatalog()->findIndexByIdent(opCtx, indexIdent);
        _indexesInfo.emplace(entry->descriptor()->indexName(), IndexInfo(*entry));
    }
}

KeyStringIndexConsistency::KeyStringIndexConsistency(const KeyStringIndexConsistency& other)
    : _validateState(other._validateState),
      _indexKeyBuckets(other._indexKeyBuckets),
      _phase(other._phase),
      _indexesInfo(other._indexesInfo),
      _totalIndexKeys(other._totalIndexKeys) {
    // _missingIndexEntries and _extraIndexEntries store IndexInfo* pointers that point into
    // _indexesInfo. We cannot copy them verbatim — the pointers would refer to other._indexesInfo,
    // which may be destroyed before this object. Rebuild them with pointers into our own
    // _indexesInfo.
    for (const auto& [key, recordId] : other._missingIndexEntries) {
        IndexInfo* newPtr = &_indexesInfo.at(key.first->getEntry().descriptor()->indexName());
        _missingIndexEntries.insert({{newPtr, key.second}, recordId});
    }
    for (const auto& [key, recordIds] : other._extraIndexEntries) {
        IndexInfo* newPtr = &_indexesInfo.at(key.first->getEntry().descriptor()->indexName());
        _extraIndexEntries.insert({{newPtr, key.second}, recordIds});
    }
}

KeyStringIndexConsistency& KeyStringIndexConsistency::operator=(
    const KeyStringIndexConsistency& other) {
    if (this != &other) {
        // Copy-and-move: the copy constructor fixes up all IndexInfo* pointers into the new
        // _indexesInfo. Moving into *this then preserves those addresses because std::map move
        // transfers ownership of existing nodes without relocating them.
        *this = KeyStringIndexConsistency(other);
    }
    return *this;
}

void KeyStringIndexConsistency::merge(const KeyStringIndexConsistency& other) {
    // Merging is only valid while both objects are still in the first (counting) phase. The
    // second-phase state (_missingIndexEntries/_extraIndexEntries) has ordering dependencies and is
    // never produced by a parallel record-store scan, so it is intentionally not merged.
    uassert(12880000,
            "Merge results are only valid in phase 1",
            _phase == Phase::kFirst && other._phase == Phase::kFirst);
    uassert(12880001,
            "Merge results indexKeyBuckets must have identical size",
            _indexKeyBuckets.size() == other._indexKeyBuckets.size());
    uassert(12880002,
            "Merge results must have identical UUID",
            _validateState->uuid() == other._validateState->uuid());
    uassert(
        12880003,
        "Merge results must have identical index keys",
        _indexesInfo.size() == other._indexesInfo.size() &&
            std::all_of(
                _indexesInfo.begin(),
                _indexesInfo.end(),
                // NOTE: this relies on the map being sorted.  The iterator from other._indexesInfo
                // should match the key from this->_indexesInfo exactly while checking in-place.
                [otherIt = other._indexesInfo.begin()](const auto& indexInfo) mutable {
                    return indexInfo.first == (otherIt++)->first;
                }));

    // Copy into a temporary. This may be more expensive than modifying in place due to the initial
    // copy, however it protects against potentially throwing in the body which would leave *this
    // partially modified.
    KeyStringIndexConsistency tmp = *this;

    // The per-bucket counts form an order-independent additive hash: the document scan increments
    // and the index scan decrements the same buckets, and the final mismatch check is `!= 0`.
    // Modular uint32 addition is associative and commutative, so summing partials is identical to
    // having accumulated them all on a single object.
    for (size_t i = 0; i < tmp._indexKeyBuckets.size(); ++i) {
        tmp._indexKeyBuckets[i].indexKeyCount += other._indexKeyBuckets[i].indexKeyCount;
        tmp._indexKeyBuckets[i].bucketSizeBytes += other._indexKeyBuckets[i].bucketSizeBytes;
    }

    // Every consistency object is constructed from the same set of indexes, so the index-name keys
    // match exactly.
    for (auto& [indexName, src] : other._indexesInfo) {
        IndexInfo& dst = tmp._indexesInfo.at(indexName);
        dst.numRecords += src.numRecords;
        // numKeys is only populated by the index scan, so it is 0 for record-store partials; summed
        // here for generality.
        dst.numKeys += src.numKeys;
        dst.multikeyDocs = dst.multikeyDocs || src.multikeyDocs;

        if (src.docMultikeyPaths.size()) {
            if (dst.docMultikeyPaths.size()) {
                MultikeyPathTracker::mergeMultikeyPaths(&dst.docMultikeyPaths,
                                                        src.docMultikeyPaths);
            } else {
                dst.docMultikeyPaths = src.docMultikeyPaths;
            }
        }

        dst.hashedMultikeyMetadataPaths.insert(src.hashedMultikeyMetadataPaths.begin(),
                                               src.hashedMultikeyMetadataPaths.end());
    }

    tmp._totalIndexKeys += other._totalIndexKeys;

    // Swap to atomically complete the merge.
    std::swap(*this, tmp);
}

void KeyStringIndexConsistency::addMultikeyMetadataPath(const key_string::Value& ks,
                                                        IndexInfo& indexInfo) {
    auto hash = _hashKeyString(ks, indexInfo.indexNameHash());
    if (MONGO_unlikely(_validateState->getOptions().logDiagnostics)) {
        LOGV2(6208500,
              "[validate](multikeyMetadataPath) Adding with the hash",
              "hash"_attr = hash,
              "keyString"_attr = ks.toString());
    }
    indexInfo.hashedMultikeyMetadataPaths.emplace(hash);
}

void KeyStringIndexConsistency::removeMultikeyMetadataPath(const key_string::Value& ks,
                                                           IndexInfo& indexInfo) {
    auto hash = _hashKeyString(ks, indexInfo.indexNameHash());
    if (MONGO_unlikely(_validateState->getOptions().logDiagnostics)) {
        LOGV2(6208501,
              "[validate](multikeyMetadataPath) Removing with the hash",
              "hash"_attr = hash,
              "keyString"_attr = ks.toString());
    }
    indexInfo.hashedMultikeyMetadataPaths.erase(hash);
}

size_t KeyStringIndexConsistency::getMultikeyMetadataPathCount(IndexInfo& indexInfo) {
    return indexInfo.hashedMultikeyMetadataPaths.size();
}

bool KeyStringIndexConsistency::haveEntryMismatch() const {
    bool haveMismatch =
        std::any_of(_indexKeyBuckets.begin(),
                    _indexKeyBuckets.end(),
                    [](const IndexKeyBucket& bucket) -> bool { return bucket.indexKeyCount; });

    if (haveMismatch && _validateState->getOptions().logDiagnostics) {
        for (size_t i = 0; i < _indexKeyBuckets.size(); i++) {
            if (_indexKeyBuckets[i].indexKeyCount == 0) {
                continue;
            }

            LOGV2(7404500,
                  "[validate](bucket entry mismatch)",
                  "hash"_attr = i,
                  "indexKeyCount"_attr = _indexKeyBuckets[i].indexKeyCount,
                  "bucketBytesSize"_attr = _indexKeyBuckets[i].bucketSizeBytes);
        }
    }

    return haveMismatch;
}

void KeyStringIndexConsistency::repairIndexEntries(OperationContext* opCtx,
                                                   ValidateResults& results) {
    invariant(_validateState->getIndexIdents().size() > 0);
    for (auto it = _missingIndexEntries.begin(); it != _missingIndexEntries.end();) {
        const key_string::Value& ks = it->first.second;
        const KeyFormat keyFormat = _validateState->getCollection()->getRecordStore()->keyFormat();

        const std::string& indexName = it->first.first->getEntry().descriptor()->indexName();
        const auto entry =
            _validateState->getCollection()->getIndexCatalog()->findIndexByName(opCtx, indexName);
        int64_t numInserted = index_repair::repairMissingIndexEntry(opCtx,
                                                                    entry,
                                                                    ks,
                                                                    keyFormat,
                                                                    _validateState->nss(),
                                                                    _validateState->getCollection(),
                                                                    &results);
        getIndexInfo(indexName).numKeys += numInserted;
        it = _missingIndexEntries.erase(it);
    }

    if (results.getNumInsertedMissingIndexEntries() > 0) {
        results.addWarning(str::stream()
                           << "Inserted " << results.getNumInsertedMissingIndexEntries()
                           << " missing index entries.");
    }
    if (results.getNumDocumentsMovedToLostAndFound() > 0) {
        const NamespaceString lostAndFoundNss = NamespaceString::makeLocalCollection(
            "lost_and_found." + _validateState->getCollection()->uuid().toString());
        results.addWarning(str::stream()
                           << "Removed " << results.getNumDocumentsMovedToLostAndFound()
                           << " duplicate documents to resolve "
                           << results.getNumDocumentsMovedToLostAndFound() +
                               results.getNumOutdatedMissingIndexEntry()
                           << " missing index entries. Removed documents can be found in '"
                           << lostAndFoundNss.toStringForErrorMsg() << "'.");
    }
}

void KeyStringIndexConsistency::addIndexEntryErrors(OperationContext* opCtx,
                                                    ValidateResults& results) {
    invariant(_phase == Phase::kSecond);

    // Inform which indexes have inconsistencies and add the BSON objects of the inconsistent
    // index entries to the results vector.
    int numMissingIndexEntryErrors = _missingIndexEntries.size();

    // Track which indexes should get custom error messages from their access methods.
    std::map<std::string, std::pair<std::string, std::string>> indexesWithCustomErrors;

    for (const auto& [missingIndexKey, missingRecordId] : _missingIndexEntries) {
        const IndexInfo& info = *missingIndexKey.first;
        const std::string& indexName = info.getEntry().descriptor()->indexName();

        // Check if the access method has an alternative explanation for this missing entry.
        const auto entry =
            _validateState->getCollection()->getIndexCatalog()->findIndexByName(opCtx, indexName);
        if (entry) {
            auto accessMethod = entry->accessMethod()->asSortedData();
            if (accessMethod) {
                if (accessMethod->shouldCheckMissingIndexEntryAlternative(opCtx, *entry)) {
                    auto record = _validateState->getSeekRecordStoreCursor()->seekExact(
                        opCtx, missingRecordId);
                    if (record) {
                        BSONObj document = record->data.toBson();
                        auto alternative = accessMethod->checkMissingIndexEntryAlternative(
                            opCtx, *entry, missingIndexKey.second, missingRecordId, document);
                        if (alternative) {
                            indexesWithCustomErrors[indexName] = *alternative;
                            continue;  // Skip normal error reporting for this entry.
                        }
                    }
                }
            }
        }

        // Mark the error as an inconsistency.
        _foundInconsistency(opCtx,
                            missingIndexKey,
                            missingRecordId,
                            results,
                            /*isMissing=*/true);

        if (!results.getIndexResultsMap().at(indexName).isValid()) {
            continue;
        }
        StringBuilder ss;
        ss << "Index with name '" << indexName << "' has inconsistencies.";
        results.getIndexResultsMap().at(indexName).addError(ss.str(), false);
    }

    // Add custom error messages for indexes that need upgrades.
    for (const auto& [indexName, messages] : indexesWithCustomErrors) {
        results.getIndexResultsMap().at(indexName).addError(messages.first, false);
        results.addWarning(messages.second);
    }

    int numExtraIndexEntryErrors = 0;
    for (const auto& item : _extraIndexEntries) {
        numExtraIndexEntryErrors += item.second.size();
        for (const auto& entry : item.second) {
            _foundInconsistency(opCtx,
                                item.first,
                                entry,
                                results,
                                /*isMissing=*/false);

            const std::string& indexName = item.first.first->getEntry().descriptor()->indexName();
            if (!results.getIndexResultsMap().at(indexName).isValid()) {
                continue;
            }

            StringBuilder ss;
            ss << "Index with name '" << indexName << "' has inconsistencies.";
            results.getIndexResultsMap().at(indexName).addError(ss.str(), false);
        }
    }

    // Inform how many inconsistencies were detected.
    if (numMissingIndexEntryErrors > 0) {
        StringBuilder ss;
        ss << "Detected " << numMissingIndexEntryErrors << " missing index entries.";
        results.addWarning(ss.str());
    }

    if (numExtraIndexEntryErrors > 0) {
        StringBuilder ss;
        ss << "Detected " << numExtraIndexEntryErrors << " extra index entries.";
        results.addWarning(ss.str());
    }
}

void KeyStringIndexConsistency::addDocumentMultikeyPaths(IndexInfo& indexInfo,
                                                         const MultikeyPaths& newPaths) {
    invariant(newPaths.size());
    if (indexInfo.docMultikeyPaths.size()) {
        MultikeyPathTracker::mergeMultikeyPaths(&indexInfo.docMultikeyPaths, newPaths);
    } else {
        // Instantiate the multikey paths. Also indicates that this index uses multikeyPaths.
        indexInfo.docMultikeyPaths = newPaths;
    }
}

void KeyStringIndexConsistency::addDocKey(OperationContext* opCtx,
                                          const key_string::Value& ks,
                                          IndexInfo& indexInfo,
                                          const RecordId& recordId,
                                          ValidateResults& results) {
    const auto rawHash = ks.hash(indexInfo.indexNameHash());
    const auto numBuckets = _indexKeyBuckets.size();
    const auto hashLower = rawHash % numBuckets;
    const auto hashUpper = (rawHash / numBuckets) % numBuckets;
    auto& lower = _indexKeyBuckets[hashLower];
    auto& upper = _indexKeyBuckets[hashUpper];

    if (_phase == Phase::kFirst) {
        // During the first phase of validation we only keep track of the count for the document
        // keys encountered.
        ++lower.indexKeyCount;
        lower.bucketSizeBytes += ks.getSize();
        ++upper.indexKeyCount;
        upper.bucketSizeBytes += ks.getSize();
        ++indexInfo.numRecords;

        if (MONGO_unlikely(_validateState->getOptions().logDiagnostics)) {
            LOGV2(4666602,
                  "[validate](record) Adding with hashes",
                  "hashUpper"_attr = hashUpper,
                  "hashLower"_attr = hashLower);
            const BSONObj& keyPatternBson = (indexInfo.getEntry().descriptor()->keyPattern());
            auto keyStringBson =
                key_string::toBsonSafe(ks.getView(), indexInfo.ord(), ks.getTypeBits());
            key_string::logKeyString(
                recordId, ks, keyPatternBson, keyStringBson, "[validate](record)");
        }
    } else if (lower.indexKeyCount || upper.indexKeyCount) {
        // Found a document key for a hash bucket that had mismatches.
        // Cannot have duplicate KeyStrings during the document scan phase for the same index.
        invariant(_missingIndexEntries.insert({{&indexInfo, ownedCopy(ks)}, recordId}).second);
    }
}

void KeyStringIndexConsistency::addIndexKey(OperationContext* opCtx,
                                            const IndexCatalogEntry& entry,
                                            const key_string::Value& ks,
                                            IndexInfo& indexInfo,
                                            const RecordId& recordId,
                                            ValidateResults& results) {
    const auto rawHash = ks.hash(indexInfo.indexNameHash());
    const auto numBuckets = _indexKeyBuckets.size();
    const auto hashLower = rawHash % numBuckets;
    const auto hashUpper = (rawHash / numBuckets) % numBuckets;
    auto& lower = _indexKeyBuckets[hashLower];
    auto& upper = _indexKeyBuckets[hashUpper];

    if (_phase == Phase::kFirst) {
        // During the first phase of validation we only keep track of the count for the index
        // entry keys encountered.
        --lower.indexKeyCount;
        lower.bucketSizeBytes += ks.getSize();
        --upper.indexKeyCount;
        upper.bucketSizeBytes += ks.getSize();
        ++indexInfo.numKeys;

        if (MONGO_unlikely(_validateState->getOptions().logDiagnostics)) {
            LOGV2(4666603,
                  "[validate](index) Adding with hashes",
                  "hashUpper"_attr = hashUpper,
                  "hashLower"_attr = hashLower);
            const BSONObj& keyPatternBson = indexInfo.getEntry().descriptor()->keyPattern();
            auto keyStringBson =
                key_string::toBsonSafe(ks.getView(), indexInfo.ord(), ks.getTypeBits());
            key_string::logKeyString(
                recordId, ks, keyPatternBson, keyStringBson, "[validate](index)");
        }
    } else if (lower.indexKeyCount || upper.indexKeyCount) {
        // Found an index key for a bucket that has inconsistencies.
        // If there is a corresponding document key for the index entry key, we remove the key
        // from the '_missingIndexEntries' map. However if there was no document key for the
        // index entry key, we add the key to the '_extraIndexEntries' map.
        IndexKey key{&indexInfo, ks};
        if (_missingIndexEntries.count(key) == 0) {
            if (_validateState->getOptions().fixErrors()) {
                // Removing extra index entries.
                InsertDeleteOptions options;
                options.dupsAllowed = !indexInfo.getEntry().descriptor()->unique();
                int64_t numDeleted = 0;
                auto nss = entry.getNSSFromCatalog(opCtx);
                WriteUnitOfWork wunit(opCtx);
                Status status = indexInfo.getEntry().accessMethod()->asSortedData()->removeKeys(
                    opCtx,
                    *shard_role_details::getRecoveryUnit(opCtx),
                    _validateState->getCollection(),
                    &entry,
                    {ks},
                    options,
                    &numDeleted);
                uassertStatusOK(status);
                wunit.commit();
                auto& indexResults =
                    results.getIndexValidateResult(indexInfo.getEntry().descriptor()->indexName());
                indexResults.addKeysTraversed(-numDeleted);
                results.addNumRemovedExtraIndexEntries(numDeleted);
                results.setRepaired(true);
                indexInfo.numKeys--;
                _extraIndexEntries.erase(key);
                return;
            }

            // We may have multiple extra index entries for a given KeyString.
            _extraIndexEntries[IndexKey{&indexInfo, ownedCopy(ks)}].emplace_back(recordId);
        } else {
            _missingIndexEntries.erase(key);
        }
    }
}

bool KeyStringIndexConsistency::limitMemoryUsageForSecondPhase(ValidateResults& results) {
    invariant(_phase == Phase::kSecond);

    const uint64_t maxMemoryUsageBytes =
        static_cast<uint64_t>(maxValidateMemoryUsageMB.load()) * 1024 * 1024;

    const auto totalbytesAndBuckets = std::accumulate(
        _indexKeyBuckets.begin(),
        _indexKeyBuckets.end(),
        std::pair<uint64_t, uint64_t>(0, 0),
        [](std::pair<uint64_t, uint64_t> bytesAndBuckets, const IndexKeyBucket& bucket) {
            if (bucket.indexKeyCount) {
                bytesAndBuckets.first += bucket.bucketSizeBytes;
                ++bytesAndBuckets.second;
            }
            return bytesAndBuckets;
        });

    // Allows twice the "maxValidateMemoryUsageMB" because each KeyString has two hashes stored.
    if (totalbytesAndBuckets.first <= maxMemoryUsageBytes * 2) {
        // The amount of memory we need is under the limit, so no need to do anything else.
        LOGV2(10139000,
              "Total memory is less than max memory",
              "cumulativeSizeOfBucketsBytes"_attr = totalbytesAndBuckets.first,
              "numBuckets"_attr = totalbytesAndBuckets.second);
        return true;
    }

    // At this point we know we'll exceed the memory limit, and will pare back some of the
    // buckets. First we'll see what the smallest bucket is, and if that's over the limit by
    // itself, then we can zero out all the other buckets. Otherwise we'll keep as many buckets
    // as we can.

    auto smallestBucketWithAnInconsistency = std::min_element(
        _indexKeyBuckets.begin(),
        _indexKeyBuckets.end(),
        [](const IndexKeyBucket& lhs, const IndexKeyBucket& rhs) {
            if (lhs.indexKeyCount != 0) {
                return rhs.indexKeyCount == 0 || lhs.bucketSizeBytes < rhs.bucketSizeBytes;
            }
            return false;
        });
    invariant(smallestBucketWithAnInconsistency->indexKeyCount != 0);

    std::uint64_t cumulativeSizeOfBucketsBytes = 0;
    std::uint64_t numBuckets = 0;

    if (smallestBucketWithAnInconsistency->bucketSizeBytes > maxMemoryUsageBytes) {
        // We're going to just keep the smallest bucket, and zero everything else.
        std::for_each(
            _indexKeyBuckets.begin(), _indexKeyBuckets.end(), [&](IndexKeyBucket& bucket) {
                if (&bucket == &(*smallestBucketWithAnInconsistency)) {
                    // We keep the smallest bucket.
                    return;
                }

                bucket.indexKeyCount = 0;
            });
        cumulativeSizeOfBucketsBytes = smallestBucketWithAnInconsistency->bucketSizeBytes;
        numBuckets = 1;
    } else {
        // We're going to scan through the buckets and keep as many as we can.
        std::for_each(
            _indexKeyBuckets.begin(), _indexKeyBuckets.end(), [&](IndexKeyBucket& bucket) {
                if (bucket.indexKeyCount == 0) {
                    return;
                }

                if (bucket.bucketSizeBytes + cumulativeSizeOfBucketsBytes > maxMemoryUsageBytes) {
                    // Including this bucket would put us over the memory limit, so zero this
                    // bucket. We don't want to keep any entry that will exceed the memory limit
                    // in the second phase so we don't double the 'maxMemoryUsageBytes' here.
                    bucket.indexKeyCount = 0;
                    return;
                }
                numBuckets += 1;
                cumulativeSizeOfBucketsBytes += bucket.bucketSizeBytes;
            });
    }

    StringBuilder ss;
    ss << "Not all index entry inconsistencies are reported due to memory limitations. Memory "
          "limit for validation is currently set to "
       << maxValidateMemoryUsageMB.load()
       << "MB and can be configured via the 'maxValidateMemoryUsageMB' parameter.";
    results.addError(ss.str());

    LOGV2(8943500,
          "Not all index entry inconsistencies are reported due to memory limitations; "
          "the memory limit for validation can be configured via the 'maxValidateMemoryUsageMB' "
          "server parameter",
          "maxValidateMemoryUsageMB"_attr = maxValidateMemoryUsageMB.load(),
          "totalMemoryNeededBytes"_attr = totalbytesAndBuckets.first,
          "cumulativeSizeOfBucketsBytes"_attr = cumulativeSizeOfBucketsBytes,
          "numBuckets"_attr = numBuckets);

    return true;
}

void KeyStringIndexConsistency::validateIndexKeyCount(OperationContext* opCtx,
                                                      const IndexCatalogEntry& index,
                                                      long long& numRecords,
                                                      IndexValidateResults& results) {
    // Fetch the total number of index entries we previously found traversing the index.
    const IndexDescriptor* desc = index.descriptor();
    const std::string indexName = desc->indexName();
    const auto numTotalKeys = getIndexInfo(indexName).numKeys;

    // Update numRecords by subtracting number of records removed from record store in repair
    // mode when validating index consistency
    numRecords -= results.getKeysRemovedFromRecordStore();

    if (desc->isIdIndex() && numTotalKeys != numRecords) {
        const std::string msg = str::stream()
            << "number of _id index entries (" << numTotalKeys
            << ") does not match the number of documents in the index (" << numRecords << ")";
        results.addError(msg);
    }

    // Hashed indexes may never be multikey.
    if (desc->getAccessMethodName() == IndexNames::HASHED &&
        index.isMultikey(opCtx, _validateState->getCollection())) {
        results.addError(str::stream()
                         << "Hashed index is incorrectly marked multikey: " << desc->indexName());
    }

    // Confirm that the number of index entries is not greater than the number of documents in
    // the collection. This check is only valid for indexes that are not multikey (indexed
    // arrays produce an index key per array entry) and not $** indexes which can produce index
    // keys for multiple paths within a single document.
    if (results.isValid() && !index.isMultikey(opCtx, _validateState->getCollection()) &&
        desc->getIndexType() != IndexType::INDEX_WILDCARD && numTotalKeys > numRecords) {
        const std::string err = str::stream()
            << "index " << desc->indexName() << " is not multi-key, but has more entries ("
            << numTotalKeys << ") than documents in the index (" << numRecords << ")";
        results.addError(err);
    }

    // Ignore any indexes with a special access method. If an access method name is given, the
    // index may be a full text, geo or special index plugin with different semantics.
    if (results.isValid() && !desc->isSetSparseByUser() && !desc->isPartial() &&
        !desc->isIdIndex() && desc->getAccessMethodName() == "" && numTotalKeys < numRecords) {
        const std::string msg = str::stream()
            << "index " << desc->indexName() << " is not sparse or partial, but has fewer entries ("
            << numTotalKeys << ") than documents in the index (" << numRecords << ")";
        results.addError(msg);
    }
}

namespace {
// Ensures that index entries are in increasing or decreasing order.
void _validateKeyOrder(OperationContext* opCtx,
                       const IndexCatalogEntry& index,
                       const KeyStringEntry& currKey,
                       const KeyStringEntry& prevKey,
                       IndexValidateResults& results) {
    const auto& descriptor = *index.descriptor();
    const bool unique = descriptor.unique();

    // KeyStrings will be in strictly increasing order because all keys are sorted and they are
    // in the format (Key, RID), and all RecordIDs are unique.
    if (currKey.keyString.compare(prevKey.keyString) <= 0 ||
        MONGO_unlikely(failIndexKeyOrdering.shouldFail())) {
        results.addError(str::stream() << "index '" << descriptor.indexName()
                                       << "' is not in strictly ascending or descending order",
                         false);
        return;
    }

    if (unique) {
        // Unique indexes must not have duplicate keys.
        const int cmp =
            currKey.keyString.compareWithoutRecordId(prevKey.keyString, currKey.loc.keyFormat());
        if (cmp != 0) {
            return;
        }

        const auto bsonKey =
            key_string::toBson(currKey.keyString, Ordering::make(descriptor.keyPattern()));
        const std::array records{prevKey.loc, currKey.loc};
        LOGV2_ERROR(13457600,
                    "Unique index has duplicate key",
                    "indexName"_attr = redact(descriptor.indexName()),
                    "bsonKey"_attr = redact(bsonKey),
                    "records"_attr = logv2::seqLog(records));
        results.addError(
            fmt::format("Unique index '{}' has duplicate key. See logs with ID 13457600 "
                        "for more information.",
                        redact(descriptor.indexName())),
            /*stopValidation=*/false);
    }
}
}  // namespace

// TODO SERVER-134900 make ConcurrentProgressMeterHolder a nullable pointer argument
int64_t KeyStringIndexConsistency::traverseIndex(OperationContext* opCtx,
                                                 const IndexCatalogEntry& index,
                                                 ConcurrentProgressMeterHolder& progress,
                                                 ValidateResults& results) {
    const IndexDescriptor* descriptor = index.descriptor();
    const auto indexName = descriptor->indexName();
    auto& indexResults = results.getIndexValidateResult(indexName);
    IndexInfo& indexInfo = this->getIndexInfo(indexName);
    int64_t numKeys = 0;

    const key_string::Version version =
        index.accessMethod()->asSortedData()->getSortedDataInterface()->getKeyStringVersion();

    key_string::Builder firstKeyStringBuilder(
        version, BSONObj(), indexInfo.ord(), key_string::Discriminator::kExclusiveBefore);
    std::span firstKeyString = firstKeyStringBuilder.finishAndGetBuffer();
    boost::optional<KeyStringEntry> prevIndexKeyStringEntry;

    // Ensure that this index has an open index cursor.
    auto indexCursorIt = _validateState->getIndexCursors().find(indexName);
    invariant(indexCursorIt != _validateState->getIndexCursors().end());

    auto* indexCursor = indexCursorIt->second.get();

    boost::optional<KeyStringEntry> indexEntry;
    try {
        indexEntry = indexCursor->seekForKeyString(opCtx, firstKeyString);
    } catch (const DBException& ex) {
        if (TestingProctor::instance().isEnabled() && ex.code() != ErrorCodes::WriteConflict &&
            ex.code() != ErrorCodes::TemporarilyUnavailable &&
            ex.code() != ErrorCodes::TransactionTooLargeForCache) {
            const key_string::Value firstKeyString = firstKeyStringBuilder.getValueCopy();
            LOGV2_FATAL(5318400,
                        "Error seeking to first key",
                        "error"_attr = ex.toString(),
                        "index"_attr = indexName,
                        "key"_attr = firstKeyString.toString());
        }
        indexResults.addError(fmt::format("Error seeking index cursor: Error {}, prevKey {}",
                                          ex.toString(),
                                          prevIndexKeyStringEntry
                                              ? prevIndexKeyStringEntry->keyString.toString()
                                              : "No previous key"));
        return numKeys;
    }

    const auto keyFormat =
        index.accessMethod()->asSortedData()->getSortedDataInterface()->rsKeyFormat();
    const RecordId kWildcardMultikeyMetadataRecordId = record_id_helpers::reservedIdFor(
        record_id_helpers::ReservationId::kWildcardMultikeyMetadataId, keyFormat);

    // Warn about unique indexes with keys in old format (without record id).
    bool foundOldUniqueIndexKeys = false;

    // Repairs commit writes between cursor advances, which would expire a batch of buffered keys.
    const size_t maxBatch = _validateState->getOptions().fixErrors() ? 0 : kIndexKeyBatchSize;
    SharedBufferFragmentBuilder keyPool(key_string::HeapBuilder::kHeapAllocatorDefaultBytes);
    while (indexEntry) {
        if (prevIndexKeyStringEntry) {
            _validateKeyOrder(opCtx, index, *indexEntry, *prevIndexKeyStringEntry, indexResults);
        }

        if (!foundOldUniqueIndexKeys && !descriptor->isIdIndex() && descriptor->unique() &&
            !indexCursor->isRecordIdAtEndOfKeyString()) {
            results.addWarning(
                fmt::format("Unique index {} has one or more keys in the old format (without "
                            "embedded record id). First record: {}",
                            descriptor->indexName(),
                            indexEntry->loc.toString()));
            foundOldUniqueIndexKeys = true;
        }

        const bool isMetadataKey = indexEntry->loc == kWildcardMultikeyMetadataRecordId;
        if (descriptor->getIndexType() == IndexType::INDEX_WILDCARD && isMetadataKey) {
            this->removeMultikeyMetadataPath(indexEntry->keyString, indexInfo);
        } else {
            try {
                this->addIndexKey(
                    opCtx, index, indexEntry->keyString, indexInfo, indexEntry->loc, results);
            } catch (const DBException& e) {
                StringBuilder ss;
                ss << "Parsing index key for " << descriptor->indexName() << " recId "
                   << indexEntry->loc << " threw exception " << e.toString();
                results.addError(ss.str());
            }
        }
        progress.hit();
        numKeys++;
        // Only count key bytes once, the second phase re-traverses the same keys.
        if (_phase == Phase::kFirst) {
            indexResults.addKeyBytesTraversed(indexEntry->keyString.getSize());
        }
        std::swap(prevIndexKeyStringEntry, indexEntry);
        indexEntry.reset();

        if (numKeys % kInterruptIntervalNumRecords == 0) {
            // Periodically checks for interrupts and yields.
            opCtx->checkForInterrupt();
            _validateState->yieldCursors(opCtx);
        }

        try {
            if (MONGO_unlikely(failIndexTraversal.shouldFail())) {
                throw ExceptionFor<ErrorCodes::TemporarilyUnavailable>(
                    Status(ErrorCodes::TemporarilyUnavailable, "Mocked error"));
            }
            const auto view = indexCursor->nextKeyValueView(opCtx, maxBatch);
            if (!view.isEmpty()) {
                indexEntry.emplace(copyToPool(view, keyPool));
            }
            keyPool.freeUnused();
        } catch (const DBException& ex) {
            if (TestingProctor::instance().isEnabled() && ex.code() != ErrorCodes::WriteConflict &&
                ex.code() != ErrorCodes::TemporarilyUnavailable &&
                ex.code() != ErrorCodes::TransactionTooLargeForCache) {
                LOGV2_FATAL(5318401,
                            "Error advancing index cursor",
                            "error"_attr = ex.toString(),
                            "index"_attr = indexName,
                            "prevKey"_attr = prevIndexKeyStringEntry->keyString.toString());
            }
            // Write conflicts shouldn't be happening, so if they happen surface them through
            // validation failing to complete. This is to avoid creating churn with an index
            // validation failure that says "WriteConflict"
            if (ex.code() != ErrorCodes::WriteConflict) {
                indexResults.addError(
                    fmt::format("Error advancing index cursor: Error {}, prevKey {}",
                                ex.toString(),
                                prevIndexKeyStringEntry->keyString.toString()));
                return numKeys;
            } else {
                throw;
            }
        }
    }

    if (this->getMultikeyMetadataPathCount(indexInfo) > 0) {
        results.addError(str::stream() << "Index '" << descriptor->indexName()
                                       << "' has one or more missing multikey metadata index keys");
    }

    // Adjust multikey metadata when allowed. These states are all allowed by the design of
    // multikey. A collection should still be valid without these adjustments.
    if (_validateState->getOptions().adjustMultikey()) {

        // If this collection has documents that make this index multikey, then check whether
        // those multikey paths match the index's metadata.
        const auto indexPaths = index.getMultikeyPaths(opCtx, _validateState->getCollection());
        const auto& documentPaths = indexInfo.docMultikeyPaths;
        if (indexInfo.multikeyDocs && documentPaths != indexPaths) {
            LOGV2(5367500,
                  "Index's multikey paths do not match those of its documents",
                  "index"_attr = descriptor->indexName(),
                  "indexPaths"_attr = MultikeyPathTracker::dumpMultikeyPaths(indexPaths),
                  "documentPaths"_attr = MultikeyPathTracker::dumpMultikeyPaths(documentPaths));

            // Since we have the correct multikey path information for this index, we can
            // tighten up its metadata to improve query performance. This may apply in two
            // distinct scenarios:
            // 1. Collection data has changed such that the current multikey paths on the index
            // are too permissive and certain document paths are no longer multikey.
            // 2. This index was built before 3.4, and there is no multikey path information for
            // the index. We can effectively 'upgrade' the index so that it does not need to be
            // rebuilt to update this information.
            WriteUnitOfWork wuow(opCtx);
            const bool isMultikey = true;
            index.forceSetMultikey(
                opCtx, _validateState->getCollection(), isMultikey, documentPaths);
            wuow.commit();

            results.addWarning(str::stream() << "Updated index multikey metadata"
                                             << ": " << descriptor->indexName());
            results.setRepaired(true);
        }

        // If this index does not need to be multikey, then unset the flag.
        if (index.isMultikey(opCtx, _validateState->getCollection()) && !indexInfo.multikeyDocs) {
            invariant(!indexInfo.docMultikeyPaths.size());

            LOGV2(5367501,
                  "Index is multikey but there are no multikey documents",
                  "index"_attr = descriptor->indexName());

            // This makes an improvement in the case that no documents make the index multikey
            // and the flag can be unset entirely. This may be due to a change in the data or
            // historical multikey bugs that have persisted incorrect multikey infomation.
            WriteUnitOfWork wuow(opCtx);
            const bool isMultikey = false;
            index.forceSetMultikey(opCtx, _validateState->getCollection(), isMultikey, {});
            wuow.commit();

            results.addWarning(str::stream() << "Unset index multikey metadata"
                                             << ": " << descriptor->indexName());
            results.setRepaired(true);
        }
    }

    return numKeys;
}

namespace {
template <typename ExtraInfoT>
void emitStructuredKeyExtractionError(ValidateResults& results,
                                      const IndexDescriptor* descriptor,
                                      const RecordId& recordId,
                                      const BSONObj& recordBson,
                                      const AssertionException& ex,
                                      const ExtraInfoT& info) {
    // List the short identifying fields before the bulky ones so the log line is easy to scan.
    LOGV2(12565600,
          "Could not build index key",
          "indexName"_attr = descriptor->indexName(),
          "recordId"_attr = recordId,
          "failingPath"_attr = info.failingPath(),
          "failingElement"_attr = redact(info.failingElement()),
          "error"_attr = ex.toString(),
          "record"_attr = redact(recordBson));
    // Omit per-document content (the reason and _id) so failures on the same index and path
    // collapse to one entry, keeping res.errors bounded by the schema rather than the number of
    // bad documents.
    results.addError(
        fmt::format("Could not build key for index {} at path {}: {}; see log 12565600 "
                    "for the failing document",
                    descriptor->indexName(),
                    info.failingPath(),
                    ErrorCodes::errorString(info.underlyingStatus().code())),
        /*stopValidation=*/false);
}
}  // namespace

void KeyStringIndexConsistency::traverseRecord(OperationContext* opCtx,
                                               const CollectionPtr& coll,
                                               const IndexCatalogEntry& index,
                                               const RecordId& recordId,
                                               const BSONObj& recordBson,
                                               ValidateResults& results) {
    const auto iam = index.accessMethod()->asSortedData();

    const auto descriptor = index.descriptor();
    SharedBufferFragmentBuilder pool(key_string::HeapBuilder::kHeapAllocatorDefaultBytes);
    auto& containerPool = PreallocatedContainerPool::get(opCtx);

    const auto documentKeySet = containerPool.keys();
    const auto multikeyMetadataKeys = containerPool.multikeyMetadataKeys();
    const auto documentMultikeyPaths = containerPool.multikeyPaths();

    try {
        iam->getKeys(opCtx,
                     coll,
                     &index,
                     pool,
                     recordBson,
                     InsertDeleteOptions::ConstraintEnforcementMode::kEnforceConstraints,
                     SortedDataIndexAccessMethod::GetKeysContext::kAddingKeys,
                     documentKeySet.get(),
                     multikeyMetadataKeys.get(),
                     documentMultikeyPaths.get(),
                     /*maxKeyBytes=*/0,
                     recordId);
    } catch (const ExceptionFor<ErrorCodes::GeoKeyExtractionFailed>& ex) {
        emitStructuredKeyExtractionError(results,
                                         descriptor,
                                         recordId,
                                         recordBson,
                                         ex,
                                         *ex.extraInfo<GeoKeyExtractionFailureInfo>());
        return;
    } catch (const ExceptionFor<ErrorCodes::GeoKeyExtractionFailedTimeseries>& ex) {
        emitStructuredKeyExtractionError(results,
                                         descriptor,
                                         recordId,
                                         recordBson,
                                         ex,
                                         *ex.extraInfo<GeoKeyExtractionFailureTimeseriesInfo>());
        return;
    } catch (const AssertionException& ex) {
        LOGV2(8411400,
              "Could not build index key ",
              "indexName"_attr = descriptor->indexName(),
              "recordId"_attr = recordId,
              "record"_attr = redact(recordBson),
              "error"_attr = ex.toString());
        results.addError(fmt::format("Could not build key for index {} with error {}, see LOG "
                                     "8411400 for the failing document",
                                     descriptor->indexName(),
                                     ex.toString()),
                         /*stopValidation=*/false);
        return;
    }

    const bool shouldBeMultikey = iam->shouldMarkIndexAsMultikey(
        documentKeySet->size(), *multikeyMetadataKeys, *documentMultikeyPaths);

    // Logs the offending document and each of its index keys. The errors added to 'results' below
    // deliberately omit per-document content (RecordId and _id) so that inconsistencies on the same
    // index collapse to a single entry, keeping res.errors bounded by the number of indexes rather
    // than the number of bad documents. The per-document detail lives here in the logs instead.
    auto printMultikeyMetadata = [&]() {
        LOGV2(7556100,
              "Index has a multikey inconsistency with a document",
              "indexName"_attr = descriptor->indexName(),
              "recordId"_attr = recordId,
              "record"_attr = redact(recordBson));
        for (auto& key : *documentKeySet) {
            auto indexKey = key_string::toBsonSafe(
                key.getView(), iam->getSortedDataInterface()->getOrdering(), key.getTypeBits());
            const BSONObj rehydratedKey = _rehydrateKey(descriptor->keyPattern(), indexKey);
            LOGV2(7556101,
                  "Index key for document with multikey inconsistency",
                  "indexName"_attr = descriptor->indexName(),
                  "recordId"_attr = recordId,
                  "indexKey"_attr = redact(rehydratedKey));
        }
    };

    IndexInfo& indexInfo = this->getIndexInfo(descriptor->indexName());
    bool isMultikey = _isCatalogMultikey(opCtx, coll, indexInfo);

    if (!isMultikey && shouldBeMultikey) {
        if (_validateState->getOptions().fixErrors()) {
            WriteUnitOfWork wuow(opCtx);
            coll->getIndexCatalog()->setMultikeyPaths(
                opCtx, coll, &index, *multikeyMetadataKeys, *documentMultikeyPaths);
            wuow.commit();
            isMultikey = true;

            LOGV2(4614700,
                  "Index set to multikey",
                  "indexName"_attr = descriptor->indexName(),
                  "collection"_attr = coll->ns());
            results.addWarning(str::stream()
                               << "Index " << descriptor->indexName() << " set to multikey.");
            results.setRepaired(true);
        } else {
            printMultikeyMetadata();

            auto& curRecordResults = results.getIndexValidateResult(descriptor->indexName());
            const std::string msg = fmt::format(
                "Index {} is not multikey but has one or more documents with multikey data; see "
                "log id 7556100 for the affected documents",
                descriptor->indexName());
            curRecordResults.addError(msg, false);
            if (crashOnMultikeyValidateFailure.shouldFail()) {
                invariant(false, msg);
            }
        }
    }

    // Documents contributing no index keys do not require their array paths in the catalog.
    if (isMultikey && !documentKeySet->empty()) {
        if (!MultikeyPathTracker::covers(_getCatalogMultikeyPaths(opCtx, coll, indexInfo),
                                         *documentMultikeyPaths.get())) {
            if (_validateState->getOptions().fixErrors()) {
                WriteUnitOfWork wuow(opCtx);
                coll->getIndexCatalog()->setMultikeyPaths(
                    opCtx, coll, &index, *multikeyMetadataKeys, *documentMultikeyPaths);
                wuow.commit();

                LOGV2(4614701,
                      "Multikey paths updated to cover multikey document",
                      "indexName"_attr = descriptor->indexName(),
                      "collection"_attr = coll->ns());
                results.addWarning(str::stream() << "Index " << descriptor->indexName()
                                                 << " multikey paths updated.");
                results.setRepaired(true);
            } else {
                printMultikeyMetadata();

                const std::string msg = fmt::format(
                    "Index {} multikey paths do not cover one or more documents with multikey "
                    "data; see log id 7556100 for the affected documents. Rerun with "
                    "{{fixMultikey: true}} if not already set.",
                    descriptor->indexName());
                auto& curRecordResults = results.getIndexValidateResult(descriptor->indexName());
                curRecordResults.addError(msg, false);
            }
        }
    }

    if (shouldBeMultikey) {
        indexInfo.multikeyDocs = true;
    }

    // An empty set of multikey paths indicates that this index does not track path-level
    // multikey information and we should do no tracking.
    if (shouldBeMultikey && documentMultikeyPaths->size()) {
        this->addDocumentMultikeyPaths(indexInfo, *documentMultikeyPaths);
    }

    for (const auto& keyString : *multikeyMetadataKeys) {
        this->addMultikeyMetadataPath(keyString, indexInfo);
    }

    for (const auto& keyString : *documentKeySet) {
        _totalIndexKeys++;
        this->addDocKey(opCtx, keyString, indexInfo, recordId, results);
    }
}

void KeyStringIndexConsistency::_foundInconsistency(OperationContext* opCtx,
                                                    const IndexKey& key,
                                                    const RecordId& recordId,
                                                    ValidateResults& results,
                                                    bool isMissing) {
    const IndexInfo& info = *key.first;
    const key_string::Value& ks = key.second;

    // Print the metadata associated with the inconsistency.
    _validateState->getCollection()->getRecordStore()->printRecordMetadata(
        recordId, results.getRecordTimestampsPtr());
    info.getEntry()
        .accessMethod()
        ->asSortedData()
        ->getSortedDataInterface()
        ->printIndexEntryMetadata(opCtx, *shard_role_details::getRecoveryUnit(opCtx), ks);

    const BSONObj& indexKey = key_string::toBsonSafe(ks.getView(), info.ord(), ks.getTypeBits());
    BSONObj rehydratedKey = _rehydrateKey(info.getEntry().descriptor()->keyPattern(), indexKey);

    BSONObjBuilder infoBuilder;
    infoBuilder.append("indexName", info.getEntry().descriptor()->indexName());
    recordId.serializeToken("recordId", &infoBuilder);
    infoBuilder.append("indexKey", rehydratedKey);

    if (isMissing) {
        // Get the documents _id index key.
        auto record = _validateState->getSeekRecordStoreCursor()->seekExact(opCtx, recordId);
        invariant(record);
        BSONObj data = record->data.toBson();
        BSONObjBuilder idKeyBuilder;
        if (data.hasField("_id")) {
            idKeyBuilder.append(data.getField("_id"));
            infoBuilder.append("idKey", idKeyBuilder.obj());
        }

        auto obj = infoBuilder.obj();
        if (auto elem = obj.getField("idKey"); !elem.eoo() && elem.isABSONObj()) {
            auto subObj = elem.Obj();
            if (auto subElem = subObj.getField("_id"); !subElem.eoo() && subElem.isNull()) {
                LOGV2(8721500,
                      "Unexpected null _id in missingIndexEntries",
                      "recordId"_attr = recordId.toStringHumanReadable(),
                      "recordData"_attr = data,
                      "generatedObject"_attr = obj,
                      "indexKey"_attr = indexKey,
                      "rehydratedKey"_attr = rehydratedKey);
            }
        }
        results.addMissingIndexEntry(std::move(obj));
    } else {
        results.addExtraIndexEntry(infoBuilder.obj());
    }
}

uint32_t KeyStringIndexConsistency::_hashKeyString(const key_string::Value& ks,
                                                   const uint32_t indexNameHash) const {
    return ks.hash(indexNameHash);
}

bool KeyStringIndexConsistency::_canCacheCatalogMultikey() const {
    const auto& options = _validateState->getOptions();
    return !options.isBackground() &&
        options.repairMode == collection_validation::RepairMode::kNone &&
        !_validateState->isConcurrentlyWritable();
}

bool KeyStringIndexConsistency::_isCatalogMultikey(OperationContext* opCtx,
                                                   const CollectionPtr& coll,
                                                   IndexInfo& indexInfo) const {
    // Each call to isMultikey takes a mutex, to prevent mutex contention in multithreaded record
    // store traversal, cache the index value once at the start of index traversal provided writes
    // are not allowed based on the validation context.
    if (indexInfo.catalogIsMultikey && _canCacheCatalogMultikey()) {
        return *indexInfo.catalogIsMultikey;
    }
    indexInfo.catalogIsMultikey = indexInfo.getEntry().isMultikey(opCtx, coll);
    return *indexInfo.catalogIsMultikey;
}

const MultikeyPaths& KeyStringIndexConsistency::_getCatalogMultikeyPaths(
    OperationContext* opCtx, const CollectionPtr& coll, IndexInfo& indexInfo) const {
    if (indexInfo.catalogMultikeyPaths && _canCacheCatalogMultikey()) {
        return *indexInfo.catalogMultikeyPaths;
    }
    indexInfo.catalogMultikeyPaths = indexInfo.getEntry().getMultikeyPaths(opCtx, coll);
    return *indexInfo.catalogMultikeyPaths;
}

bool KeyStringIndexConsistency::AlphabeticalByIndexNameComparator::operator()(
    const IndexKey& lhs, const IndexKey& rhs) const {
    const std::string& lhsName = lhs.first->getEntry().descriptor()->indexName();
    const std::string& rhsName = rhs.first->getEntry().descriptor()->indexName();
    if (lhsName < rhsName) {
        return true;
    } else if (rhsName < lhsName) {
        return false;
    }
    return lhs.second < rhs.second;
}

}  // namespace mongo
