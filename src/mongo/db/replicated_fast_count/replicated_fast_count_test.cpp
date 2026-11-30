// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/dbhelpers.h"
#include "mongo/db/op_observer/op_observer_impl.h"
#include "mongo/db/op_observer/op_observer_registry.h"
#include "mongo/db/op_observer/operation_logger_impl.h"
#include "mongo/db/repl/apply_ops.h"
#include "mongo/db/repl/apply_ops_command_info.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_delta_utils.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_enabled.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_init.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_manager.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_test_helpers.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_uncommitted_changes.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/shard_catalog/create_collection.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/kv/kv_engine.h"
#include "mongo/db/storage/record_store.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"

namespace mongo::replicated_fast_count {
namespace {

using test_helpers::checkCommittedSizeCount;
using test_helpers::checkUncommittedSizeCount;
using test_helpers::waitForFlush;

class ReplicatedFastCountTest : public CatalogTestFixture {
public:
    Options makeServiceContextOptions() override {
        return CatalogTestFixture::makeServiceContextOptions().setPersistenceProvider(
            std::make_unique<test_helpers::ReplicatedFastCountTestPersistenceProvider>());
    }

protected:
    void setUp() override {
        CatalogTestFixture::setUp();
        _opCtx = operationContext();

        auto* registry = dynamic_cast<OpObserverRegistry*>(getServiceContext()->getOpObserver());
        ASSERT(registry);
        registry->addObserver(
            std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerImpl>()));

        _fastCountManager = &ReplicatedFastCountManager::get(_opCtx->getServiceContext());

        setUpReplicatedFastCount(_opCtx);

        ASSERT_OK(createCollection(_opCtx, _nss1.dbName(), BSON("create" << _nss1.coll())));
        ASSERT_OK(createCollection(_opCtx, _nss2.dbName(), BSON("create" << _nss2.coll())));
        ASSERT_OK(createCollection(_opCtx, _nss3.dbName(), BSON("create" << _nss3.coll())));
        {
            auto coll1 = acquireCollection(_opCtx,
                                           CollectionAcquisitionRequest::fromOpCtx(
                                               _opCtx, _nss1, AcquisitionPrerequisites::kRead),
                                           LockMode::MODE_IS);
            auto coll2 = acquireCollection(_opCtx,
                                           CollectionAcquisitionRequest::fromOpCtx(
                                               _opCtx, _nss2, AcquisitionPrerequisites::kRead),
                                           LockMode::MODE_IS);
            auto coll3 = acquireCollection(_opCtx,
                                           CollectionAcquisitionRequest::fromOpCtx(
                                               _opCtx, _nss3, AcquisitionPrerequisites::kRead),
                                           LockMode::MODE_IS);
            _uuid1 = coll1.uuid();
            _uuid2 = coll2.uuid();
            _uuid3 = coll3.uuid();
        }
    }

    void tearDown() override {
        shutdownFastCountManager();
        CatalogTestFixture::tearDown();
    }

    /**
     * Shuts down the `ReplicatedFastCountManager`, joining its tailer and flusher threads before
     * the ServiceContext is destroyed.
     */
    void shutdownFastCountManager() {
        if (_fastCountManager != nullptr) {
            _fastCountManager->shutdown(_opCtx);
            _fastCountManager = nullptr;
        }
    }

    /**
     * Requests a flush and blocks until the valid-as-of timestamp advances since this function was
     * called.
     */
    void flush() {
        const auto stores = _fastCountManager->getSizeCountStores_ForTest();
        waitForFlush(_opCtx, *stores.second, [&] { _fastCountManager->flushAsync(); });
    }

    OperationContext* _opCtx;
    ReplicatedFastCountManager* _fastCountManager;

    NamespaceString _nss1 =
        NamespaceString::createNamespaceString_forTest("replicated_fast_count_test", "coll1");
    NamespaceString _nss2 =
        NamespaceString::createNamespaceString_forTest("replicated_fast_count_test", "coll2");
    NamespaceString _nss3 =
        NamespaceString::createNamespaceString_forTest("replicated_fast_count_test", "coll3");

    UUID _uuid1 = UUID::gen();
    UUID _uuid2 = UUID::gen();
    UUID _uuid3 = UUID::gen();

