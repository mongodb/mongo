// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/replicated_fast_count/replicated_fast_count_test_helpers.h"

#include "mongo/db/collection_crud/collection_write_path.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/op_observer/op_observer_impl.h"
#include "mongo/db/op_observer/op_observer_registry.h"
#include "mongo/db/op_observer/operation_logger_impl.h"
#include "mongo/db/record_id_helpers.h"
#include "mongo/db/repl/apply_ops.h"
#include "mongo/db/repl/apply_ops_command_info.h"
#include "mongo/db/repl/container_oplog_entry_gen.h"
#include "mongo/db/repl/container_oplog_entry_serialization.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/oplog_interface_local.h"
#include "mongo/db/repl/truncate_range_oplog_entry_gen.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_delta_utils.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_init.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_manager.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_uncommitted_changes.h"
#include "mongo/db/replicated_fast_count/size_count_store.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/create_collection.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/storage/container.h"
#include "mongo/db/storage/exceptions.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/kv/kv_engine.h"
#include "mongo/db/storage/record_store.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/platform/atomic.h"
#include "mongo/stdx/thread.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/time_support.h"

namespace mongo::replicated_fast_count::test_helpers {
namespace {
ValidatorMetricValues readValidatorMetrics(otel::metrics::OtelMetricsCapturer& capturer) {
    using otel::metrics::MetricNames;
    return {
        .recorded = capturer.readInt64Counter(MetricNames::kReplicatedFastCountWatermarksRecorded),
        .evicted = capturer.readInt64Counter(MetricNames::kReplicatedFastCountWatermarksEvicted),
        .skipped = capturer.readInt64Counter(MetricNames::kReplicatedFastCountCheckpointsSkipped),
        .succeeded =
            capturer.readInt64Counter(MetricNames::kReplicatedFastCountValidationSuccessCount),
        .failed =
            capturer.readInt64Counter(MetricNames::kReplicatedFastCountValidationFailureCount),
    };
}
}  // namespace

using namespace std::literals::string_view_literals;

bool findPersistedDocInContainer(OperationContext* opCtx, const UUID& uuid, BSONObj& outDoc) {
    Lock::GlobalLock globalLock(opCtx, MODE_IS);
    auto* engine = opCtx->getServiceContext()->getStorageEngine()->getEngine();
    auto rs = engine->getRecordStore(opCtx,
                                     NamespaceString::kAdminCommandNamespace,
                                     ident::kFastCountMetadataStore,
                                     RecordStore::Options{.keyFormat = KeyFormat::String},
                                     /*uuid=*/boost::none);
    auto containerVariant = rs->getContainer();
    invariant(
        std::holds_alternative<std::reference_wrapper<StringKeyedContainer>>(containerVariant),
        "Fast count metadata store is expected to be a StringKeyedContainer in container "
        "mode");
    auto& container =
        std::get<std::reference_wrapper<StringKeyedContainer>>(containerVariant).get();
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx);
    auto cursor = container.getCursor(ru);

    auto cdr = uuid.toCDR();
    const std::span<const char> keySpan{reinterpret_cast<const char*>(cdr.data()), cdr.length()};
    auto result = cursor->find(keySpan);
    if (!result) {
        return false;
    }
    // Copy the BSON out of the cursor-owned span so 'outDoc' outlives the cursor.
    outDoc = BSONObj(*result).getOwned();
    return true;
}

void checkFastCountMetadataInInternalStore(OperationContext* opCtx,
                                           const UUID& uuid,
                                           bool expectPersisted,
                                           int64_t expectedCount,
                                           int64_t expectedSize) {
    BSONObj persisted;
    const bool found = findPersistedDocInContainer(opCtx, uuid, persisted);

    EXPECT_EQ(found, expectPersisted);
    if (!expectPersisted) {
        return;
    }
    const int64_t persistedCount = persisted.getField(replicated_fast_count::kMetadataKey)
                                       .Obj()
                                       .getField(replicated_fast_count::kCountKey)
                                       .Long();
    const int64_t persistedSize = persisted.getField(replicated_fast_count::kMetadataKey)
                                      .Obj()
                                      .getField(replicated_fast_count::kSizeKey)
                                      .Long();
    EXPECT_EQ(persistedCount, expectedCount);
    EXPECT_EQ(persistedSize, expectedSize);

    ASSERT_TRUE(persisted.hasField(replicated_fast_count::kValidAsOfKey));
}

void checkUncommittedSizeCount(OperationContext* opCtx,
                               UUID uuid,
                               CollectionSizeCount expectedSizeCount) {
    const CollectionSizeCount uncommittedSizeAndCount =
        UncommittedFastCountChanges::find(opCtx, uuid);
    EXPECT_EQ(uncommittedSizeAndCount, expectedSizeCount);
}

void checkCommittedSizeCount(OperationContext* opCtx,
                             UUID uuid,
                             CollectionSizeCount expectedSizeCount) {
    const auto catalog = CollectionCatalog::latest(opCtx->getServiceContext());
    const Collection* collection = catalog->lookupCollectionByUUID(opCtx, uuid);
    invariant(collection);
    const RecordStore* recordStore = collection->getRecordStore();
    EXPECT_EQ(recordStore->numRecords(), expectedSizeCount.count);
    EXPECT_EQ(recordStore->dataSize(), expectedSizeCount.size);
}

