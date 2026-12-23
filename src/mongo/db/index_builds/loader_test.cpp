// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/index_builds/loader.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/ordering.h"
#include "mongo/db/client.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/index/index_access_method.h"
#include "mongo/db/index_builds/index_build_test_helpers.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/record_id.h"
#include "mongo/db/record_id_helpers.h"
#include "mongo/db/service_context.h"
#include "mongo/db/service_context_d_test_fixture.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog_entry.h"
#include "mongo/db/shard_role/shard_catalog/index_descriptor.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/sorter/sorter.h"
#include "mongo/db/storage/key_string/key_string.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace mongo::index_builds::loader {
namespace {

key_string::Value makeKey(int64_t id, RecordId recordId) {
    return key_string::HeapBuilder(key_string::Version::kLatestVersion,
                                   BSON("" << id),
                                   Ordering::make(BSONObj()),
                                   recordId)
        .release();
}

key_string::Value makeKey(int64_t id) {
    return makeKey(id, RecordId(id));
}

/**
 * Yields a fixed list of keys, the way the sorter's iterator would.
 */
class FakeIterator : public sorter::IteratorBase<key_string::Value, NullValue> {
public:
    explicit FakeIterator(std::vector<key_string::Value> keys) : _keys(std::move(keys)) {}

    bool more() override {
        return _pos < _keys.size();
    }

    std::pair<key_string::Value, NullValue> next() override {
        return {_keys[_pos++], NullValue{}};
    }

    key_string::Value nextWithDeferredValue() override {
        MONGO_UNREACHABLE;
    }

    NullValue getDeferredValue() override {
        MONGO_UNREACHABLE;
    }

    const key_string::Value& peek() override {
        return _keys[_pos];
    }

private:
    std::vector<key_string::Value> _keys;
    size_t _pos = 0;
};

/**
 *  Returns the serverStatus value at metrics.indexBuilds.bulkLoad.<metric>.
 */
int64_t readBulkLoadMetric(std::string_view metric) {
    BSONObjBuilder bob;
    globalMetricTreeSet()[ClusterRole::None].appendTo(bob);
    return bob.obj()["metrics"]["indexBuilds"]["bulkLoad"][metric].numberLong();
}

class LoaderTest : public ServiceContextMongoDTest {
protected:
    struct Run {
        std::vector<key_string::Value> keys;
        bool dupsAllowed = true;
        int32_t yieldIterations = 0;
        int64_t nKeysLoadedInterval = 1000;
        size_t keyBatchSize = 1000;
        size_t keyBatchBytes = 1 << 20;
        bool hasMultiKeyMetadataKeys = false;

        bool unique = false;
        // Called for a duplicate key when duplicates are not allowed. Unset to have the loader
        // report the duplicate as an error instead.
        std::function<Status(const RecordId&)> onDuplicateRecord;
        std::function<Status(const key_string::View&)> onDuplicateKeyInserted =
            [](const key_string::View&) {
                return Status::OK();
            };

        std::vector<size_t> batchSizes;
        std::vector<int64_t> batchBytes;
        int nKeysLoadedCalls = 0;
        int yieldCalls = 0;
        int duplicateKeyInsertedCalls = 0;
        // The number of entries in the index once the load has finished.
        int64_t indexEntries = 0;

        NamespaceString ns;
        key_string::Value previousKey;
        std::unique_ptr<SortedDataBuilderInterface> builder;
        boost::optional<container_write::NonexistentKeyGuarantee> nonexistentKeyGuarantee;
    };

    Status load(Run& run) {
        auto opCtxRaii = cc().makeOperationContext();
        OperationContext* opCtx = opCtxRaii.get();

        const auto nss = NamespaceString::createNamespaceString_forTest("unittests.loader_test");
        const std::string indexName = "a_1";
        ASSERT_OK(createIndexFromSpec(
            opCtx,
            nss.ns_forTest(),
            BSON("name" << indexName << "key" << BSON("a" << 1) << "unique" << run.unique << "v"
                        << static_cast<int>(IndexDescriptor::IndexVersion::kV2))));

        auto acq = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kWrite),
            LockMode::MODE_X);
        const auto& coll = acq.getCollectionPtr();
        const IndexCatalogEntry* entry = coll->getIndexCatalog()->findIndexByName(opCtx, indexName);
        ASSERT(entry);

        auto& sortedDataInterface =
            *entry->accessMethod()->asSortedData()->getSortedDataInterface();
        IndexState state{
            .ns = run.ns,
            .previousKey = run.previousKey,
            .builder = run.builder,
            .progressMessage = "test progress",
            .indexName = indexName,
            .keysInserted = 0,
            .hasMultiKeyMetadataKeys = run.hasMultiKeyMetadataKeys,
            .keyFormat = KeyFormat::Long,
            .sortedDataInterface = sortedDataInterface,
            .replicateContainerWrites = false,
            .nonexistentKeyGuarantee = run.nonexistentKeyGuarantee,
        };