    BSONObj sampleDocForInsert = BSON("_id" << 0 << "x" << 0);
    BSONObj sampleDocForUpdate = BSON("_id" << 0 << "x" << 0 << "y" << 0);
};

const std::function<BSONObj(int)> docGeneratorForInsert = [](int i) {
    return BSON("_id" << i << "x" << i);
};
const std::function<BSONObj(int)> docGeneratorForUpdate = [](int i) {
    return BSON("_id" << i << "x" << i << "y" << i * 2);
};

void checkCollectionSizeCount(OperationContext* opCtx,
                              const CollectionPtr& coll,
                              CollectionSizeCount expected) {
    EXPECT_EQ(coll->dataSize(opCtx), expected.size);
    EXPECT_EQ(coll->numRecords(opCtx), expected.count);
    EXPECT_EQ(coll->latestSizeCount(opCtx), expected);
}

TEST_F(ReplicatedFastCountTest, CollectionSizeCountReadsClampNegativeCommittedValues) {
    auto coll = acquireCollection(
        _opCtx,
        CollectionAcquisitionRequest::fromOpCtx(_opCtx, _nss1, AcquisitionPrerequisites::kWrite),
        MODE_IX);
    const auto& collection = coll.getCollectionPtr();
    auto* recordStore = collection->getRecordStore();

    recordStore->setSizeCount(/*size=*/-60, /*count=*/2);
    checkCollectionSizeCount(_opCtx, collection, {.size = 0, .count = 2});

    recordStore->setSizeCount(/*size=*/60, /*count=*/-1);
    checkCollectionSizeCount(_opCtx, collection, {.size = 60, .count = 0});

    recordStore->adjustSizeCount(/*sizeDelta=*/0, /*countDelta=*/1);
    checkCollectionSizeCount(_opCtx, collection, {.size = 60, .count = 0});
}

TEST_F(ReplicatedFastCountTest, CollectionSizeCountReadsClampAfterUncommittedChanges) {
    auto coll = acquireCollection(
        _opCtx,
        CollectionAcquisitionRequest::fromOpCtx(_opCtx, _nss1, AcquisitionPrerequisites::kWrite),
        MODE_IX);
    const auto& collection = coll.getCollectionPtr();
    auto* recordStore = collection->getRecordStore();
    recordStore->setSizeCount(/*size=*/60, /*count=*/1);

    {
        WriteUnitOfWork wuow(_opCtx);
        UncommittedFastCountChanges::record(
            _opCtx,
            _nss1,
            _uuid1,
            {.delta = {.size = -120, .count = -2}, .recordStore = recordStore});
        checkCollectionSizeCount(_opCtx, collection, {.size = 0, .count = 0});
        checkUncommittedSizeCount(_opCtx, _uuid1, {.size = -120, .count = -2});

        UncommittedFastCountChanges::record(
            _opCtx, _nss1, _uuid1, {.delta = {.size = 90, .count = 3}, .recordStore = recordStore});
        checkCollectionSizeCount(_opCtx, collection, {.size = 30, .count = 2});
        wuow.commit();
    }

    checkCollectionSizeCount(_opCtx, collection, {.size = 30, .count = 2});
}

TEST_F(ReplicatedFastCountTest, CollectionSizeCountReadsPreserveNegativeBalancesAcrossCommit) {
    auto coll = acquireCollection(
        _opCtx,
        CollectionAcquisitionRequest::fromOpCtx(_opCtx, _nss1, AcquisitionPrerequisites::kWrite),
        MODE_IX);
    const auto& collection = coll.getCollectionPtr();
    auto* recordStore = collection->getRecordStore();
    recordStore->setSizeCount(/*size=*/-60, /*count=*/-1);
    checkCollectionSizeCount(_opCtx, collection, {.size = 0, .count = 0});

    {
        WriteUnitOfWork wuow(_opCtx);
        UncommittedFastCountChanges::record(
            _opCtx, _nss1, _uuid1, {.delta = {.size = 60, .count = 1}, .recordStore = recordStore});
        checkCollectionSizeCount(_opCtx, collection, {.size = 60, .count = 1});

        UncommittedFastCountChanges::record(
            _opCtx, _nss1, _uuid1, {.delta = {.size = 60, .count = 1}, .recordStore = recordStore});
        checkCollectionSizeCount(_opCtx, collection, {.size = 120, .count = 2});
        checkUncommittedSizeCount(_opCtx, _uuid1, {.size = 120, .count = 2});
        wuow.commit();
    }

    checkCollectionSizeCount(_opCtx, collection, {.size = 60, .count = 1});
}

TEST_F(ReplicatedFastCountTest, UncommittedChangesResetOnCommit) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);
    const int numDocs = 5;
    test_helpers::insertDocs(_opCtx,
                             _fastCountManager,
                             _nss1,
                             numDocs,
                             /*startingCount=*/0,
                             /*startingSize=*/0,
                             docGeneratorForInsert,
                             sampleDocForInsert);
}

TEST_F(ReplicatedFastCountTest, UncommittedChangesResetOnRollback) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);
    const int numDocs = 5;
    test_helpers::insertDocs(_opCtx,
                             _fastCountManager,
                             _nss1,
                             numDocs,
                             /*startingCount=*/0,
                             /*startingSize=*/0,
                             docGeneratorForInsert,
                             sampleDocForInsert,
                             /*abortWithoutCommit=*/true);
}

TEST_F(ReplicatedFastCountTest, UpdatesAreCorrectlyAccountedFor) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);

    const int numDocs = 10;
    test_helpers::insertDocs(_opCtx,
                             _fastCountManager,
                             _nss1,
                             numDocs,
                             /*startingCount=*/0,
                             /*startingSize=*/0,
                             docGeneratorForInsert,
                             sampleDocForInsert);

    test_helpers::updateDocs(_opCtx,
                             _fastCountManager,
                             _nss1,
                             /*startIdx=*/0,
                             /*endIdx=*/4,
                             /*startingCount=*/numDocs,
                             /*startingSize=*/numDocs * sampleDocForInsert.objsize(),
                             docGeneratorForUpdate,
                             sampleDocForInsert,
                             sampleDocForUpdate);
}

TEST_F(ReplicatedFastCountTest, DeletesAreCorrectlyAccountedFor) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);

    const int numDocs = 10;
    test_helpers::insertDocs(_opCtx,
                             _fastCountManager,
                             _nss1,
                             numDocs,
                             /*startingCount=*/0,
                             /*startingSize=*/0,
                             docGeneratorForInsert,
                             sampleDocForInsert);

    test_helpers::deleteDocsByIDRange(_opCtx,
                                      _fastCountManager,
                                      _nss1,
                                      3,
                                      8,
                                      numDocs,
                                      numDocs * sampleDocForInsert.objsize(),
                                      sampleDocForInsert);
}