void insertDocs(OperationContext* opCtx,
                replicated_fast_count::ReplicatedFastCountManager* fastCountManager,
                const NamespaceString& nss,
                int numDocs,
                int64_t startingCount,
                int64_t startingSize,
                const std::function<BSONObj(int)>& makeDoc,
                const BSONObj& sampleDoc,
                bool abortWithoutCommit) {

    auto coll = acquireCollection(
        opCtx,
        CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kWrite),
        MODE_IX);

    {
        WriteUnitOfWork wuow{opCtx, WriteUnitOfWork::nonAtomicGroup};
        for (int i = startingCount; i < startingCount + numDocs; ++i) {
            BSONObj doc = makeDoc(i);
            ASSERT_OK(Helpers::insert(opCtx, coll.getCollectionPtr(), doc));
        }
        checkUncommittedSizeCount(
            opCtx, coll.uuid(), {.size = numDocs * sampleDoc.objsize(), .count = numDocs});
        checkCommittedSizeCount(opCtx, coll.uuid(), {.size = startingSize, .count = startingCount});
        if (!abortWithoutCommit) {
            wuow.commit();
        }
    }

    if (abortWithoutCommit) {
        checkCommittedSizeCount(opCtx, coll.uuid(), {.size = startingSize, .count = startingCount});
    } else {
        checkCommittedSizeCount(opCtx,
                                coll.uuid(),
                                {.size = startingSize + numDocs * sampleDoc.objsize(),
                                 .count = startingCount + numDocs});
    }

    checkUncommittedSizeCount(opCtx, coll.uuid(), {.size = 0, .count = 0});
}

void updateDocs(OperationContext* opCtx,
                replicated_fast_count::ReplicatedFastCountManager* fastCountManager,
                const NamespaceString& nss,
                int startIdx,
                int endIdx,
                int64_t startingCount,
                int64_t startingSize,
                const std::function<BSONObj(int)>& makeUpdatedDoc,
                const BSONObj& sampleDocBeforeUpdate,
                const BSONObj& sampleDocAfterUpdate) {

    ASSERT(endIdx >= startIdx);
    auto coll = acquireCollection(
        opCtx,
        CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kWrite),
        MODE_IX);

    const int64_t sizeDelta = sampleDocAfterUpdate.objsize() - sampleDocBeforeUpdate.objsize();
    const int numTotalUpdates = endIdx - startIdx + 1;

    {
        WriteUnitOfWork wuow{opCtx, WriteUnitOfWork::nonAtomicGroup};
        for (int i = startIdx; i <= endIdx; ++i) {
            BSONObj updated = makeUpdatedDoc(i);
            Helpers::update(opCtx, coll, BSON("_id" << i), BSON("$set" << updated));
        }
        checkCommittedSizeCount(opCtx, coll.uuid(), {.size = startingSize, .count = startingCount});
        checkUncommittedSizeCount(
            opCtx, coll.uuid(), {.size = numTotalUpdates * sizeDelta, .count = 0});
        wuow.commit();
    }

    checkCommittedSizeCount(
        opCtx,
        coll.uuid(),
        {.size = startingSize + numTotalUpdates * sizeDelta, .count = startingCount});
    checkUncommittedSizeCount(opCtx, coll.uuid(), {.size = 0, .count = 0});
}

void deleteDocsByIDRange(OperationContext* opCtx,
                         replicated_fast_count::ReplicatedFastCountManager* fastCountManager,
                         const NamespaceString& nss,
                         int startIdx,
                         int endIdx,
                         int64_t startingCount,
                         int64_t startingSize,
                         const BSONObj& sampleDoc) {
    ASSERT(endIdx >= startIdx);

    auto coll = acquireCollection(
        opCtx,
        CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kWrite),
        MODE_IX);

    const int numTotalDeletes = endIdx - startIdx + 1;
    ASSERT(numTotalDeletes <= startingCount);
    ASSERT(numTotalDeletes * sampleDoc.objsize() <= startingSize);
    {
        WriteUnitOfWork wuow{opCtx, WriteUnitOfWork::nonAtomicGroup};
        for (int i = startIdx; i <= endIdx; ++i) {
            RecordId rid = Helpers::findOne(opCtx, coll, BSON("_id" << i));
            Helpers::deleteByRid(opCtx, coll, rid);
        }
        checkCommittedSizeCount(opCtx, coll.uuid(), {.size = startingSize, .count = startingCount});
        checkUncommittedSizeCount(
            opCtx,
            coll.uuid(),
            {.size = -numTotalDeletes * sampleDoc.objsize(), .count = -numTotalDeletes});
        wuow.commit();
    }

    checkCommittedSizeCount(opCtx,
                            coll.uuid(),
                            {.size = startingSize - (numTotalDeletes)*sampleDoc.objsize(),
                             .count = startingCount - numTotalDeletes});
    checkUncommittedSizeCount(opCtx, coll.uuid(), {.size = 0, .count = 0});
}

OplogCursorMock::OplogCursorMock(std::list<repl::OplogEntry> entries) {
    for (const auto& entry : entries) {
        _records.emplace_back(RecordId(entry.getTimestamp().asULL()),
                              entry.getEntry().toBSON().getOwned());
    }
}

