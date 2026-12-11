// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/record_id.h"
#include "mongo/db/replicated_fast_count/collection_hash.h"
#include "mongo/db/validate/size_limited_bsonobj_heap.h"
#include "mongo/db/validate/validate_state.h"
#include "mongo/util/duration.h"
#include "mongo/util/modules.h"
#include "mongo/util/serialization_context.h"
#include "mongo/util/uuid.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include <boost/none.hpp>
#include <boost/optional/optional.hpp>

[[MONGO_MOD_PUBLIC]];

namespace mongo {
namespace collection_validation {
// forwards declaring RepairMode and SliceStrategy to avoid adding validate_option and
// record_store_slicer to core headers
enum class RepairMode;
enum class SliceStrategy;
}  // namespace collection_validation

class ValidateResultsIf {
public:
    // Whether validation has been passed
    virtual bool isValid() const = 0;
    const StringSet& getErrors() const {
        return _errors;
    }
    StringSet* getErrorsUnsafe() {
        return &_errors;
    }
    const StringSet& getWarnings() const {
        return _warnings;
    }
    StringSet* getWarningsUnsafe() {
        return &_warnings;
    }

    // Returns true if and only if this was the first time |error| has been added to the set of
    // errors.
    bool addError(std::string error, bool stopValidation = true) {
        if (stopValidation) {
            _continueValidation = false;
        }
        return _errors.insert(std::move(error)).second;
    }

    // Returns true if and only if this was the first time |warning| has been added to the set of
    // warnings.
    bool addWarning(std::string warning) {
        return _warnings.insert(std::move(warning)).second;
    }

    // Returns true when the validation library should continue
    // running validation. May return true when isValid() returns false
    bool continueValidation() const {
        return _continueValidation;
    }

protected:
    // Merges the class members, this does not consume the other container and requires a copy.
    void _mergeBase(const ValidateResultsIf& other);

private:
    bool _continueValidation = true;
    bool _fatalError = false;

    // Errors and warnings are sets to avoid creating duplicate findings in validation output.
    StringSet _errors;
    StringSet _warnings;
};

// Per-index validate results.
class IndexValidateResults final : public ValidateResultsIf {
public:
    bool isValid() const override {
        return getErrors().empty();
    }

    int64_t getKeysTraversed() const {
        return _keysTraversed;
    }

    void addKeysTraversed(int64_t keysTraversed) {
        _keysTraversed += keysTraversed;
    }

    int64_t getKeysRemovedFromRecordStore() const {
        return _keysRemovedFromRecordStore;
    }
    void addKeysRemovedFromRecordStore(int64_t keysRemovedFromRecordStore) {
        _keysRemovedFromRecordStore += keysRemovedFromRecordStore;
    }

    bool hasStructuralDamage() const {
        return _hasStructuralDamage;
    }

    void setHasStructuralDamage(bool hasStructuralDamage) {
        _hasStructuralDamage = hasStructuralDamage;
    }

    BSONObj getSpec() const {
        return _spec;
    }

    void setSpec(BSONObj spec) {
        _spec = std::move(spec);
    }

    bool isMultikey() const {
        return _isMultikey;
    }

    void setIsMultikey(bool isMultikey) {
        _isMultikey = isMultikey;
    }

    int64_t getKeyBytesTraversed() const {
        return _keyBytesTraversed;
    }

    void addKeyBytesTraversed(int64_t keyBytesTraversed) {
        _keyBytesTraversed += keyBytesTraversed;
    }

private:
    int64_t _keysTraversed = 0;
    int64_t _keyBytesTraversed = 0;
    int64_t _keysRemovedFromRecordStore = 0;
    BSONObj _spec = {};
    bool _hasStructuralDamage = false;
    bool _isMultikey = false;
};

using ValidateResultsMap = std::map<std::string, IndexValidateResults>;

// Validation results for an entire collection.
/**
 * Describes how evenly a parallel record store traversal divided the records across its slices.
 * Sizes are record counts.
 */
struct RecordStoreTraversalParallelMetrics {
    collection_validation::SliceStrategy sliceStrategy{};
    long long sliceCount = 0;
    long long minSliceSize = 0;
    long long maxSliceSize = 0;
    double meanSliceSize = 0;
    double stddevSliceSize = 0;
};

class ValidateResults final : public ValidateResultsIf {
public:
    bool isValid() const override {
        if (getErrors().size())
            return false;
        for (const auto& [k, v] : getIndexResultsMap()) {
            if (!v.isValid()) {
                return false;
            }
        }
        return true;
    }