TEST_F(ReplicatedFastCountTest, DirtyMetadataWrittenToInternalContainer) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);

    const int numDocsColl1 = 5;
    const int numDocsColl2 = 10;

    test_helpers::insertDocs(_opCtx,
                             _fastCountManager,
                             _nss1,
                             numDocsColl1,
                             /*startingCount=*/0,
                             /*startingSize=*/0,
                             docGeneratorForInsert,
                             sampleDocForInsert);

    test_helpers::insertDocs(_opCtx,
                             _fastCountManager,
                             _nss2,
                             numDocsColl2,
                             /*startingCount=*/0,
                             /*startingSize=*/0,
                             docGeneratorForInsert,
                             sampleDocForInsert);


    // Verify that the committed changes have not been written to the internal fast count container
    // yet.
    test_helpers::checkFastCountMetadataInInternalStore(_opCtx,
                                                        _uuid1,
                                                        /*expectPersisted=*/false,
                                                        /*expectedCount=*/0,
                                                        /*expectedSize=*/0);
    test_helpers::checkFastCountMetadataInInternalStore(_opCtx,
                                                        _uuid2,
                                                        /*expectPersisted=*/false,
                                                        /*expectedCount=*/0,
                                                        /*expectedSize=*/0);

    // Manually trigger an iteration to write dirty metadata to the internal container.
    flush();

    test_helpers::checkFastCountMetadataInInternalStore(_opCtx,
                                                        _uuid1,
                                                        /*expectPersisted=*/true,
                                                        numDocsColl1,
                                                        numDocsColl1 *
                                                            sampleDocForInsert.objsize());
    test_helpers::checkFastCountMetadataInInternalStore(_opCtx,
                                                        _uuid2,
                                                        /*expectPersisted=*/true,
                                                        numDocsColl2,
                                                        numDocsColl2 *
                                                            sampleDocForInsert.objsize());
}

TEST_F(ReplicatedFastCountTest, DirtyMetadataWrittenAsSingleApplyOpsEntry) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);

    const int numDocsColl1 = 5;
    const int numDocsColl2 = 10;

    test_helpers::insertDocs(_opCtx,
                             _fastCountManager,
                             _nss1,
                             numDocsColl1,
                             /*startingCount=*/0,
                             /*startingSize=*/0,
                             docGeneratorForInsert,
                             sampleDocForInsert);

    test_helpers::insertDocs(_opCtx,
                             _fastCountManager,
                             _nss2,
                             numDocsColl2,
                             /*startingCount=*/0,
                             /*startingSize=*/0,
                             docGeneratorForInsert,
                             sampleDocForInsert);

    flush();

    auto applyOpsEntries = test_helpers::getApplyOpsForFastCountStore(_opCtx);

    EXPECT_EQ(applyOpsEntries.size(), 1u);
    auto& applyOpsEntry = applyOpsEntries.front();

    test_helpers::assertFastCountApplyOpsMatches(applyOpsEntry,
                                                 {
                                                     {_uuid1,
                                                      test_helpers::FastCountOpType::kInsert,
                                                      numDocsColl1,
                                                      numDocsColl1 * sampleDocForInsert.objsize()},
                                                     {_uuid2,
                                                      test_helpers::FastCountOpType::kInsert,
                                                      numDocsColl2,
                                                      numDocsColl2 * sampleDocForInsert.objsize()},
                                                 });
}

TEST_F(ReplicatedFastCountTest, UpdatesWrittenToApplyOpsCorrectly) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);

    const int numDocsColl1 = 10;
    const int numDocsColl2 = 20;

    test_helpers::insertDocs(_opCtx,
                             _fastCountManager,
                             _nss1,
                             numDocsColl1,
                             /*startingCount=*/0,
                             /*startingSize=*/0,
                             docGeneratorForInsert,
                             sampleDocForInsert);

    test_helpers::insertDocs(_opCtx,
                             _fastCountManager,
                             _nss2,
                             numDocsColl2,
                             /*startingCount=*/0,
                             /*startingSize=*/0,
                             docGeneratorForInsert,
                             sampleDocForInsert);

    flush();

    // Now, dirty metadata for the same collections, and check that an applyOps entry with the
    // correct update information is generated.

    const int startIdxColl1 = 1;
    const int endIdxColl1 = 7;
    const int totalUpdatesColl1 = endIdxColl1 - startIdxColl1 + 1;

    const int startIdxColl2 = 2;
    const int endIdxColl2 = 8;
    const int totalUpdatesColl2 = endIdxColl2 - startIdxColl2 + 1;

    test_helpers::updateDocs(_opCtx,
                             _fastCountManager,
                             _nss1,
                             startIdxColl1,
                             endIdxColl1,
                             /*startingCount=*/numDocsColl1,
                             /*startingSize=*/numDocsColl1 * sampleDocForInsert.objsize(),
                             docGeneratorForUpdate,
                             sampleDocForInsert,
                             sampleDocForUpdate);

    test_helpers::updateDocs(_opCtx,
                             _fastCountManager,
                             _nss2,
                             startIdxColl2,
                             endIdxColl2,
                             /*startingCount=*/numDocsColl2,
                             /*startingSize=*/numDocsColl2 * sampleDocForInsert.objsize(),
                             docGeneratorForUpdate,
                             sampleDocForInsert,
                             sampleDocForUpdate);

    flush();

    auto applyOpsEntry = test_helpers::getLatestApplyOpsForFastCountStore(_opCtx);

    const int64_t sizeDelta = sampleDocForUpdate.objsize() - sampleDocForInsert.objsize();
    const int64_t newExpectedSizeColl1 =
        (numDocsColl1 * sampleDocForInsert.objsize()) + (sizeDelta * totalUpdatesColl1);
    const int64_t newExpectedSizeColl2 =
        (numDocsColl2 * sampleDocForInsert.objsize()) + (sizeDelta * totalUpdatesColl2);

    test_helpers::assertFastCountApplyOpsMatches(
        applyOpsEntry,
        {
            {_uuid1, test_helpers::FastCountOpType::kUpdate, numDocsColl1, newExpectedSizeColl1},
            {_uuid2, test_helpers::FastCountOpType::kUpdate, numDocsColl2, newExpectedSizeColl2},
        });
}