OplogCursorMock::OplogCursorMock(std::list<repl::OplogEntry> entries,
                                 int throwWriteConflictOnNthCall)
    : OplogCursorMock(std::move(entries)) {
    _throwOnNthCall = throwWriteConflictOnNthCall;
}

boost::optional<Record> OplogCursorMock::next(size_t) {
    if (++_nextCallCount == _throwOnNthCall) {
        throwWriteConflictException("OplogCursorMock injected WriteConflictException");
    }

    if (_records.empty()) {
        return boost::none;
    }

    if (!_initialized) {
        _initialized = true;
        _it = _records.cbegin();
    } else {
        ++_it;
    }

    if (_it == _records.cend()) {
        _initialized = false;
        return boost::none;
    }

    return Record{_it->first, RecordData(_it->second.objdata(), _it->second.objsize())};
}

boost::optional<Record> OplogCursorMock::seekExact(const RecordId& id) {
    for (auto it = _records.cbegin(); it != _records.cend(); ++it) {
        if (it->first == id) {
            _initialized = true;
            _it = it;
            return Record{it->first, RecordData(it->second.objdata(), it->second.objsize())};
        }
    }
    _initialized = false;
    return boost::none;
}

boost::optional<Record> OplogCursorMock::seek(const RecordId& start,
                                              BoundInclusion boundInclusion) {
    invariant(boundInclusion == BoundInclusion::kExclude);
    for (auto it = _records.cbegin(); it != _records.cend(); ++it) {
        if (it->first > start) {
            _initialized = true;
            _it = it;
            return Record{it->first, RecordData(it->second.objdata(), it->second.objsize())};
        }
    }
    _initialized = false;
    return {};
}

std::vector<repl::OplogEntry> getOplogEntriesMatching(
    OperationContext* opCtx, std::function<bool(const repl::OplogEntry&)> predicate) {

    repl::OplogInterfaceLocal oplogInterface(opCtx);
    auto oplogIter = oplogInterface.makeIterator();

    std::vector<repl::OplogEntry> matchedEntries;
    while (true) {
        auto sw = oplogIter->next();
        if (sw.getStatus() == ErrorCodes::CollectionIsEmpty) {
            break;
        }
        ASSERT_OK(sw.getStatus());
        auto obj = sw.getValue().first.getOwned();

        auto swEntry = repl::OplogEntry::parse(obj);
        ASSERT_OK(swEntry.getStatus());
        const auto& entry = swEntry.getValue();
        if (predicate(entry)) {
            matchedEntries.push_back(entry);
        }
    }

    // Iterator returns newest-first; reverse to get ascending ts.
    std::reverse(matchedEntries.begin(), matchedEntries.end());

    return matchedEntries;
}

std::vector<repl::OplogEntry> getApplyOpsForNss(OperationContext* opCtx,
                                                const NamespaceString& innerNss) {

    auto predicate = [&](const repl::OplogEntry& entry) {
        if (entry.getOpType() != repl::OpTypeEnum::kCommand ||
            entry.getCommandType() != repl::OplogEntry::CommandType::kApplyOps) {
            return false;
        }

        std::vector<repl::OplogEntry> inner;
        repl::ApplyOps::extractOperationsTo(entry, entry.getEntry().toBSON(), &inner);

        for (const auto& innerEntry : inner) {
            if (innerEntry.getNss() == innerNss) {
                return true;
            }
        }
        return false;
    };

    return getOplogEntriesMatching(opCtx, predicate);
}

repl::OplogEntry getLatestApplyOpsForNss(OperationContext* opCtx, const NamespaceString& innerNss) {
    auto entries = getApplyOpsForNss(opCtx, innerNss);
    ASSERT_FALSE(entries.empty()) << "Expected at least one applyOps entry for "
                                  << innerNss.toStringForErrorMsg();
    return entries.back();
}

std::vector<repl::OplogEntry> getApplyOpsForFastCountStore(OperationContext* opCtx) {
    auto predicate = [&](const repl::OplogEntry& entry) {
        if (entry.getOpType() != repl::OpTypeEnum::kCommand ||
            entry.getCommandType() != repl::OplogEntry::CommandType::kApplyOps) {
            return false;
        }

        std::vector<repl::OplogEntry> inner;
        repl::ApplyOps::extractOperationsTo(entry, entry.getEntry().toBSON(), &inner);

        for (const auto& innerEntry : inner) {
            // Container-backed path: inner op is a container op on the fast count metadata ident.
            if (auto container = innerEntry.getContainer();
                container && ident::isReplicatedFastCountIdent(*container)) {
                return true;
            }
        }
        return false;
    };

    return getOplogEntriesMatching(opCtx, predicate);
}

repl::OplogEntry getLatestApplyOpsForFastCountStore(OperationContext* opCtx) {
    auto entries = getApplyOpsForFastCountStore(opCtx);
    ASSERT_FALSE(entries.empty())
        << "Expected at least one applyOps entry for the replicated fast count store";
    return entries.back();
}