    void setNamespaceString(NamespaceString nss) {
        _nss = std::move(nss);
    }

    void setUUID(UUID uuid) {
        _uuid = std::move(uuid);
    }

    const boost::optional<UUID>& getUUID() const {
        return _uuid;
    }

    const std::vector<BSONObj>& getExtraIndexEntries() const {
        return _extraIndexEntries.entries();
    }
    void addExtraIndexEntry(BSONObj entry);

    const std::vector<BSONObj>& getMissingIndexEntries() const {
        return _missingIndexEntries.entries();
    }
    void addMissingIndexEntry(BSONObj entry);

    const std::vector<RecordId>& getCorruptRecords() const {
        return _corruptRecords;
    }
    void addCorruptRecord(RecordId record) {
        _corruptRecords.push_back(std::move(record));
    }

    const boost::optional<SHA256Block>& getCollectionHash() const {
        return _collectionHash;
    }
    void setCollectionHash(SHA256Block collectionHash) {
        _collectionHash = std::move(collectionHash);
    }

    boost::optional<CollectionHash> getXxh3CollectionHash() const {
        return _xxh3CollectionHash;
    }
    void setXxh3CollectionHash(CollectionHash xxh3CollectionHash) {
        _xxh3CollectionHash = xxh3CollectionHash;
    }

    /**
     * The collection hash this validation expected, and whether the hash it accumulated matched.
     *
     * This is the value that the replicated metadata system holds on disk that is brought
     * forward to the validate timestamp by replaying the oplog from the point it is valid-as-of.
     * Absent when no expected value could be derived.
     */
    boost::optional<CollectionHash> getExpectedXxh3CollectionHash() const {
        return _expectedXxh3CollectionHash;
    }
    void setExpectedXxh3CollectionHash(CollectionHash expected) {
        _expectedXxh3CollectionHash = expected;
    }

    /**
     * Why the comparison of the accumulated collection hash against the replicated metadata
     * system's hash did or did not happen.
     */
    enum class HashComparison {
        // The replicated metadata system is not tracking this collection.
        kNotTracked,
        // The scan read an earlier instant than the replayed oplog would describe.
        kPinnedReadTimestamp,
        // Tracked, but nothing has been flushed for this collection yet.
        kNoPersistedEntry,
        // An entry exists but carries no hash.
        kNoPersistedHash,
        // Some oplog entry in the replayed range carried no per-document hash, so not every write
        // in that range could be accounted for and the folded value is incomplete.
        kIncompleteDelta,
        // The comparison threw. Reported rather than propagated so validate can continue.
        kComparisonFailed,
        // An expected value was derived but not yet compared. Never reported.
        kComparable,
        kMatched,
        kMismatched,
    };

    /**
     * Records the outcome of comparing the accumulated collection hash against the expected one,
     * adding an error without stopping validation when they disagree, or a warning while prepared
     * transaction precise checkpoints are enabled. Returns true if they matched.
     * TODO SERVER-139224: Remove the prepared transaction precise checkpoints exception.
     */
    bool recordHashComparison(CollectionHash accumulated, CollectionHash expected);

    /**
     * Why the comparison against the replicated collection hash did or did not happen.
     */
    const boost::optional<HashComparison>& getHashComparison() const {
        return _hashComparison;
    }
    void setHashComparison(HashComparison comparison) {
        _hashComparison = comparison;
    }

    const boost::optional<SHA256Block>& getMetadataHash() const {
        return _metadataHash;
    }
    void setMetadataHash(SHA256Block metadataHash) {
        _metadataHash = std::move(metadataHash);
    }

    const boost::optional<stdx::unordered_map<std::string, std::pair<std::string, int>>>&
    getPartialHashes() const {
        return _partialHashes;
    }
    void setPartialHashes(
        stdx::unordered_map<std::string, std::pair<std::string, int>> partialHashes) {
        _partialHashes = std::move(partialHashes);
    }