TEST_F(ReplicatedFastCountTest, MixedUpdatesAndInsertInApplyOps) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);

    const int numDocsColl1 = 25;
    const int numDocsColl2 = 40;

    test_helpers::insertDocs(_opCtx,
                             _fastCountManager,
                             _nss1,
                             numDocsColl1,
                             /*startingCount=*/0,
                             /*startingSize=*/0,
                             docGeneratorForInsert,
                             sampleDocForInsert);

    flush();

    test_helpers::insertDocs(_opCtx,
                             _fastCountManager,
                             _nss2,
                             numDocsColl2,
                             /*startingCount=*/0,
                             /*startingSize=*/0,
                             docGeneratorForInsert,
                             sampleDocForInsert);

    const int startIdxColl = 2;
    const int endIdxColl = 8;
    const int totalUpdatesColl1 = endIdxColl - startIdxColl + 1;

    test_helpers::updateDocs(_opCtx,
                             _fastCountManager,
                             _nss1,
                             startIdxColl,
                             endIdxColl,
                             /*startingCount=*/numDocsColl1,
                             /*startingSize=*/numDocsColl1 * sampleDocForInsert.objsize(),
                             docGeneratorForUpdate,
                             sampleDocForInsert,
                             sampleDocForUpdate);

    ASSERT_OK(storageInterface()->dropCollection(_opCtx, _nss3));

    flush();

    auto applyOpsEntry = test_helpers::getLatestApplyOpsForFastCountStore(_opCtx);

    const int64_t sizeDelta = sampleDocForUpdate.objsize() - sampleDocForInsert.objsize();
    const int64_t newExpectedSizeColl1 =
        (numDocsColl1 * sampleDocForInsert.objsize()) + (sizeDelta * totalUpdatesColl1);

    test_helpers::assertFastCountApplyOpsMatches(
        applyOpsEntry,
        {
            {_uuid1, test_helpers::FastCountOpType::kUpdate, numDocsColl1, newExpectedSizeColl1},
            {_uuid2,
             test_helpers::FastCountOpType::kUpdate,
             numDocsColl2,
             numDocsColl2 * sampleDocForInsert.objsize()},
        });
}

TEST_F(ReplicatedFastCountTest, DropsWrittenToApplyOpsCorrectly) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);

    const int numDocs = 5;

    test_helpers::insertDocs(_opCtx,
                             _fastCountManager,
                             _nss1,
                             numDocs,
                             /*startingCount=*/0,
                             /*startingSize=*/0,
                             docGeneratorForInsert,
                             sampleDocForInsert);

    flush();

    ASSERT_OK(storageInterface()->dropCollection(_opCtx, _nss1));

    // We should detect that we dropped the collection _nss1 and delete the fast count entry for it.
    flush();

    auto applyOpsEntry = test_helpers::getLatestApplyOpsForFastCountStore(_opCtx);

    test_helpers::assertFastCountApplyOpsMatches(
        applyOpsEntry, {{_uuid1, test_helpers::FastCountOpType::kDelete}});
}

TEST_F(ReplicatedFastCountTest, InsertsAndDropToCollectionSameFlush) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);

    const int numDocs = 5;

    test_helpers::insertDocs(_opCtx,
                             _fastCountManager,
                             _nss1,
                             numDocs,
                             /*startingCount=*/0,
                             /*startingSize=*/0,
                             docGeneratorForInsert,
                             sampleDocForInsert);

    flush();

    test_helpers::insertDocs(_opCtx,
                             _fastCountManager,
                             _nss1,
                             numDocs,
                             /*startingCount=*/numDocs,
                             /*startingSize=*/sampleDocForInsert.objsize() * numDocs,
                             docGeneratorForInsert,
                             sampleDocForInsert);

    ASSERT_OK(storageInterface()->dropCollection(_opCtx, _nss1));

    flush();

    auto applyOpsEntry = test_helpers::getLatestApplyOpsForFastCountStore(_opCtx);

    // We should only see the oplog entry removing the fast count entry for the collection we
    // dropped, and not any entries for the inserts we did before dropping the collection.
    test_helpers::assertFastCountApplyOpsMatches(
        applyOpsEntry, {{_uuid1, test_helpers::FastCountOpType::kDelete}});
}