namespace {
struct ObservedApplyOp {
    FastCountOpType opType{FastCountOpType::kInsert};
    UUID uuid{UUID::gen()};
    boost::optional<int64_t> observedCount;
    boost::optional<int64_t> observedSize;
};

// Parses the meta subobject of a persisted Entry BSON into count/size observed values.
void readMetaFieldsInto(const BSONObj& entryBson, ObservedApplyOp& out) {
    const auto metaField = entryBson.getField(replicated_fast_count::kMetadataKey);
    ASSERT_TRUE(metaField.isABSONObj())
        << "Entry meta field missing or not an object for UUID " << out.uuid << ": " << entryBson;
    const BSONObj metaObj = metaField.Obj();
    const auto countElem = metaObj.getField(replicated_fast_count::kCountKey);
    const auto sizeElem = metaObj.getField(replicated_fast_count::kSizeKey);
    EXPECT_TRUE(countElem.isNumber())
        << "Count field not numeric for UUID " << out.uuid << ": " << countElem;
    EXPECT_TRUE(sizeElem.isNumber())
        << "Size field not numeric for UUID " << out.uuid << ": " << sizeElem;
    out.observedCount = countElem.safeNumberLong();
    out.observedSize = sizeElem.safeNumberLong();
}

ObservedApplyOp parseContainerInnerOp(const repl::OplogEntry& innerEntry) {
    ObservedApplyOp out;
    // Container writes carry the full Entry BSON (no diff), so both kInsert and kUpdate surface
    // both count and size.
    repl::ContainerKey key;
    repl::ContainerVal val;
    switch (innerEntry.getOpType()) {
        case repl::OpTypeEnum::kContainerInsert: {
            out.opType = FastCountOpType::kInsert;
            const auto parsed = repl::ContainerInsertOplogEntryO::parse(
                innerEntry.getObject(), IDLParserContext("ContainerInsertOplogEntryO"));
            key = parsed.getKey();
            val = parsed.getValue().value();
            break;
        }
        case repl::OpTypeEnum::kContainerUpdate: {
            out.opType = FastCountOpType::kUpdate;
            const auto parsed = repl::ContainerUpdateOplogEntryO::parse(
                innerEntry.getObject(), IDLParserContext("ContainerUpdateOplogEntryO"));
            key = parsed.getKey();
            val = parsed.getValue();
            break;
        }
        case repl::OpTypeEnum::kContainerDelete: {
            out.opType = FastCountOpType::kDelete;
            const auto parsed = repl::ContainerDeleteOplogEntryO::parse(
                innerEntry.getObject(), IDLParserContext("ContainerDeleteOplogEntryO"));
            key = parsed.getKey();
            break;
        }
        default: {
            FAIL(std::string("Unexpected opType for container fast-count applyOps inner op: ") +
                 std::string{idl::serialize(innerEntry.getOpType())});
            return out;
        }
    }

    ASSERT_FALSE(key.isIntKey());
    const auto keyBytes = key.getBytesKey();
    out.uuid = UUID::fromCDR(ConstDataRange(keyBytes.data(), keyBytes.data() + keyBytes.size()));

    if (out.opType == FastCountOpType::kDelete) {
        return out;
    }

    const BSONObj entryBson = BSONObj(val.data()).getOwned();
    readMetaFieldsInto(entryBson, out);
    return out;
}
}  // namespace

void assertFastCountApplyOpsMatches(const repl::OplogEntry& applyOpsEntry,
                                    const std::vector<ExpectedFastCountOp>& expectedOps) {
    EXPECT_EQ(repl::OpTypeEnum::kCommand, applyOpsEntry.getOpType());
    EXPECT_EQ(repl::OplogEntry::CommandType::kApplyOps, applyOpsEntry.getCommandType());
    EXPECT_EQ("admin.$cmd"sv, applyOpsEntry.getNss().ns_forTest());

    std::map<UUID, ExpectedFastCountOp> expectedByUuid;
    for (const auto& e : expectedOps) {
        auto [it, inserted] = expectedByUuid.emplace(e.uuid, e);
        EXPECT_TRUE(inserted) << "Duplicate expected UUID in test: " << e.uuid;
    }

    std::vector<repl::OplogEntry> innerOperations;
    repl::ApplyOps::extractOperationsTo(
        applyOpsEntry, applyOpsEntry.getEntry().toBSON(), &innerOperations);

    int seenFastCountOps = 0;
    for (const auto& innerEntry : innerOperations) {
        // Timestamp-store ops are written alongside metadata ops in the same applyOps; skip them
        // here since they aren't part of the per-collection metadata being validated.
        ObservedApplyOp observed;
        auto container = innerEntry.getContainer();
        ASSERT_TRUE(container) << "Expected container-backed fast count op in applyOps payload. "
                               << applyOpsEntry.toStringForLogging() << " Inner operation "
                               << innerEntry.toStringForLogging();
        if (*container == ident::kFastCountMetadataStoreTimestamps) {
            continue;
        }
        EXPECT_EQ(ident::kFastCountMetadataStore, *container)
            << "Found unexpected non-fast-count container op in applyOps payload. "
            << applyOpsEntry.toStringForLogging() << " Inner operation "
            << innerEntry.toStringForLogging();
        observed = parseContainerInnerOp(innerEntry);

        auto it = expectedByUuid.find(observed.uuid);
        if (it == expectedByUuid.end()) {
            continue;
        }
        const auto& expected = it->second;
        EXPECT_EQ(expected.opType, observed.opType)
            << "Mismatched op type for UUID " << observed.uuid;

        if (expected.expectedCount && observed.observedCount) {
            EXPECT_EQ(*expected.expectedCount, *observed.observedCount)
                << "Mismatched fast-count 'count' for UUID " << observed.uuid;
        }
        if (expected.expectedSize && observed.observedSize) {
            EXPECT_EQ(*expected.expectedSize, *observed.observedSize)
                << "Mismatched fast-count 'size' for UUID " << observed.uuid;
        }

        ++seenFastCountOps;
    }

    EXPECT_EQ(seenFastCountOps, expectedByUuid.size())
        << "Expected " << expectedByUuid.size() << " fast-count ops in applyOps, saw "
        << seenFastCountOps;
}