        Callbacks callbacks{
            .onDuplicateRecord = run.onDuplicateRecord,
            .onDuplicateKeyInserted =
                [&](const CollectionPtr&, const key_string::View& key) {
                    ++run.duplicateKeyInsertedCalls;
                    return run.onDuplicateKeyInserted(key);
                },
            .yieldIterations = run.yieldIterations,
            .yield =
                [&](OperationContext*) {
                    ++run.yieldCalls;
                    return std::pair<const CollectionPtr*, const IndexCatalogEntry*>{&coll, entry};
                },
            .onNKeysLoadedFnInterval = run.nKeysLoadedInterval,
            .onNKeysLoaded = [&] { ++run.nKeysLoadedCalls; },
            .onBatchCommitted =
                [&](int64_t keys, int64_t bytes) {
                    run.batchSizes.push_back(static_cast<size_t>(keys));
                    run.batchBytes.push_back(bytes);
                },
        };

        Timer timer;
        FakeIterator it(run.keys);

        auto& ru = *shard_role_details::getRecoveryUnit(opCtx);
        auto status = loadSortedKeys(opCtx,
                                     ru,
                                     &coll,
                                     entry,
                                     state,
                                     it,
                                     callbacks,
                                     timer,
                                     run.dupsAllowed,
                                     run.keyBatchSize,
                                     run.keyBatchBytes);
        run.indexEntries = sortedDataInterface.numEntries(opCtx, ru);
        return status;
    }

    static std::vector<key_string::Value> makeKeys(int64_t count) {
        std::vector<key_string::Value> keys;
        for (int64_t i = 1; i <= count; ++i) {
            keys.push_back(makeKey(i));
        }
        return keys;
    }
};

TEST_F(LoaderTest, RejectsIntervalBelowOne) {
    Run run;
    run.keys = makeKeys(1);
    run.nKeysLoadedInterval = 0;
    ASSERT_THROWS_CODE(load(run), DBException, ErrorCodes::BadValue);
}

TEST_F(LoaderTest, EmptyInputLoadsNothing) {
    Run run;
    ASSERT_OK(load(run));
    EXPECT_TRUE(run.batchSizes.empty());
    EXPECT_EQ(run.nKeysLoadedCalls, 0);
    EXPECT_EQ(run.indexEntries, 0);
}

TEST_F(LoaderTest, LoadsInBatchesAndFlushesTheRemainder) {
    Run run;
    run.keys = makeKeys(7);
    run.keyBatchSize = 3;
    ASSERT_OK(load(run));
    EXPECT_EQ(run.batchSizes, (std::vector<size_t>{3, 3, 1}));
    EXPECT_EQ(run.indexEntries, 7);
}

TEST_F(LoaderTest, RecordsBulkLoadMetrics) {
    const int64_t keysBefore = readBulkLoadMetric("keysProcessed");
    const int64_t bytesBefore = readBulkLoadMetric("bytesProcessed");

    Run run;
    run.keys = makeKeys(7);
    run.keyBatchSize = 3;
    ASSERT_OK(load(run));

    int64_t expectedBytes = 0;
    for (const auto& key : run.keys) {
        expectedBytes += key.getSize();
    }
    EXPECT_EQ(readBulkLoadMetric("keysProcessed") - keysBefore, 7);
    EXPECT_EQ(readBulkLoadMetric("bytesProcessed") - bytesBefore, expectedBytes);
}

TEST_F(LoaderTest, ByteThresholdEndsABatch) {
    Run run;
    run.keys = makeKeys(4);
    run.keyBatchBytes = 1;  // Any single key exceeds this.
    ASSERT_OK(load(run));
    EXPECT_EQ(run.batchSizes, (std::vector<size_t>{1, 1, 1, 1}));
    for (auto bytes : run.batchBytes) {
        EXPECT_GT(bytes, 0);
    }
}

TEST_F(LoaderTest, YieldsEveryNIterationsAfterFlushingTheBatch) {
    Run run;
    run.keys = makeKeys(5);
    run.yieldIterations = 2;
    ASSERT_OK(load(run));
    // Keys 2 and 4 each flush and yield; key 5 is flushed because the input is exhausted.
    EXPECT_EQ(run.yieldCalls, 2);
    EXPECT_EQ(run.batchSizes, (std::vector<size_t>{2, 2, 1}));
    EXPECT_EQ(run.indexEntries, 5);
}

TEST_F(LoaderTest, NeverYieldsWhenYieldIterationsIsZero) {
    Run run;
    run.keys = makeKeys(5);
    run.yieldIterations = 0;
    ASSERT_OK(load(run));
    EXPECT_EQ(run.yieldCalls, 0);
}

TEST_F(LoaderTest, NotifiesOnceTheLoadedKeyIntervalIsReached) {
    Run run;
    run.keys = makeKeys(6);
    run.keyBatchSize = 2;
    run.nKeysLoadedInterval = 4;
    ASSERT_OK(load(run));
    // Batches of 2 reach the interval of 4 after the second batch only; the counter then resets and
    // the third batch (2 keys) does not reach it again.
    EXPECT_EQ(run.nKeysLoadedCalls, 1);
}