/**
 * Helpers to build applyOps-style CRUD operations.
 */
BSONObj makeApplyOpsInsertOp(const NamespaceString& nss, const UUID& uuid, const BSONObj& doc) {
    return BSON("op" << "i"
                     << "ns" << nss.ns_forTest() << "ui" << uuid << "o" << doc);
}

BSONObj makeApplyOpsUpdateOp(const NamespaceString& nss,
                             const UUID& uuid,
                             int id,
                             const BSONObj& updatedDoc) {
    // Match on _id, and apply a $set to the full updated document.
    return BSON("op" << "u"
                     << "ns" << nss.ns_forTest() << "ui" << uuid << "o2" << BSON("_id" << id) << "o"
                     << BSON("$set" << updatedDoc));
}

BSONObj makeApplyOpsDeleteOp(const NamespaceString& nss, const UUID& uuid, int id) {
    return BSON("op" << "d"
                     << "ns" << nss.ns_forTest() << "ui" << uuid << "o" << BSON("_id" << id));
}

TEST_F(ReplicatedFastCountTest, ApplyOpsInsertsAreCorrectlyAccountedFor) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);

    const int numDocsColl1 = 3;
    const int numDocsColl2 = 4;

    // Build a single applyOps with inserts into both collections.
    BSONArrayBuilder opsBuilder;
    for (int i = 0; i < numDocsColl1; ++i) {
        BSONObj doc = docGeneratorForInsert(i);
        opsBuilder.append(makeApplyOpsInsertOp(_nss1, _uuid1, doc));
    }
    for (int i = 0; i < numDocsColl2; ++i) {
        BSONObj doc = docGeneratorForInsert(i);
        opsBuilder.append(makeApplyOpsInsertOp(_nss2, _uuid2, doc));
    }

    BSONObj cmd = BSON("applyOps" << opsBuilder.arr());

    BSONObjBuilder resultBob;
    // Use kApplyOpsCmd mode to simulate a user-issued applyOps on the primary.
    ASSERT_OK(repl::applyOps(
        _opCtx, _nss1.dbName(), cmd, repl::OplogApplication::Mode::kApplyOpsCmd, &resultBob));

    const int64_t expectedSizeColl1 = numDocsColl1 * sampleDocForInsert.objsize();
    const int64_t expectedSizeColl2 = numDocsColl2 * sampleDocForInsert.objsize();

    checkCommittedSizeCount(_opCtx, _uuid1, {.size = expectedSizeColl1, .count = numDocsColl1});
    checkCommittedSizeCount(_opCtx, _uuid2, {.size = expectedSizeColl2, .count = numDocsColl2});

    checkUncommittedSizeCount(_opCtx, _uuid1, {.size = 0, .count = 0});
    checkUncommittedSizeCount(_opCtx, _uuid2, {.size = 0, .count = 0});
}

TEST_F(ReplicatedFastCountTest, ApplyOpsUpdatesAreCorrectlyAccountedFor) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);

    const int numDocs = 5;

    test_helpers::insertDocs(_opCtx,
                             _fastCountManager,
                             _nss1,
                             /*numDocs=*/numDocs,
                             /*startingCount=*/0,
                             /*startingSize=*/0,
                             docGeneratorForInsert,
                             sampleDocForInsert);

    const int startIdx = 1;
    const int endIdx = 3;
    const int totalUpdates = endIdx - startIdx + 1;

    BSONArrayBuilder opsBuilder;
    for (int i = startIdx; i <= endIdx; ++i) {
        BSONObj updated = docGeneratorForUpdate(i);
        opsBuilder.append(makeApplyOpsUpdateOp(_nss1, _uuid1, i, updated));
    }

    BSONObj cmd = BSON("applyOps" << opsBuilder.arr());
    BSONObjBuilder resultBob;

    ASSERT_OK(repl::applyOps(
        _opCtx, _nss1.dbName(), cmd, repl::OplogApplication::Mode::kApplyOpsCmd, &resultBob));

    const int64_t sizeDelta = sampleDocForUpdate.objsize() - sampleDocForInsert.objsize();
    const int64_t startingSize = numDocs * sampleDocForInsert.objsize();
    const int64_t expectedNewSize = startingSize + (totalUpdates * sizeDelta);


    checkCommittedSizeCount(_opCtx, _uuid1, {.size = expectedNewSize, .count = numDocs});
    checkUncommittedSizeCount(_opCtx, _uuid1, {.size = 0, .count = 0});
}

TEST_F(ReplicatedFastCountTest, ApplyOpsDeletesAreCorrectlyAccountedFor) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);

    const int numDocs = 10;

    test_helpers::insertDocs(_opCtx,
                             _fastCountManager,
                             _nss1,
                             /*numDocs=*/numDocs,
                             /*startingCount=*/0,
                             /*startingSize=*/0,
                             docGeneratorForInsert,
                             sampleDocForInsert);

    const int startIdx = 2;
    const int endIdx = 7;
    const int numDeletes = endIdx - startIdx + 1;

    BSONArrayBuilder opsBuilder;
    for (int i = startIdx; i <= endIdx; ++i) {
        opsBuilder.append(makeApplyOpsDeleteOp(_nss1, _uuid1, i));
    }

    BSONObj cmd = BSON("applyOps" << opsBuilder.arr());
    BSONObjBuilder resultBob;

    ASSERT_OK(repl::applyOps(
        _opCtx, _nss1.dbName(), cmd, repl::OplogApplication::Mode::kApplyOpsCmd, &resultBob));

    const int64_t startingSize = numDocs * sampleDocForInsert.objsize();
    const int64_t deletedSize = numDeletes * sampleDocForInsert.objsize();
    const int64_t expectedCount = numDocs - numDeletes;
    const int64_t expectedSize = startingSize - deletedSize;

    checkCommittedSizeCount(_opCtx, _uuid1, {.size = expectedSize, .count = expectedCount});
    checkUncommittedSizeCount(_opCtx, _uuid1, {.size = 0, .count = 0});
}