void assertReplicatedSizeCountMeta(const repl::OplogEntry& oplogEntry, int32_t expectedSizeDelta) {
    const auto& entrySizeMeta = oplogEntry.getSizeMetadata();
    ASSERT_TRUE(entrySizeMeta.has_value());
    const auto* perOpMeta = std::get_if<SingleOpSizeMetadata>(&entrySizeMeta.value());
    ASSERT_NE(perOpMeta, nullptr);
    EXPECT_EQ(perOpMeta->getSz(), expectedSizeDelta);
}

void assertOpMatchesSpec(const repl::OplogEntry& oplogEntry, const OpValidationSpec& entrySpec) {
    ASSERT_EQ(entrySpec.uuid, oplogEntry.getUuid());
    ASSERT_EQ(entrySpec.opType, oplogEntry.getOpType());
    assertReplicatedSizeCountMeta(oplogEntry, entrySpec.expectedSizeDelta);
}

void assertOpsMatchSpecs(const std::vector<repl::OplogEntry>& oplogEntries,
                         const std::vector<OpValidationSpec>& entrySpecs) {
    ASSERT_EQ(entrySpecs.size(), oplogEntries.size());
    for (size_t i = 0; i < oplogEntries.size(); i++) {
        const auto opSpec = entrySpecs[i];
        const auto opEntry = oplogEntries[i];
        assertOpMatchesSpec(opEntry, opSpec);
    }
}

boost::optional<repl::OplogEntry> getMostRecentOplogEntry(OperationContext* opCtx,
                                                          const NamespaceString& nss,
                                                          const repl::OpTypeEnum& opType) {
    repl::OplogInterfaceLocal oplogInterface(opCtx);
    auto oplogIter = oplogInterface.makeIterator();

    while (true) {
        auto sw = oplogIter->next();
        if (sw.getStatus() == ErrorCodes::CollectionIsEmpty) {
            break;
        }
        ASSERT_OK(sw.getStatus());
        auto obj = sw.getValue().first.getOwned();

        auto swEntry = repl::OplogEntry::parse(obj);
        ASSERT_OK(swEntry.getStatus());
        const auto& entry = swEntry.getValue();
        if (entry.getNss() == nss && entry.getOpType() == opType) {
            return entry;
        }
    }
    return boost::none;  // No oplog entry found.
}

CollectionSizeCount scanForAccurateSizeCount(OperationContext* opCtx, const NamespaceString& nss) {
    auto collAcq = acquireCollection(
        opCtx,
        CollectionAcquisitionRequest(nss,
                                     PlacementConcern(boost::none, ShardVersion::UNTRACKED()),
                                     repl::ReadConcernArgs::get(opCtx),
                                     AcquisitionPrerequisites::kRead),
        MODE_IS);

    auto cursor = collAcq.getCollectionPtr()->getCursor(opCtx, /*forward=*/true);

    CollectionSizeCount sizeCount;
    for (auto record = cursor->next(); record; record = cursor->next()) {
        sizeCount.count++;
        sizeCount.size += record->data.size();
    }
    return sizeCount;
}

absl::flat_hash_map<UUID, CollectionSizeCount> extractSizeCountDeltasForApplyOps(
    const repl::OplogEntry& applyOpsEntry) {
    replicated_fast_count::ReplicatedMetadataDeltas entries;
    replicated_fast_count::extractReplicatedMetadataDeltasForApplyOps(applyOpsEntry, entries);
    absl::flat_hash_map<UUID, CollectionSizeCount> deltas;
    for (const auto& [uuid, entry] : entries) {
        deltas[uuid] = entry.metadata.sizeCount;
    }
    return deltas;
}


namespace {
repl::OplogEntrySizeMetadata makeOperationSizeMetadata(int32_t replicatedSizeDelta,
                                                       boost::optional<CollectionHash> hash) {
    SingleOpSizeMetadata m;
    m.setSz(replicatedSizeDelta);
    m.setH(hash);
    return m;
}
}  // namespace

repl::OplogEntry makeOplogEntry(Timestamp ts,
                                NsAndUUID userColl,
                                repl::OpTypeEnum opType,
                                int32_t sizeDelta,
                                boost::optional<CollectionHash> hash) {
    return repl::DurableOplogEntry{repl::DurableOplogEntryParams{
        .opTime = repl::OpTime(ts, 1),
        .opType = opType,
        .nss = userColl.nss,
        .uuid = userColl.uuid,
        .oField = BSONObj(),
        .sizeMetadata = makeOperationSizeMetadata(sizeDelta, hash),
        .wallClockTime = Date_t::now(),
    }};
}