TEST_F(LoaderTest, SkipsDuplicatesWhenTheyAreNotAllowed) {
    Run run;
    run.unique = true;
    run.dupsAllowed = false;
    // Keys 2 and 3 are the same index key with different RecordIds.
    run.keys = {makeKey(1), makeKey(2, RecordId(2)), makeKey(2, RecordId(3)), makeKey(4)};
    std::vector<RecordId> duplicates;
    run.onDuplicateRecord = [&](const RecordId& id) {
        duplicates.push_back(id);
        return Status::OK();
    };
    ASSERT_OK(load(run));
    EXPECT_EQ(run.indexEntries, 3);
    EXPECT_EQ(duplicates, (std::vector<RecordId>{RecordId(3)}));
    EXPECT_EQ(run.duplicateKeyInsertedCalls, 0);
}

TEST_F(LoaderTest, ReportsADuplicateKeyErrorWhenThereIsNoDuplicateRecordHandler) {
    Run run;
    run.unique = true;
    run.dupsAllowed = false;
    run.keys = {makeKey(2, RecordId(2)), makeKey(2, RecordId(3))};
    EXPECT_EQ(load(run).code(), ErrorCodes::DuplicateKey);
}

TEST_F(LoaderTest, ReturnsTheStatusFromTheDuplicateRecordHandler) {
    Run run;
    run.unique = true;
    run.dupsAllowed = false;
    run.keys = {makeKey(2, RecordId(2)), makeKey(2, RecordId(3))};
    run.onDuplicateRecord = [](const RecordId&) {
        return Status(ErrorCodes::InternalError, "repair failed");
    };
    EXPECT_EQ(load(run).code(), ErrorCodes::InternalError);
}

TEST_F(LoaderTest, InsertsDuplicatesAndNotifiesWhenTheyAreAllowed) {
    Run run;
    run.unique = true;
    run.dupsAllowed = true;
    run.keys = {makeKey(1), makeKey(2, RecordId(2)), makeKey(2, RecordId(3))};
    ASSERT_OK(load(run));
    EXPECT_EQ(run.indexEntries, 3);
    EXPECT_EQ(run.duplicateKeyInsertedCalls, 1);
}

TEST_F(LoaderTest, ReturnsTheStatusFromTheDuplicateKeyHandler) {
    Run run;
    run.unique = true;
    run.dupsAllowed = true;
    run.keys = {makeKey(2, RecordId(2)), makeKey(2, RecordId(3)), makeKey(4)};
    run.onDuplicateKeyInserted = [](const key_string::View&) {
        return Status(ErrorCodes::InternalError, "handler failed");
    };
    EXPECT_EQ(load(run).code(), ErrorCodes::InternalError);
    // Key 4 was never reached.
    EXPECT_LT(run.indexEntries, 3);
}

TEST_F(LoaderTest, DoesNotTreatRepeatedKeysInANonUniqueIndexAsDuplicates) {
    Run run;
    run.unique = false;
    run.dupsAllowed = false;
    run.keys = {makeKey(2, RecordId(2)), makeKey(2, RecordId(3))};
    ASSERT_OK(load(run));
    EXPECT_EQ(run.indexEntries, 2);
    EXPECT_EQ(run.duplicateKeyInsertedCalls, 0);
}

TEST_F(LoaderTest, RecordsTheNamespaceAndLastInsertedKeyInTheState) {
    Run run;
    run.keys = makeKeys(3);
    ASSERT_OK(load(run));
    EXPECT_EQ(run.ns, NamespaceString::createNamespaceString_forTest("unittests.loader_test"));
    EXPECT_EQ(run.previousKey.compare(makeKey(3)), 0);
}

TEST_F(LoaderTest, SkipsRepeatedMultikeyMetadataKeys) {
    Run run;
    run.hasMultiKeyMetadataKeys = true;
    const auto metadataId = record_id_helpers::reservedIdFor(
        record_id_helpers::ReservationId::kWildcardMultikeyMetadataId, KeyFormat::Long);
    // Two identical metadata keys, as two documents with the same multikey paths would produce.
    run.keys = {makeKey(1, metadataId), makeKey(1, metadataId), makeKey(2)};
    ASSERT_OK(load(run));
    EXPECT_EQ(run.indexEntries, 2);
}

TEST_F(LoaderTest, RepeatedKeyWithAnOrdinaryRecordIdIsAnInvariantViolation) {
    Run run;
    run.hasMultiKeyMetadataKeys = true;
    // Identical keys that do not carry the reserved metadata RecordId are not legitimate repeats.
    run.keys = {makeKey(1, RecordId(7)), makeKey(1, RecordId(7))};
    ASSERT_TASSERT_CODE(load(run), 11480600);
}

}  // namespace
}  // namespace mongo::index_builds::loader