    const boost::optional<stdx::unordered_map<std::string, std::vector<BSONObj>>>& getRevealedIds()
        const {
        return _revealedIds;
    }
    void setRevealedIds(stdx::unordered_map<std::string, std::vector<BSONObj>> revealedIds) {
        _revealedIds = std::move(revealedIds);
    }

    bool getRepaired() const {
        return _repaired;
    }
    void setRepaired(bool repaired) {
        _repaired = repaired;
    }

    bool hasStructuralDamage() const {
        return _hasStructuralDamage;
    }

    void setHasStructuralDamage(bool hasStructuralDamage) {
        _hasStructuralDamage = hasStructuralDamage;
    }

    boost::optional<Timestamp> getReadTimestamp() const {
        return _readTimestamp;
    }
    void setReadTimestamp(boost::optional<Timestamp> readTimestampOpt) {
        _readTimestamp = std::move(readTimestampOpt);
    }

    void setFastCountType(boost::optional<collection_validation::FastCountType> fastCountType) {
        _fastCountType = fastCountType;
    }

    void setNumInvalidDocuments(long long numInvalidDocuments) {
        _numInvalidDocuments = numInvalidDocuments;
    }

    long long incrementNumInvalidDocuments(long long increment = 1) {
        _numInvalidDocuments = _numInvalidDocuments.value_or(0) + increment;
        return *_numInvalidDocuments;
    }

    void setNumNonCompliantDocuments(long long numNonCompliantDocuments) {
        _numNonCompliantDocuments = numNonCompliantDocuments;
    }

    long long incrementNumNonCompliantDocuments(long long increment = 1) {
        _numNonCompliantDocuments = _numNonCompliantDocuments.value_or(0) + increment;
        return *_numNonCompliantDocuments;
    }

    void setNumRecords(long long numRecords) {
        _numRecords = numRecords;
    }

    long long incrementNumRecords(long long increment = 1) {
        _numRecords = _numRecords.value_or(0) + increment;
        return *_numRecords;
    }

    boost::optional<long long> getNumRecords() const {
        return _numRecords;
    }

    void setDataSize(long long dataSize) {
        _dataSize = dataSize;
    }

    // Total bytes of record data read during the record store traversal.
    boost::optional<long long> getDataSize() const {
        return _dataSize;
    }

    const std::set<Timestamp>& getRecordTimestamps() const {
        return _recordTimestamps;
    }
    std::set<Timestamp>* getRecordTimestampsPtr() {
        return &_recordTimestamps;
    }
    void addRecordTimestamp(Timestamp recordTimestamp) {
        _recordTimestamps.insert(std::move(recordTimestamp));
    }

    long long getNumRemovedCorruptRecords() const {
        return _numRemovedCorruptRecords;
    }
    void addNumRemovedCorruptRecords(long long numRemovedCorruptRecords) {
        _numRemovedCorruptRecords += numRemovedCorruptRecords;
    }

    long long getNumRemovedExtraIndexEntries() const {
        return _numRemovedExtraIndexEntries;
    }
    void addNumRemovedExtraIndexEntries(long long numRemovedExtraIndexEntries) {
        _numRemovedExtraIndexEntries += numRemovedExtraIndexEntries;
    }

    long long getNumInsertedMissingIndexEntries() const {
        return _numInsertedMissingIndexEntries;
    }
    void addNumInsertedMissingIndexEntries(long long numInsertedMissingIndexEntries) {
        _numInsertedMissingIndexEntries += numInsertedMissingIndexEntries;
    }

    long long getNumDocumentsMovedToLostAndFound() const {
        return _numDocumentsMovedToLostAndFound;
    }
    void addNumDocumentsMovedToLostAndFound(long long numDocumentsMovedToLostAndFound) {
        _numDocumentsMovedToLostAndFound += numDocumentsMovedToLostAndFound;
    }