repl::OplogEntry makeOplogEntry(const Timestamp ts, NsAndUUID userColl, repl::OpTypeEnum opType) {
    return repl::DurableOplogEntry{repl::DurableOplogEntryParams{
        .opTime = repl::OpTime(ts, 1),
        .opType = opType,
        .nss = userColl.nss,
        .uuid = userColl.uuid,
        .oField = BSONObj(),
        .wallClockTime = Date_t::now(),
    }};
}

repl::OplogEntry makeContainerOplogEntry(Timestamp ts,
                                         std::string_view containerIdent,
                                         repl::OpTypeEnum opType) {
    // Placeholder values for the container write key-value pair. These are never read by the oplog
    // parsing code but would normally contain a UUID key and collection metadata value.
    constexpr int64_t kKey = 1;
    static const char kValue[] = "\0";
    const auto key = repl::ContainerKey(kKey);
    const auto value = repl::ContainerVal(std::span<const char>(kValue, 1));

    BSONObj o = [&] {
        switch (opType) {
            case repl::OpTypeEnum::kContainerInsert: {
                repl::ContainerInsertOplogEntryO o;
                o.setKey(key);
                o.setValue(value);
                return o.toBSON();
            }
            case repl::OpTypeEnum::kContainerUpdate: {
                repl::ContainerUpdateOplogEntryO o;
                o.setKey(key);
                o.setValue(value);
                o.setVersion(
                    static_cast<int64_t>(container::UpdateOplogEntryVersion::kFullReplacementV1));
                return o.toBSON();
            }
            case repl::OpTypeEnum::kContainerDelete: {
                repl::ContainerDeleteOplogEntryO o;
                o.setKey(key);
                return o.toBSON();
            }
            default:
                MONGO_UNREACHABLE;
        }
    }();

    return repl::DurableOplogEntry{repl::DurableOplogEntryParams{
        .opTime = repl::OpTime(ts, 1),
        .opType = opType,
        .nss = NamespaceString::kContainerNamespace,
        .container = containerIdent,
        .oField = o,
        .wallClockTime = Date_t::now(),
    }};
}

repl::OplogEntry makeTruncateRangeOplogEntry(Timestamp ts,
                                             NsAndUUID userColl,
                                             int64_t bytesDeleted,
                                             int64_t docsDeleted) {
    TruncateRangeOplogEntry objectEntry(
        userColl.nss, RecordId(), RecordId(), bytesDeleted, docsDeleted);
    return repl::DurableOplogEntry{repl::DurableOplogEntryParams{
        .opTime = repl::OpTime(ts, 1),
        .opType = repl::OpTypeEnum::kCommand,
        .nss = userColl.nss.getCommandNS(),
        .uuid = userColl.uuid,
        .oField = objectEntry.toBSON(),
        .wallClockTime = Date_t::now(),
    }};
}

repl::OplogEntry makeCreateOplogEntry(Timestamp ts, NsAndUUID userColl, bool fromMigrate) {
    return repl::DurableOplogEntry{repl::DurableOplogEntryParams{
        .opTime = repl::OpTime(ts, 1),
        .opType = repl::OpTypeEnum::kCommand,
        .nss = userColl.nss.getCommandNS(),
        .uuid = userColl.uuid,
        .fromMigrate = fromMigrate ? boost::optional<bool>(true) : boost::none,
        // Replicated record IDs must be enabled for a collection while we use functions like
        // makeInsertOplogEntryWithRecordIdAndSizeMetadata(). Otherwise, we hit tassert 11454701.
        // TODO(SERVER-137466): Remove this recordIdsReplicated BSON field.
        .oField = BSON("create" << userColl.nss.coll() << "recordIdsReplicated" << true),
        .wallClockTime = Date_t::now(),
    }};
}

repl::OplogEntry makeDropOplogEntry(Timestamp ts, NsAndUUID userColl) {
    return repl::DurableOplogEntry{repl::DurableOplogEntryParams{
        .opTime = repl::OpTime(ts, 1),
        .opType = repl::OpTypeEnum::kCommand,
        .nss = userColl.nss.getCommandNS(),
        .uuid = userColl.uuid,
        .oField = BSON("drop" << userColl.nss.coll()),
        .wallClockTime = Date_t::now(),
    }};
}

repl::OplogEntry makeWatermarkOplogEntry(Timestamp ts) {
    return repl::DurableOplogEntry{repl::DurableOplogEntryParams{
        .opTime = repl::OpTime(ts, 1),
        .opType = repl::OpTypeEnum::kNoop,
        .nss = NamespaceString{},
        .oField = BSON("msg" << kWatermarkMsg),
        .wallClockTime = Date_t::now(),
    }};
}