enum class CapType { kCount, kSize };

inline std::string capTypeToString(CapType type) {
    return type == CapType::kCount ? "Count" : "Size";
}

// Parameterized over CapType so both cap-by-count and cap-by-size eviction paths are exercised.
class ReplicatedFastCountCappedCollectionTest : public ReplicatedFastCountTest,
                                                public ::testing::WithParamInterface<CapType> {
protected:
    CapType getCapType() const {
        return GetParam();
    }
};

TEST_P(ReplicatedFastCountCappedCollectionTest, CorrectSizeCountAfterCapReached) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);
    const int maxDocs = 5;
    const NamespaceString nssCapped = NamespaceString::createNamespaceString_forTest(
        "replicated_fast_count_test", "cappedWithMaxCount");

    if (getCapType() == CapType::kCount) {
        // The size parameter is not optional when specifying the max count. We intentionally make
        // the size larger here so the count is the limiting bound.
        ASSERT_OK(createCollection(_opCtx,
                                   nssCapped.dbName(),
                                   BSON("create" << nssCapped.coll() << "capped" << true << "size"
                                                 << maxDocs * sampleDocForInsert.objsize() * 5
                                                 << "max" << maxDocs)));
    } else {
        ASSERT_OK(createCollection(_opCtx,
                                   nssCapped.dbName(),
                                   BSON("create" << nssCapped.coll() << "capped" << true << "size"
                                                 << maxDocs * sampleDocForInsert.objsize())));
    }

    auto cappedColl = acquireCollection(_opCtx,
                                        CollectionAcquisitionRequest::fromOpCtx(
                                            _opCtx, nssCapped, AcquisitionPrerequisites::kWrite),
                                        LockMode::MODE_IX);

    for (int i = 0; i < maxDocs + 5; ++i) {
        // Using the query-level InsertCommandRequest path here lets us avoid handling capped
        // collection multi-timestamp constraints manually.
        write_ops::InsertCommandRequest insertCmd(nssCapped);
        insertCmd.setDocuments({docGeneratorForInsert(i)});
        const auto result = write_ops_exec::performInserts(_opCtx, insertCmd);
        ASSERT_EQ(result.results.size(), 1);
        ASSERT_OK(result.results[0].getStatus());

        if (i < maxDocs - 1) {
            const auto [actualSize, actualCount] =
                cappedColl.getCollectionPtr()->latestSizeCount(_opCtx);
            const long long expectedCount = i + 1;
            EXPECT_EQ(actualSize, expectedCount * sampleDocForInsert.objsize());
            EXPECT_EQ(actualCount, expectedCount);
        } else {
            // After the collection cap has been reached, the size and count should stay the same.
            const auto [actualSize, actualCount] =
                cappedColl.getCollectionPtr()->latestSizeCount(_opCtx);
            EXPECT_EQ(actualSize, maxDocs * sampleDocForInsert.objsize());
            EXPECT_EQ(actualCount, maxDocs);
        }
    }
}

INSTANTIATE_TEST_SUITE_P(,
                         ReplicatedFastCountCappedCollectionTest,
                         ::testing::Values(CapType::kCount, CapType::kSize),
                         [](const ::testing::TestParamInfo<CapType>& info) {
                             return capTypeToString(info.param);
                         });

TEST_F(ReplicatedFastCountTest, ReplicatedFastCountDoesNotTrackLocalCollections) {
    const NamespaceString internalNss =
        NamespaceString::createNamespaceString_forTest("local.coll");
    ASSERT_OK(createCollection(_opCtx, internalNss.dbName(), BSON("create" << internalNss.coll())));

    auto internalColl =
        acquireCollection(_opCtx,
                          CollectionAcquisitionRequest::fromOpCtx(
                              _opCtx, internalNss, AcquisitionPrerequisites::kWrite),
                          LockMode::MODE_IX);
    const UUID internalUuid = internalColl.uuid();
    const long long docsToInsertCount = 10;

    WriteUnitOfWork wuow(_opCtx, WriteUnitOfWork::nonAtomicGroup);
    for (size_t i = 0; i < docsToInsertCount; ++i) {
        const BSONObj document = docGeneratorForInsert(i);
        ASSERT_OK(Helpers::insert(_opCtx, internalColl.getCollectionPtr(), document));
    }

    checkCommittedSizeCount(
        operationContext(), internalUuid, CollectionSizeCount{.size = 0, .count = 0});
    checkUncommittedSizeCount(_opCtx, internalUuid, {.size = 0, .count = 0});

    wuow.commit();

    // Replicated fast count store has no record of the writes to `internalColl`.
    checkCommittedSizeCount(
        operationContext(), internalUuid, CollectionSizeCount{.size = 0, .count = 0});
    checkUncommittedSizeCount(_opCtx, internalUuid, {.size = 0, .count = 0});
    EXPECT_EQ(internalColl.getCollectionPtr()->numRecords(_opCtx), 0);
    EXPECT_EQ(internalColl.getCollectionPtr()->dataSize(_opCtx), 0);
}