    long long getNumOutdatedMissingIndexEntry() const {
        return _numOutdatedMissingIndexEntry;
    }
    void addNumOutdatedMissingIndexEntry(long long numOutdatedMissingIndexEntry) {
        _numOutdatedMissingIndexEntry += numOutdatedMissingIndexEntry;
    }

    const ValidateResultsMap& getIndexResultsMap() const {
        return _indexResultsMap;
    }

    ValidateResultsMap& getIndexResultsMap() {
        return _indexResultsMap;
    }

    IndexValidateResults& getIndexValidateResult(const std::string& indexName) {
        return _indexResultsMap[indexName];
    }

    std::string getRepairMode() const {
        return _repairMode;
    }

    boost::optional<long long> getNumRecordStoreSlices() const {
        return _numRecordStoreSlices;
    }

    const boost::optional<RecordStoreTraversalParallelMetrics>&
    getRecordStoreTraversalParallelMetrics() const {
        return _recordStoreTraversalParallelMetrics;
    }

    void setRecordStoreTraversalParallelMetrics(RecordStoreTraversalParallelMetrics metrics) {
        _recordStoreTraversalParallelMetrics = metrics;
    }

    void setRepairMode(collection_validation::RepairMode mode);

    // Takes a bool that indicates the context of the caller and a BSONObjBuilder to append with
    // validate results.
    void appendToResultObj(
        BSONObjBuilder* resultObj,
        bool debugging,
        const SerializationContext& sc = SerializationContext::stateCommandReply()) const;

    void merge(const ValidateResults& other);

private:
    boost::optional<UUID> _uuid;
    boost::optional<NamespaceString> _nss;
    // Up to 1MB of "inconsistency" errors will be kept, i.e. missing/extra index fields.
    static constexpr size_t kMaxIndexInconsistencySize = 1 * 1024 * 1024;

    SizeLimitedBSONObjHeap _extraIndexEntries{kMaxIndexInconsistencySize};
    SizeLimitedBSONObjHeap _missingIndexEntries{kMaxIndexInconsistencySize};
    std::vector<RecordId> _corruptRecords;

    bool _repaired = false;
    std::string _repairMode;
    bool _hasStructuralDamage = false;
    boost::optional<Timestamp> _readTimestamp;

    boost::optional<collection_validation::FastCountType> _fastCountType;

    // Collection stats.
    // If validate doesn't progress far enough to determine these, they will remain nullopt.
    boost::optional<long long> _numInvalidDocuments;
    boost::optional<long long> _numNonCompliantDocuments;
    boost::optional<long long> _numRecords;
    boost::optional<long long> _dataSize;

    // Hashes computed for extended validate.
    boost::optional<SHA256Block> _collectionHash;
    boost::optional<CollectionHash> _xxh3CollectionHash;
    boost::optional<CollectionHash> _expectedXxh3CollectionHash;
    boost::optional<HashComparison> _hashComparison;
    boost::optional<SHA256Block> _metadataHash;
    boost::optional<stdx::unordered_map<std::string, std::pair<std::string, int>>> _partialHashes;
    boost::optional<stdx::unordered_map<std::string, std::vector<BSONObj>>> _revealedIds;

    // Timestamps (startTs, startDurable, stopTs, stopDurableTs) related to records
    // with validation errors. See WiredTigerRecordStore::printRecordMetadata().
    std::set<Timestamp> _recordTimestamps;
    long long _numRemovedCorruptRecords = 0;
    long long _numRemovedExtraIndexEntries = 0;
    long long _numInsertedMissingIndexEntries = 0;
    long long _numDocumentsMovedToLostAndFound = 0;
    long long _numOutdatedMissingIndexEntry = 0;

    // Maps index names to index-specific validation results.
    ValidateResultsMap _indexResultsMap;

    // Collection Scan Metadata
    // Populate only if parallel record store scan. Reports the number of slices scanned in Phase 1
    // traversal.
    boost::optional<long long> _numRecordStoreSlices;
    // Populate only if parallel record store scan.
    boost::optional<RecordStoreTraversalParallelMetrics> _recordStoreTraversalParallelMetrics;
};

/**
 * Renders a hash comparison outcome for the validate reply.
 */
std::string_view toString(ValidateResults::HashComparison comparison);

}  // namespace mongo