void writeToOplog(OperationContext* opCtx, const repl::OplogEntry& oplogEntry) {
    InsertStatement insert(oplogEntry.getEntry().toBSON());
    insert.replicatedRecordId = massertStatusOK(
        record_id_helpers::keyForOptime(oplogEntry.getTimestamp(), KeyFormat::Long));

    AutoGetOplogFastPath oplogWrite(opCtx, OplogAccessMode::kWrite);
    const auto& coll = oplogWrite.getCollection();
    WriteUnitOfWork wuow(opCtx);
    ASSERT_OK(collection_internal::insertDocument(opCtx, coll, insert, nullptr));
    wuow.commit();
}

boost::optional<SizeCountStore::Entry> insertSizeCountEntry(OperationContext* opCtx,
                                                            SizeCountStore& store,
                                                            UUID uuid,
                                                            const SizeCountStore::Entry& entry) {
    Lock::GlobalLock writeLock(opCtx, MODE_IX);
    WriteUnitOfWork wuow(opCtx);
    const boost::optional<SizeCountStore::Entry> oldValue = store.insert(opCtx, uuid, entry);
    wuow.commit();
    return oldValue;
}

boost::optional<Timestamp> insertSizeCountTimestamp(OperationContext* opCtx,
                                                    SizeCountTimestampStore& store,
                                                    Timestamp timestamp) {
    Lock::GlobalLock writeLock(opCtx, MODE_IX);
    WriteUnitOfWork wuow(opCtx);
    const auto oldValue = store.insert(opCtx, timestamp);
    wuow.commit();
    return oldValue;
}

BSONObj makeEntryBson(int64_t count, int64_t size) {
    return BSON(replicated_fast_count::kValidAsOfKey
                << Timestamp(1, 1) << replicated_fast_count::kMetadataKey
                << BSON(replicated_fast_count::kCountKey << count << replicated_fast_count::kSizeKey
                                                         << size));
}

std::span<const char> uuidSpan(const UUID& u) {
    auto cdr = u.toCDR();
    return std::span<const char>{reinterpret_cast<const char*>(cdr.data()), cdr.length()};
}

ContainerFastCountStores createContainerFastCountStores(OperationContext* opCtx) {
    ASSERT_OK(createInternalFastCountContainers(opCtx,
                                                NamespaceString::kAdminCommandNamespace,
                                                ident::kFastCountMetadataStore,
                                                KeyFormat::String,
                                                ident::kFastCountMetadataStoreTimestamps,
                                                KeyFormat::Long,
                                                /*writeToOplog=*/false));
    KVEngine* engine = opCtx->getServiceContext()->getStorageEngine()->getEngine();
    return ContainerFastCountStores{
        .sizeCountStore = std::make_unique<SizeCountStore>(
            engine->getRecordStore(opCtx,
                                   NamespaceString::kAdminCommandNamespace,
                                   ident::kFastCountMetadataStore,
                                   RecordStore::Options{.keyFormat = KeyFormat::String},
                                   /*uuid=*/boost::none)),
        .timestampStore = std::make_unique<SizeCountTimestampStore>(
            engine->getRecordStore(opCtx,
                                   NamespaceString::kAdminCommandNamespace,
                                   ident::kFastCountMetadataStoreTimestamps,
                                   RecordStore::Options{.keyFormat = KeyFormat::Long},
                                   /*uuid=*/boost::none))};
}

std::span<const char> bsonSpan(const BSONObj& obj) {
    return std::span<const char>{obj.objdata(), static_cast<size_t>(obj.objsize())};
};

void registerOpObserverForTest(ServiceContext* service) {
    auto* registry = dynamic_cast<OpObserverRegistry*>(service->getOpObserver());
    ASSERT(registry);
    registry->addObserver(
        std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerImpl>()));
}

Timestamp waitForFlush(OperationContext* opCtx,
                       SizeCountTimestampStore& timestampStore,
                       std::function<void()> requestFlush) {
    constexpr Seconds kWaitDeadline{30};
    const Date_t deadline = Date_t::now() + kWaitDeadline;
    auto readValidAsOf = [&] {
        Lock::GlobalLock lk(opCtx, MODE_IS);
        return timestampStore.read(opCtx);
    };
    const Timestamp afterTs = readValidAsOf().value_or(Timestamp::min());
    // Retry in a loop because the tailer may not have buffered the work yet, in which case the
    // flush cycle is a no-op.
    while (readValidAsOf().value_or(Timestamp::min()) <= afterTs && Date_t::now() < deadline) {
        requestFlush();
        // The fixture does not run the oplog visibility thread, which is what wakes the tailer's
        // capped-insert notifier in production. Signal as a stand-in so the tailer rescans after
        // the flusher writes its watermark.
        repl::signalOplogWaiters();
        sleepFor(Milliseconds(10));
    }
    const boost::optional<Timestamp> newValidAsOf = readValidAsOf();
    invariant(
        newValidAsOf.has_value() && newValidAsOf > afterTs,
        "waitForFlush(): checkpoint valid-as-of did not advance past the requested timestamp");
    return *newValidAsOf;
}

void waitForFlushFailpoint(FailPointEnableBlock& fp, std::function<void()> requestFlush) {
    // We need to spawn a thread because the Failpoint API does not provide a non-blocking way to
    // check the number of times the failpoint has been entered.
    // TODO(SERVER-135644): Remove this thread spawn.
    Atomic<bool> stop{false};
    stdx::thread driver([&] {
        while (!stop.load()) {
            repl::signalOplogWaiters();
            requestFlush();
            sleepFor(Milliseconds(10));
        }
    });
    fp.wait();
    stop.store(true);
    driver.join();
}