TEST_F(ReplicatedFastCountTest, ReplicatedFastCountTracksNonLocalInternalCollections) {
    for (const auto& internalDbName : {"config", "admin"}) {
        const NamespaceString internalNss =
            NamespaceString::createNamespaceString_forTest(internalDbName, "coll");
        ASSERT_OK(
            createCollection(_opCtx, internalNss.dbName(), BSON("create" << internalNss.coll())));

        auto internalColl =
            acquireCollection(_opCtx,
                              CollectionAcquisitionRequest::fromOpCtx(
                                  _opCtx, internalNss, AcquisitionPrerequisites::kWrite),
                              LockMode::MODE_IX);
        const UUID internalUuid = internalColl.uuid();
        const long long docsToInsertCount = 10;

        long long expectedSize = 0;
        WriteUnitOfWork wuow(_opCtx, WriteUnitOfWork::nonAtomicGroup);
        for (size_t i = 0; i < docsToInsertCount; ++i) {
            const BSONObj document = docGeneratorForInsert(i);
            ASSERT_OK(Helpers::insert(_opCtx, internalColl.getCollectionPtr(), document));
            expectedSize += document.objsize();
        }

        checkCommittedSizeCount(
            operationContext(), internalUuid, CollectionSizeCount{.size = 0, .count = 0});
        checkUncommittedSizeCount(
            _opCtx, internalUuid, {.size = expectedSize, .count = docsToInsertCount});

        wuow.commit();

        // Replicated fast count store has record of the writes to `internalColl`.
        checkCommittedSizeCount(
            _opCtx, internalUuid, {.size = expectedSize, .count = docsToInsertCount});
        checkUncommittedSizeCount(_opCtx, internalUuid, {.size = 0, .count = 0});
    }
}

/**
 * Minimal fixture for tests that only inspect oplog entries for size metadata fields. Does not
 * require the fast count persistence infrastructure.
 */
class SizeMetadataLoggingTest : public CatalogTestFixture {
public:
    SizeMetadataLoggingTest() = default;

protected:
    void setUp() override {
        CatalogTestFixture::setUp();
        _opCtx = operationContext();

        auto* registry = dynamic_cast<OpObserverRegistry*>(getServiceContext()->getOpObserver());
        ASSERT(registry);
        registry->addObserver(
            std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerImpl>()));

        ASSERT_OK(createCollection(_opCtx, _nss.dbName(), BSON("create" << _nss.coll())));
        auto coll = acquireCollection(
            _opCtx,
            CollectionAcquisitionRequest::fromOpCtx(_opCtx, _nss, AcquisitionPrerequisites::kRead),
            LockMode::MODE_IS);
        _uuid = coll.uuid();
    }

    OperationContext* _opCtx;
    NamespaceString _nss =
        NamespaceString::createNamespaceString_forTest("replicated_fast_count_test", "coll1");
    UUID _uuid = UUID::gen();
};

TEST_F(SizeMetadataLoggingTest, BasicInsertOplogEntry) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);
    auto coll = acquireCollection(
        _opCtx,
        CollectionAcquisitionRequest::fromOpCtx(_opCtx, _nss, AcquisitionPrerequisites::kWrite),
        LockMode::MODE_IX);

    const auto docToInsert = docGeneratorForInsert(0);
    const auto expectedSizeDelta = docToInsert.objsize();

    {
        WriteUnitOfWork wuow{_opCtx};
        ASSERT_OK(Helpers::insert(_opCtx, coll.getCollectionPtr(), docToInsert));
        wuow.commit();
    }

    const auto insertOplogEntry =
        test_helpers::getMostRecentOplogEntry(_opCtx, _nss, repl::OpTypeEnum::kInsert);
    ASSERT_TRUE(insertOplogEntry.has_value());

    // Confirm the generated oplog entry includes replicated size count information.
    test_helpers::assertReplicatedSizeCountMeta(*insertOplogEntry, expectedSizeDelta);
}

TEST_F(SizeMetadataLoggingTest, BasicUpdateOplogEntry) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);
    auto coll = acquireCollection(
        _opCtx,
        CollectionAcquisitionRequest::fromOpCtx(_opCtx, _nss, AcquisitionPrerequisites::kWrite),
        MODE_IX);
    std::string smallNote("hi");
    const auto docInitial = BSON("_id" << 0 << "note" << smallNote);
    {
        WriteUnitOfWork wuow{_opCtx};
        ASSERT_OK(Helpers::insert(_opCtx, coll.getCollectionPtr(), docInitial));
        wuow.commit();
    }

    std::string largerNote("a slightly larger note to increase the size when we update");
    {
        WriteUnitOfWork wuow{_opCtx};
        Helpers::update(_opCtx, coll, BSON("_id" << 0), BSON("$set" << BSON("note" << largerNote)));
        wuow.commit();
    }
    const auto docAfterUpdate = Helpers::findOneForTesting(_opCtx, coll, BSON("_id" << 0));
    const auto expectedSizeDelta = docAfterUpdate.objsize() - docInitial.objsize();

    const auto updateOplogEntry =
        test_helpers::getMostRecentOplogEntry(_opCtx, _nss, repl::OpTypeEnum::kUpdate);
    ASSERT_TRUE(updateOplogEntry.has_value());

    // Confirm the generated oplog entry includes replicated size count information.
    test_helpers::assertReplicatedSizeCountMeta(*updateOplogEntry, expectedSizeDelta);
}