repl::OplogEntry makeWatermarkEntry(Timestamp ts) {
    return repl::OplogEntry(BSON("ts" << ts << "t" << -1 << "v" << 2 << "wall" << Date_t() << "op"
                                      << "n"
                                      << "ns" << ""
                                      << "o" << BSON("msg" << std::string(kWatermarkMsg))));
}

repl::OplogEntry makeRepairNoopEntry(Timestamp ts, UUID uuid, BSONObj metadata) {
    return repl::OplogEntry(
        BSON("ts" << ts << "t" << -1 << "v" << 2 << "wall" << Date_t() << "op"
                  << "n"
                  << "ns" << ""
                  << "o" << BSON("msg" << "Repairing collection's replicated metadata with diffs")
                  << "o2"
                  << BSON("type" << kRepairReplicatedMetadataType << "uuid" << uuid << "m"
                                 << metadata)));
}

repl::OplogEntry makeCheckpointEntry(CheckpointTimestamps timestamps,
                                     const std::vector<CheckpointWriteSpec>& writes) {
    invariant(!writes.empty(),
              "A checkpoint must carry at least one metadata store write to be classified as a "
              "checkpoint");
    std::vector<BSONObj> innerOps;
    for (const auto& spec : writes) {
        const auto keyBytes = SizeCountStore::uuidToContainerKey(spec.uuid);
        const std::string keyStorage(keyBytes.data(), keyBytes.size());
        const repl::ContainerKey key(std::span<const char>(keyStorage.data(), keyStorage.size()));

        BSONObjBuilder oBuilder;
        key.serialize("k", &oBuilder);
        if (spec.metadata.has_value()) {
            BSONObjBuilder metaBuilder;
            metaBuilder.append("ct", spec.metadata->sizeCount.count);
            metaBuilder.append("sz", spec.metadata->sizeCount.size);
            if (spec.metadata->hash) {
                metaBuilder << kHashKey << *spec.metadata->hash;
            }
            const BSONObj value =
                BSON("valid-as-of" << timestamps.validAsOf << "meta" << metaBuilder.obj());
            const repl::ContainerVal valueView(
                std::span<const char>(value.objdata(), value.objsize()));
            valueView.serialize("v", &oBuilder);
            BSONObjBuilder innerBuilder;
            innerBuilder.append("op", "ci");
            innerBuilder.append("ns", "admin.$cmd");
            innerBuilder.append("container", std::string(ident::kFastCountMetadataStore));
            innerBuilder.append("o", oBuilder.obj());
            innerOps.push_back(innerBuilder.obj());
        } else {
            BSONObjBuilder innerBuilder;
            innerBuilder.append("op", "cd");
            innerBuilder.append("ns", "admin.$cmd");
            innerBuilder.append("container", std::string(ident::kFastCountMetadataStore));
            innerBuilder.append("o", oBuilder.obj());
            innerOps.push_back(innerBuilder.obj());
        }
    }

    const BSONObj tsValue = BSON("valid-as-of" << timestamps.validAsOf);
    const repl::ContainerVal tsValueView(
        std::span<const char>(tsValue.objdata(), tsValue.objsize()));
    BSONObjBuilder tsOBuilder;
    tsOBuilder.append("$v",
                      static_cast<int64_t>(container::UpdateOplogEntryVersion::kFullReplacementV1));
    repl::ContainerKey(1).serialize("k", &tsOBuilder);
    tsValueView.serialize("v", &tsOBuilder);
    BSONObjBuilder cuBuilder;
    cuBuilder.append("op", "cu");
    cuBuilder.append("ns", "admin.$cmd");
    cuBuilder.append("container", std::string(ident::kFastCountMetadataStoreTimestamps));
    cuBuilder.append("o", tsOBuilder.obj());
    innerOps.push_back(cuBuilder.obj());

    return repl::OplogEntry(BSON("ts" << timestamps.ts << "t" << -1 << "v" << 2 << "wall"
                                      << Date_t() << "op" << "c"
                                      << "ns" << "admin.$cmd"
                                      << "o" << BSON("applyOps" << innerOps))
                                .getOwned());
}

repl::OplogEntry makeCheckpointEntry(Timestamp validAsOf,
                                     const std::vector<CheckpointWriteSpec>& writes) {
    return makeCheckpointEntry(CheckpointTimestamps{validAsOf, validAsOf}, writes);
}

void expectValidatorMetrics(otel::metrics::OtelMetricsCapturer& capturer,
                            const ValidatorMetricValues& expected) {
    if (!capturer.canReadMetrics()) {
        return;
    }
    const auto actual = readValidatorMetrics(capturer);
    EXPECT_EQ(actual.recorded, expected.recorded);
    EXPECT_EQ(actual.evicted, expected.evicted);
    EXPECT_EQ(actual.skipped, expected.skipped);
    EXPECT_EQ(actual.succeeded, expected.succeeded);
    EXPECT_EQ(actual.failed, expected.failed);
}

}  // namespace mongo::replicated_fast_count::test_helpers