TEST_F(SizeMetadataLoggingTest, BasicUpdateOplogEntryWithNegativeDelta) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);
    auto coll = acquireCollection(
        _opCtx,
        CollectionAcquisitionRequest::fromOpCtx(_opCtx, _nss, AcquisitionPrerequisites::kWrite),
        MODE_IX);
    std::string largeNote(
        "a slightly large note to force the doc to start out as larger before the update");
    const auto docInitial = BSON("_id" << 0 << "note" << largeNote);
    {
        WriteUnitOfWork wuow{_opCtx};
        ASSERT_OK(Helpers::insert(_opCtx, coll.getCollectionPtr(), docInitial));
        wuow.commit();
    }

    std::string smallerNote("hi");
    {
        WriteUnitOfWork wuow{_opCtx};
        Helpers::update(
            _opCtx, coll, BSON("_id" << 0), BSON("$set" << BSON("note" << smallerNote)));
        wuow.commit();
    }
    const auto docAfterUpdate = Helpers::findOneForTesting(_opCtx, coll, BSON("_id" << 0));
    const auto expectedSizeDelta = docAfterUpdate.objsize() - docInitial.objsize();

    const auto updateOplogEntry =
        test_helpers::getMostRecentOplogEntry(_opCtx, _nss, repl::OpTypeEnum::kUpdate);
    ASSERT_TRUE(updateOplogEntry.has_value());
    test_helpers::assertReplicatedSizeCountMeta(*updateOplogEntry, expectedSizeDelta);
}

TEST_F(SizeMetadataLoggingTest, BasicDeleteOplogEntry) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);
    auto coll = acquireCollection(
        _opCtx,
        CollectionAcquisitionRequest::fromOpCtx(_opCtx, _nss, AcquisitionPrerequisites::kWrite),
        MODE_IX);
    const auto doc = BSON("_id" << 0 << "x" << 0);
    {
        WriteUnitOfWork wuow{_opCtx};
        ASSERT_OK(Helpers::insert(_opCtx, coll.getCollectionPtr(), doc));
        wuow.commit();
    }

    const auto rid = Helpers::findOne(_opCtx, coll, BSON("_id" << 0));
    ASSERT_FALSE(rid.isNull());

    {
        WriteUnitOfWork wuow{_opCtx};
        Helpers::deleteByRid(_opCtx, coll, rid);
        wuow.commit();
    }
    const auto expectedSizeDelta = doc.objsize();
    const auto deleteOplogEntry =
        test_helpers::getMostRecentOplogEntry(_opCtx, _nss, repl::OpTypeEnum::kDelete);
    ASSERT_TRUE(deleteOplogEntry.has_value());
    test_helpers::assertReplicatedSizeCountMeta(*deleteOplogEntry, -expectedSizeDelta);
}

TEST_F(SizeMetadataLoggingTest, BasicGroupCommit) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);
    auto coll = acquireCollection(
        _opCtx,
        CollectionAcquisitionRequest::fromOpCtx(_opCtx, _nss, AcquisitionPrerequisites::kWrite),
        MODE_IX);
    const auto doc1 = BSON("_id" << 0 << "x" << 0);
    const auto doc2 = BSON("_id" << 1 << "abcdefg" << 1);
    {
        WriteUnitOfWork wuow{_opCtx, WriteUnitOfWork::nonAtomicGroup};
        ASSERT_OK(Helpers::insert(_opCtx, coll.getCollectionPtr(), doc1));
        ASSERT_OK(Helpers::insert(_opCtx, coll.getCollectionPtr(), doc2));
        wuow.commit();
    }
    std::vector<test_helpers::OpValidationSpec> expectedOps{
        {.uuid = _uuid, .opType = repl::OpTypeEnum::kInsert, .expectedSizeDelta = doc1.objsize()},
        {.uuid = _uuid, .opType = repl::OpTypeEnum::kInsert, .expectedSizeDelta = doc2.objsize()}};

    const auto applyOpsOplogEntry = test_helpers::getLatestApplyOpsForNss(_opCtx, _nss);
    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(
        applyOpsOplogEntry, applyOpsOplogEntry.getEntry().toBSON(), &innerEntries);
    test_helpers::assertOpsMatchSpecs(innerEntries, expectedOps);
}

using ReplicatedFastCountDeathTest = ReplicatedFastCountTest;

// TODO SERVER-120203: Re-enable this test. It doesn't seem like DEATH_TEST_REGEX_P exists, so also
// add a container version of this test.
//  DEATH_TEST_REGEX_F(ReplicatedFastCountDeathTest,
//                     CannotHaveNegativeCommittedSizeOrCount,
//                     R"(Invariant failure.*Expected fast count size and count to be
//                     non-negative)") {
//      boost::container::flat_map<UUID, CollectionSizeCount> changes;
//      changes[UUID::gen()] = CollectionSizeCount{-10, -1};

//     _fastCountManager->commit(changes, boost::none);
// }

}  // namespace

}  // namespace mongo::replicated_fast_count
