// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/db/index_builds/index_builds_coordinator.h"

#include "mongo/base/error_codes.h"
#include "mongo/db/curop.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/index_builds/commit_quorum_options.h"
#include "mongo/db/index_builds/index_builds_common.h"
#include "mongo/db/index_builds/primary_driven/util.h"
#include "mongo/db/index_builds/resumable_index_builds_common.h"
#include "mongo/db/op_observer/op_observer_noop.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/db/shard_role/shard_catalog/collection_catalog.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog.h"
#include "mongo/db/shard_role/shard_catalog/index_descriptor.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/kv/kv_engine.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/stdx/thread.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/future.h"
#include "mongo/util/scopeguard.h"

#include <string_view>
#include <tuple>

namespace mongo {
namespace {

class IndexBuildsCoordinatorTest : public CatalogTestFixture {
public:
    /**
     * Creates collection 'nss' and inserts some documents with duplicate keys. It will possess a
     * default _id index.
     */
    void createCollectionWithDuplicateDocs(OperationContext* opCtx, const NamespaceString& nss);
};

CollectionAcquisition getCollectionExclusive(OperationContext* opCtx, const NamespaceString& nss) {
    return acquireCollection(
        opCtx,
        CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kWrite),
        MODE_X);
}

void IndexBuildsCoordinatorTest::createCollectionWithDuplicateDocs(OperationContext* opCtx,
                                                                   const NamespaceString& nss) {
    // Create collection.
    CollectionOptions options;
    ASSERT_OK(storageInterface()->createCollection(opCtx, nss, options));

    auto collection = getCollectionExclusive(opCtx, nss);
    invariant(collection.exists());

    // Insert some data.
    for (int i = 0; i < 10; i++) {
        WriteUnitOfWork wuow(opCtx);
        ASSERT_OK(
            Helpers::insert(opCtx, collection.getCollectionPtr(), BSON("_id" << i << "a" << 1)));
        wuow.commit();
    }

    EXPECT_EQ(collection.getCollectionPtr()->getIndexCatalog()->numIndexesTotal(), 1);
}

// Helper to refetch the Collection from the catalog in order to see any changes made to it
CollectionPtr coll(OperationContext* opCtx, const NamespaceString& nss) {
    // TODO(SERVER-103400): Investigate usage validity of CollectionPtr::CollectionPtr_UNSAFE
    return CollectionPtr::CollectionPtr_UNSAFE(
        CollectionCatalog::get(opCtx)->lookupCollectionByNamespace(opCtx, nss));
}

TEST_F(IndexBuildsCoordinatorTest, ForegroundUniqueEnforce) {
    auto opCtx = operationContext();
    NamespaceString nss = NamespaceString::createNamespaceString_forTest(
        "IndexBuildsCoordinatorTest.ForegroundUniqueEnforce");
    createCollectionWithDuplicateDocs(opCtx, nss);

    auto collection = getCollectionExclusive(opCtx, nss);
    ASSERT(collection.exists());
    auto indexKey = BSON("a" << 1);
    auto spec = BSON("v" << int(IndexConfig::kLatestIndexVersion) << "key" << indexKey << "name"
                         << (std::string(indexKey.firstElementFieldNameStringData()) + "_1")
                         << "unique" << true);
    auto indexBuildsCoord = IndexBuildsCoordinator::get(opCtx);
    auto indexConstraints = IndexBuildsManager::IndexConstraints::kEnforce;
    auto fromMigrate = false;
    ASSERT_THROWS_CODE(indexBuildsCoord->createIndex(
                           opCtx, collection.uuid(), spec, indexConstraints, fromMigrate),
                       AssertionException,
                       ErrorCodes::DuplicateKey);
    EXPECT_EQ(coll(opCtx, nss)->getIndexCatalog()->numIndexesTotal(), 1);
}

TEST_F(IndexBuildsCoordinatorTest, ForegroundUniqueRelax) {
    auto opCtx = operationContext();
    NamespaceString nss = NamespaceString::createNamespaceString_forTest(
        "IndexBuildsCoordinatorTest.ForegroundUniqueRelax");
    createCollectionWithDuplicateDocs(opCtx, nss);

    auto collection = getCollectionExclusive(opCtx, nss);
    ASSERT(collection.exists());
    auto indexKey = BSON("a" << 1);
    auto spec = BSON("v" << int(IndexConfig::kLatestIndexVersion) << "key" << indexKey << "name"
                         << (std::string(indexKey.firstElementFieldNameStringData()) + "_1")
                         << "unique" << true);
    auto indexBuildsCoord = IndexBuildsCoordinator::get(opCtx);
    auto indexConstraints = IndexBuildsManager::IndexConstraints::kRelax;
    auto fromMigrate = false;
    ASSERT_DOES_NOT_THROW(indexBuildsCoord->createIndex(
        opCtx, collection.uuid(), spec, indexConstraints, fromMigrate));
    EXPECT_EQ(coll(opCtx, nss)->getIndexCatalog()->numIndexesTotal(), 2);
}

TEST_F(IndexBuildsCoordinatorTest, ForegroundIndexAlreadyExists) {
    auto opCtx = operationContext();
    NamespaceString nss = NamespaceString::createNamespaceString_forTest(
        "IndexBuildsCoordinatorTest.ForegroundIndexAlreadyExists");
    createCollectionWithDuplicateDocs(opCtx, nss);

    auto collection = getCollectionExclusive(opCtx, nss);
    ASSERT(collection.exists());
    auto indexKey = BSON("a" << 1);
    auto spec = BSON("v" << int(IndexConfig::kLatestIndexVersion) << "key" << indexKey << "name"
                         << (std::string(indexKey.firstElementFieldNameStringData()) + "_1"));
    auto indexBuildsCoord = IndexBuildsCoordinator::get(opCtx);
    auto indexConstraints = IndexBuildsManager::IndexConstraints::kEnforce;
    auto fromMigrate = false;
    auto uuid = collection.uuid();
    ASSERT_DOES_NOT_THROW(
        indexBuildsCoord->createIndex(opCtx, uuid, spec, indexConstraints, fromMigrate));
    EXPECT_EQ(coll(opCtx, nss)->getIndexCatalog()->numIndexesTotal(), 2);

    // Should silently return if the index already exists.
    ASSERT_DOES_NOT_THROW(
        indexBuildsCoord->createIndex(opCtx, uuid, spec, indexConstraints, fromMigrate));
    EXPECT_EQ(coll(opCtx, nss)->getIndexCatalog()->numIndexesTotal(), 2);
}

TEST_F(IndexBuildsCoordinatorTest, ForegroundIndexOptionsConflictEnforce) {
    auto opCtx = operationContext();
    NamespaceString nss = NamespaceString::createNamespaceString_forTest(
        "IndexBuildsCoordinatorTest.ForegroundIndexOptionsConflictEnforce");
    createCollectionWithDuplicateDocs(opCtx, nss);

    auto collection = getCollectionExclusive(opCtx, nss);
    ASSERT(collection.exists());
    auto indexKey = BSON("a" << 1);
    auto spec1 = BSON("v" << int(IndexConfig::kLatestIndexVersion) << "key" << indexKey << "name"
                          << (std::string(indexKey.firstElementFieldNameStringData()) + "_1"));
    auto spec2 = BSON("v" << int(IndexConfig::kLatestIndexVersion) << "key" << indexKey << "name"
                          << (std::string(indexKey.firstElementFieldNameStringData()) + "_2"));
    auto indexBuildsCoord = IndexBuildsCoordinator::get(opCtx);
    auto indexConstraints = IndexBuildsManager::IndexConstraints::kEnforce;
    auto fromMigrate = false;
    auto uuid = collection.uuid();
    ASSERT_DOES_NOT_THROW(
        indexBuildsCoord->createIndex(opCtx, uuid, spec1, indexConstraints, fromMigrate));
    EXPECT_EQ(coll(opCtx, nss)->getIndexCatalog()->numIndexesTotal(), 2);

    ASSERT_THROWS_CODE(
        indexBuildsCoord->createIndex(opCtx, uuid, spec2, indexConstraints, fromMigrate),
        AssertionException,
        ErrorCodes::IndexOptionsConflict);
    EXPECT_EQ(coll(opCtx, nss)->getIndexCatalog()->numIndexesTotal(), 2);
}

TEST_F(IndexBuildsCoordinatorTest, ForegroundIndexOptionsConflictRelax) {
    auto opCtx = operationContext();
    NamespaceString nss = NamespaceString::createNamespaceString_forTest(
        "IndexBuildsCoordinatorTest.ForegroundIndexOptionsConflictRelax");
    createCollectionWithDuplicateDocs(opCtx, nss);

    auto collection = getCollectionExclusive(opCtx, nss);
    ASSERT(collection.exists());
    auto indexKey = BSON("a" << 1);
    auto spec1 = BSON("v" << int(IndexConfig::kLatestIndexVersion) << "key" << indexKey << "name"
                          << (std::string(indexKey.firstElementFieldNameStringData()) + "_1"));
    auto spec2 = BSON("v" << int(IndexConfig::kLatestIndexVersion) << "key" << indexKey << "name"
                          << (std::string(indexKey.firstElementFieldNameStringData()) + "_2"));
    auto indexBuildsCoord = IndexBuildsCoordinator::get(opCtx);
    auto indexConstraints = IndexBuildsManager::IndexConstraints::kRelax;
    auto fromMigrate = false;
    auto uuid = collection.uuid();
    ASSERT_DOES_NOT_THROW(
        indexBuildsCoord->createIndex(opCtx, uuid, spec1, indexConstraints, fromMigrate));
    EXPECT_EQ(coll(opCtx, nss)->getIndexCatalog()->numIndexesTotal(), 2);

    // Should silently return in relax mode even if there are index option conflicts.
    ASSERT_DOES_NOT_THROW(
        indexBuildsCoord->createIndex(opCtx, uuid, spec2, indexConstraints, fromMigrate));
    EXPECT_EQ(coll(opCtx, nss)->getIndexCatalog()->numIndexesTotal(), 2);
}

TEST_F(IndexBuildsCoordinatorTest, GetNumIndexesTotalReturnsCatalogCount) {
    auto opCtx = operationContext();
    NamespaceString nss = NamespaceString::createNamespaceString_forTest(
        "IndexBuildsCoordinatorTest.GetNumIndexesTotalReturnsCatalogCount");
    createCollectionWithDuplicateDocs(opCtx, nss);

    {
        auto collection = getCollectionExclusive(opCtx, nss);
        EXPECT_EQ(1,
                  IndexBuildsCoordinator::getNumIndexesTotal(opCtx, collection.getCollectionPtr()));
    }

    auto indexBuildsCoord = IndexBuildsCoordinator::get(opCtx);
    auto spec = BSON("v" << int(IndexConfig::kLatestIndexVersion) << "key" << BSON("a" << 1)
                         << "name" << "a_1");
    {
        auto collection = getCollectionExclusive(opCtx, nss);
        ASSERT_DOES_NOT_THROW(indexBuildsCoord->createIndex(
            opCtx, collection.uuid(), spec, IndexBuildsManager::IndexConstraints::kRelax, false));
    }

    {
        auto collection = getCollectionExclusive(opCtx, nss);
        EXPECT_EQ(2,
                  IndexBuildsCoordinator::getNumIndexesTotal(opCtx, collection.getCollectionPtr()));
    }
}

class OpObserverMock : public OpObserverNoop {
public:
    std::vector<std::string> createIndexIdents;
    std::vector<std::string> startIndexBuildIdents;

    void onCreateIndex(OperationContext* opCtx,
                       const NamespaceString& nss,
                       const UUID& uuid,
                       const IndexBuildInfo& indexBuildInfo,
                       bool fromMigrate,
                       bool isViewlessTimeseries) override {
        createIndexIdents.emplace_back(indexBuildInfo.indexIdent);
    }

    void onStartIndexBuild(OperationContext* opCtx,
                           const NamespaceString& nss,
                           const UUID& collUUID,
                           const UUID& indexBuildUUID,
                           const std::vector<IndexBuildInfo>& indexes,
                           bool fromMigrate,
                           bool isViewlessTimeseries) override {
        for (const auto& indexBuildInfo : indexes) {
            startIndexBuildIdents.push_back(indexBuildInfo.indexIdent);
        }
    }

    void onAbortIndexBuild(OperationContext* opCtx,
                           const NamespaceString& nss,
                           const UUID& collUUID,
                           const UUID& indexBuildUUID,
                           const std::vector<IndexBuildInfo>& indexes,
                           const Status& cause,
                           bool fromMigrate,
                           bool isViewlessTimeseries) override {
        abortCauses.push_back(cause);
        // Stands in for the abortIndexBuild oplog entry, which timestamps the abort's commit.
        ASSERT_OK(shard_role_details::getRecoveryUnit(opCtx)->setTimestamp(Timestamp(100, 1)));
    }

    std::vector<Status> abortCauses;

    static OpObserverMock* install(OperationContext* opCtx) {
        auto opObserverRegistry =
            dynamic_cast<OpObserverRegistry*>(opCtx->getServiceContext()->getOpObserver());
        auto mockObserver = std::make_unique<OpObserverMock>();
        auto opObserver = mockObserver.get();
        opObserverRegistry->addObserver(std::move(mockObserver));
        return opObserver;
    }
};

TEST_F(IndexBuildsCoordinatorTest, CreateIndexOnEmptyCollectionReplicatesIdent) {
    auto opObserver = OpObserverMock::install(operationContext());

    const auto nss = NamespaceString::createNamespaceString_forTest(
        "IndexBuildsCoordinatorTest.CreateIndexOnEmptyCollectionReplicatesIdent");
    ASSERT_OK(storageInterface()->createCollection(operationContext(), nss, CollectionOptions()));

    {
        auto collection = getCollectionExclusive(operationContext(), nss);
        WriteUnitOfWork wuow(operationContext());
        CollectionWriter writer{operationContext(), &collection};
        IndexBuildsCoordinator::createIndexesOnEmptyCollection(
            operationContext(),
            writer,
            {BSON("v" << 2 << "key" << BSON("a" << 1) << "name"
                      << "a_1")},
            false);
        wuow.commit();
    }

    // Verify that the op observer was called and that it was given the correct ident
    auto collection = getCollectionExclusive(operationContext(), nss);
    ASSERT_EQ(opObserver->createIndexIdents.size(), 1);
    ASSERT(collection.getCollectionPtr()->getIndexCatalog()->findIndexByIdent(
        operationContext(), opObserver->createIndexIdents[0]));
}

TEST_F(IndexBuildsCoordinatorTest, CreateIndexOnNonEmptyCollectionReplicatesIdent) {
    auto opObserver = OpObserverMock::install(operationContext());

    const auto nss = NamespaceString::createNamespaceString_forTest(
        "IndexBuildsCoordinatorTest.CreateIndexOnEmptyCollectionReplicatesIdent");
    ASSERT_OK(storageInterface()->createCollection(operationContext(), nss, CollectionOptions()));

    {
        auto collection = getCollectionExclusive(operationContext(), nss);
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(Helpers::insert(
            operationContext(), collection.getCollectionPtr(), BSON("_id" << 1 << "a" << 1)));
        wuow.commit();

        auto indexBuildsCoord = IndexBuildsCoordinator::get(operationContext());
        indexBuildsCoord->createIndex(operationContext(),
                                      collection.uuid(),
                                      BSON("v" << 2 << "key" << BSON("a" << 1) << "name"
                                               << "a_1"),
                                      IndexBuildsManager::IndexConstraints::kRelax,
                                      false);
    }

    // Verify that the op observer was called and that it was given the correct ident
    auto collection = getCollectionExclusive(operationContext(), nss);
    ASSERT_EQ(opObserver->createIndexIdents.size(), 1);
    ASSERT(collection.getCollectionPtr()->getIndexCatalog()->findIndexByIdent(
        operationContext(), opObserver->createIndexIdents[0]));
}

TEST_F(IndexBuildsCoordinatorTest, CreateIndexUsesSpecifiedIdent) {
    const auto nss = NamespaceString::createNamespaceString_forTest(
        "IndexBuildsCoordinatorTest.CreateIndexOnNonEmptyCollectionUsesSpecifiedIdent");
    ASSERT_OK(storageInterface()->createCollection(operationContext(), nss, CollectionOptions()));

    {
        auto collection = getCollectionExclusive(operationContext(), nss);
        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(Helpers::insert(
            operationContext(), collection.getCollectionPtr(), BSON("_id" << 1 << "a" << 1)));
        wuow.commit();

        auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
        auto indexBuildsCoord = IndexBuildsCoordinator::get(operationContext());
        auto indexBuildInfo =
            IndexBuildInfo(BSON("v" << 2 << "key" << BSON("a" << 1) << "name" << "a_1"),
                           "index-ident",
                           *storageEngine);
        indexBuildsCoord->createIndex(operationContext(),
                                      collection.uuid(),
                                      indexBuildInfo,
                                      IndexBuildsManager::IndexConstraints::kRelax);
    }

    auto collection = getCollectionExclusive(operationContext(), nss);
    ASSERT(collection.getCollectionPtr()->getIndexCatalog()->findIndexByIdent(operationContext(),
                                                                              "index-ident"));
}

TEST_F(IndexBuildsCoordinatorTest, CreateIndexWithExistingIdentReportsError) {
    const auto nss = NamespaceString::createNamespaceString_forTest(
        "IndexBuildsCoordinatorTest.CreateIndexWithExistingIdentReportsError");
    ASSERT_OK(storageInterface()->createCollection(operationContext(), nss, CollectionOptions()));

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    auto indexBuildsCoord = IndexBuildsCoordinator::get(operationContext());

    {
        auto collection = getCollectionExclusive(operationContext(), nss);
        auto indexBuildInfo =
            IndexBuildInfo(BSON("v" << 2 << "key" << BSON("a" << 1) << "name" << "a_1"),
                           "index-ident",
                           *storageEngine);
        indexBuildsCoord->createIndex(operationContext(),
                                      collection.uuid(),
                                      indexBuildInfo,
                                      IndexBuildsManager::IndexConstraints::kRelax);
    }

    {
        // This succeeds because it's an exact match for the existing index and so is a no-op
        auto collection = getCollectionExclusive(operationContext(), nss);
        auto indexBuildInfo =
            IndexBuildInfo(BSON("v" << 2 << "key" << BSON("a" << 1) << "name" << "a_1"),
                           "index-ident",
                           *storageEngine);
        indexBuildsCoord->createIndex(operationContext(),
                                      collection.uuid(),
                                      indexBuildInfo,
                                      IndexBuildsManager::IndexConstraints::kRelax);
    }

    {
        // This fails because it's a different index with the same ident
        auto collection = getCollectionExclusive(operationContext(), nss);
        auto indexBuildInfo =
            IndexBuildInfo(BSON("v" << 2 << "key" << BSON("b" << 1) << "name" << "b_1"),
                           "index-ident",
                           *storageEngine);
        ASSERT_THROWS_CODE(
            indexBuildsCoord->createIndex(operationContext(),
                                          collection.uuid(),
                                          indexBuildInfo,
                                          IndexBuildsManager::IndexConstraints::kRelax),
            DBException,
            ErrorCodes::ObjectAlreadyExists);
    }
}

TEST_F(IndexBuildsCoordinatorTest, RetryIndexCreation) {
    const auto nss = NamespaceString::createNamespaceString_forTest(
        "IndexBuildsCoordinatorTest.RetryCreationOfIndex");
    ASSERT_OK(storageInterface()->createCollection(operationContext(), nss, CollectionOptions()));

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    {
        auto collection = getCollectionExclusive(operationContext(), nss);
        CollectionWriter writer(operationContext(), &collection);
        WriteUnitOfWork wuow(operationContext());

        std::vector<IndexBuildInfo> indexes;
        indexes.emplace_back(BSON("v" << 2 << "key" << BSON("a" << 1) << "name" << "a_1"),
                             "index-ident",
                             *storageEngine);
        IndexBuildsCoordinator::createIndexesOnEmptyCollection(
            operationContext(), writer, indexes, false);
    }

    // Write wasn't committed so the ident creation should have been rolled back and creating a
    // different index with the same ident should work

    {
        auto collection = getCollectionExclusive(operationContext(), nss);
        CollectionWriter writer(operationContext(), &collection);
        WriteUnitOfWork wuow(operationContext());
        std::vector<IndexBuildInfo> indexes;
        indexes.emplace_back(BSON("v" << 2 << "key" << BSON("b" << 1) << "name" << "b_1"),
                             "index-ident",
                             *storageEngine);
        IndexBuildsCoordinator::createIndexesOnEmptyCollection(
            operationContext(), writer, indexes, false);
        wuow.commit();
    }
}

TEST_F(IndexBuildsCoordinatorTest, StartIndexBuildOnEmptyCollectionReplicatesAsCreateIndex) {
    auto opObserver = OpObserverMock::install(operationContext());

    const auto nss = NamespaceString::createNamespaceString_forTest(
        "IndexBuildsCoordinatorTest.CreateIndexOnEmptyCollectionReplicatesIdent");
    ASSERT_OK(storageInterface()->createCollection(operationContext(), nss, CollectionOptions()));
    auto collectionUUID = getCollectionExclusive(operationContext(), nss).uuid();

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    std::vector<IndexBuildInfo> indexes;
    indexes.emplace_back(
        BSON("v" << 2 << "key" << BSON("a" << 1) << "name" << "a_1"), "index-1", *storageEngine);
    indexes.emplace_back(
        BSON("v" << 2 << "key" << BSON("b" << 1) << "name" << "b_1"), "index-2", *storageEngine);

    {
        auto indexBuildsCoord = IndexBuildsCoordinator::get(operationContext());
        auto status = indexBuildsCoord->startIndexBuild(
            operationContext(), nss.dbName(), collectionUUID, indexes, UUID::gen(), {});
        ASSERT_OK(status);
        status.getValue().wait();
    }

    // Verify that the op observer was called, that it was given the expected idents, and that the
    // specified idents were actually used. Since the collection was empty, onCreateIndex() was
    // called instead of onStartIndexBuild.
    std::vector<std::string> idents;
    for (auto& indexBuildInfo : indexes) {
        idents.push_back(indexBuildInfo.indexIdent);
    }

    auto collection = getCollectionExclusive(operationContext(), nss);
    ASSERT_EQ(opObserver->createIndexIdents, idents);
    ASSERT(collection.getCollectionPtr()->getIndexCatalog()->findIndexByIdent(
        operationContext(), opObserver->createIndexIdents[0]));
    ASSERT(collection.getCollectionPtr()->getIndexCatalog()->findIndexByIdent(
        operationContext(), opObserver->createIndexIdents[1]));
}

TEST_F(IndexBuildsCoordinatorTest, StartIndexBuildOnNonEmptyCollectionReplicatesIdents) {
    auto opObserver = OpObserverMock::install(operationContext());

    const auto nss = NamespaceString::createNamespaceString_forTest(
        "IndexBuildsCoordinatorTest.CreateIndexOnEmptyCollectionReplicatesIdent");
    ASSERT_OK(storageInterface()->createCollection(operationContext(), nss, CollectionOptions()));
    ASSERT_OK(storageInterface()->createCollection(
        operationContext(), NamespaceString::kIndexBuildEntryNamespace, CollectionOptions()));

    auto storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    std::vector<IndexBuildInfo> indexes;
    indexes.emplace_back(
        BSON("v" << 2 << "key" << BSON("a" << 1) << "name" << "a_1"), "index-1", *storageEngine);
    indexes.emplace_back(
        BSON("v" << 2 << "key" << BSON("b" << 1) << "name" << "b_1"), "index-2", *storageEngine);

    auto collUUID = [&] {
        auto collection = getCollectionExclusive(operationContext(), nss);

        WriteUnitOfWork wuow(operationContext());
        ASSERT_OK(Helpers::insert(
            operationContext(), collection.getCollectionPtr(), BSON("_id" << 1 << "a" << 1)));
        wuow.commit();

        return collection.uuid();
    }();

    {
        auto indexBuildsCoord = IndexBuildsCoordinator::get(operationContext());
        auto buildUUID = UUID::gen();
        auto buildFuture = unittest::assertGet(indexBuildsCoord->startIndexBuild(
            operationContext(),
            nss.dbName(),
            collUUID,
            indexes,
            buildUUID,
            IndexBuildsCoordinator::IndexBuildOptions{.commitQuorum = CommitQuorumOptions(1)}));
        ASSERT_OK(indexBuildsCoord->voteCommitIndexBuild(
            operationContext(), buildUUID, HostAndPort("test1", 1234)));
        ASSERT_OK(buildFuture.getNoThrow());
    }

    // Verify that the op observer was called, that it was given the expected idents, and that the
    // specified idents were actually used.
    std::vector<std::string> idents;
    for (auto& indexBuildInfo : indexes) {
        idents.push_back(indexBuildInfo.indexIdent);
    }

    auto collection = getCollectionExclusive(operationContext(), nss);
    ASSERT_EQ(opObserver->startIndexBuildIdents, idents);
    ASSERT(collection.getCollectionPtr()->getIndexCatalog()->findIndexByIdent(
        operationContext(), opObserver->startIndexBuildIdents[0]));
    ASSERT(collection.getCollectionPtr()->getIndexCatalog()->findIndexByIdent(
        operationContext(), opObserver->startIndexBuildIdents[1]));
}

TEST_F(IndexBuildsCoordinatorTest, CommitRemovesBuildFromPrimaryDrivenRegistry) {
    // TODO (SERVER-116165): Remove.
    unittest::ServerParameterGuard ffContainerWrites("featureFlagContainerWrites", true);
    unittest::ServerParameterGuard ffPDIB("featureFlagPrimaryDrivenIndexBuilds", true);

    auto opCtx = operationContext();

    auto ns = NamespaceString::createNamespaceString_forTest(
        "IndexBuildsCoordinatorTest.CommitRemovesBuildFromPrimaryDrivenRegistry");
    ASSERT_OK(storageInterface()->createCollection(opCtx, ns, CollectionOptions{}));
    auto collUUID = [&] {
        auto collection = getCollectionExclusive(opCtx, ns);
        WriteUnitOfWork wuow(opCtx);
        ASSERT_OK(Helpers::insert(opCtx, collection.getCollectionPtr(), BSON("_id" << 1)));
        wuow.commit();
        return collection.uuid();
    }();

    auto indexes = toIndexBuildInfoVec(
        std::vector<BSONObj>{BSON("v" << 2 << "key" << BSON("a" << 1) << "name" << "a_1")},
        *opCtx->getServiceContext()->getStorageEngine(),
        ns.dbName());
    auto buildUUID = UUID::gen();

    auto& registry = index_builds::primary_driven::registry(opCtx->getServiceContext());
    registry.add(buildUUID, ns.dbName(), collUUID, indexes, boost::none);

    auto future = unittest::assertGet(IndexBuildsCoordinator::get(opCtx)->startIndexBuild(
        opCtx,
        ns.dbName(),
        collUUID,
        indexes,
        buildUUID,
        {.indexBuildMethod = IndexBuildMethodEnum::kPrimaryDriven,
         .indexBuildProtocol = IndexBuildProtocol::kPrimaryDriven,
         .commitQuorum = CommitQuorumOptions{CommitQuorumOptions::kPrimarySelfVote}}));
    ASSERT_OK(future.getNoThrow());

    EXPECT_TRUE(registry.all().empty());
}

TEST_F(IndexBuildsCoordinatorTest, RegisteredPrimaryDrivenIndexBuildCountsAsInProgress) {
    auto opCtx = operationContext();
    auto* indexBuildsCoord = IndexBuildsCoordinator::get(opCtx);
    auto& registry = index_builds::primary_driven::registry(opCtx->getServiceContext());

    auto ns = NamespaceString::createNamespaceString_forTest(
        "IndexBuildsCoordinatorTest.registeredPrimaryDrivenBuild");
    auto collectionUUID = UUID::gen();
    auto buildUUID = UUID::gen();

    ASSERT_TRUE(indexBuildsCoord->noIndexBuildInProgress());

    registry.add(
        buildUUID,
        ns.dbName(),
        collectionUUID,
        toIndexBuildInfoVec(std::vector<BSONObj>{BSON("v" << 2 << "key" << BSON("a" << 1) << "name"
                                                          << "a_1")},
                            *opCtx->getServiceContext()->getStorageEngine(),
                            ns.dbName()),
        /*indexBuildIdent=*/boost::none);

    EXPECT_FALSE(indexBuildsCoord->noIndexBuildInProgress());
    EXPECT_TRUE(indexBuildsCoord->inProgForCollection(collectionUUID));
    EXPECT_TRUE(indexBuildsCoord->inProgForDb(ns.dbName()));
    EXPECT_EQ(indexBuildsCoord->numInProgForDb(ns.dbName()), 1);
    ASSERT_THROWS_CODE(indexBuildsCoord->assertNoIndexBuildInProgForCollection(collectionUUID),
                       AssertionException,
                       ErrorCodes::BackgroundOperationInProgressForNamespace);
    ASSERT_THROWS_CODE(indexBuildsCoord->assertNoBgOpInProgForDb(ns.dbName()),
                       AssertionException,
                       ErrorCodes::BackgroundOperationInProgressForDatabase);

    // Every build in the registry is primary-driven, so narrowing by protocol filters it out.
    EXPECT_TRUE(
        indexBuildsCoord->inProgForCollection(collectionUUID, IndexBuildProtocol::kPrimaryDriven));
    EXPECT_FALSE(
        indexBuildsCoord->inProgForCollection(collectionUUID, IndexBuildProtocol::kTwoPhase));
    ASSERT_THROWS_CODE(indexBuildsCoord->assertNoIndexBuildInProgress(),
                       AssertionException,
                       ErrorCodes::BackgroundOperationInProgressForDatabase);
    // Waiting for the protocols this node runs does not wait for a registered build.
    ASSERT_DOES_NOT_THROW(indexBuildsCoord->awaitNoBgOpInProgForDb(
        opCtx, ns.dbName(), {IndexBuildProtocol::kSinglePhase}));

    registry.remove(buildUUID);

    EXPECT_TRUE(indexBuildsCoord->noIndexBuildInProgress());
    EXPECT_FALSE(indexBuildsCoord->inProgForCollection(collectionUUID));
    EXPECT_EQ(indexBuildsCoord->numInProgForDb(ns.dbName()), 0);
    ASSERT_DOES_NOT_THROW(indexBuildsCoord->assertNoIndexBuildInProgForCollection(collectionUUID));
    ASSERT_DOES_NOT_THROW(indexBuildsCoord->assertNoBgOpInProgForDb(ns.dbName()));
}

TEST_F(IndexBuildsCoordinatorTest, RunningPrimaryDrivenIndexBuildIsCountedOnce) {
    // TODO (SERVER-116165): Remove.
    unittest::ServerParameterGuard ffContainerWrites("featureFlagContainerWrites", true);
    unittest::ServerParameterGuard ffPDIB("featureFlagPrimaryDrivenIndexBuilds", true);

    auto opCtx = operationContext();
    auto* indexBuildsCoord = IndexBuildsCoordinator::get(opCtx);
    auto& registry = index_builds::primary_driven::registry(opCtx->getServiceContext());

    auto ns = NamespaceString::createNamespaceString_forTest(
        "IndexBuildsCoordinatorTest.runningPrimaryDrivenBuild");
    createCollectionWithDuplicateDocs(opCtx, ns);
    auto collectionUUID = getCollectionExclusive(opCtx, ns).uuid();

    auto indexes = toIndexBuildInfoVec(
        std::vector<BSONObj>{BSON("v" << 2 << "key" << BSON("a" << 1) << "name" << "a_1")},
        *opCtx->getServiceContext()->getStorageEngine(),
        ns.dbName());
    auto buildUUID = UUID::gen();
    registry.add(buildUUID, ns.dbName(), collectionUUID, indexes, /*indexBuildIdent=*/boost::none);

    // Hold the build in its builder thread so that it stays both registered and running.
    indexBuildsCoord->sleepIndexBuilds_forTestOnly(true);
    auto future = unittest::assertGet(indexBuildsCoord->startIndexBuild(
        opCtx,
        ns.dbName(),
        collectionUUID,
        indexes,
        buildUUID,
        {.indexBuildMethod = IndexBuildMethodEnum::kPrimaryDriven,
         .indexBuildProtocol = IndexBuildProtocol::kPrimaryDriven,
         .commitQuorum = CommitQuorumOptions{CommitQuorumOptions::kPrimarySelfVote}}));

    ASSERT_EQ(registry.all().size(), 1);
    EXPECT_EQ(indexBuildsCoord->numInProgForDb(ns.dbName()), 1);

    indexBuildsCoord->sleepIndexBuilds_forTestOnly(false);
    future.getNoThrow().getStatus().ignore();
}

TEST_F(IndexBuildsCoordinatorTest, AwaitNoIndexBuildInProgressForCollectionWakesOnRegistryChange) {
    static constexpr auto kTimeout = Seconds(10);

    auto opCtx = operationContext();
    auto& registry = index_builds::primary_driven::registry(opCtx->getServiceContext());

    auto ns = NamespaceString::createNamespaceString_forTest(
        "IndexBuildsCoordinatorTest.awaitOnRegistryChange");
    auto collectionUUID = UUID::gen();
    auto buildUUID = UUID::gen();
    registry.add(
        buildUUID,
        ns.dbName(),
        collectionUUID,
        toIndexBuildInfoVec(std::vector<BSONObj>{BSON("v" << 2 << "key" << BSON("a" << 1) << "name"
                                                          << "a_1")},
                            *opCtx->getServiceContext()->getStorageEngine(),
                            ns.dbName()),
        /*indexBuildIdent=*/boost::none);

    auto [finishedPromise, finishedFuture] = makePromiseFuture<void>();
    auto waiterClient = getServiceContext()->getService()->makeClient("indexBuildWaiter");
    auto waiterOpCtx = waiterClient->makeOperationContext();

    stdx::thread waiter([&, promise = std::move(finishedPromise)]() mutable {
        try {
            IndexBuildsCoordinator::get(waiterOpCtx.get())
                ->awaitNoIndexBuildInProgressForCollection(waiterOpCtx.get(), collectionUUID);
        } catch (const DBException&) {
            // Only reached through the interrupt on the way out of a failing assertion below.
            return;
        }
        promise.emplaceValue();
    });

    // Every assertion below throws, and destroying a joinable thread while unwinding terminates the
    // test process instead of reporting the failure. Interrupting a waiter that has already
    // returned does nothing.
    ScopeGuard interruptAndJoinWaiter{[&] {
        {
            std::lock_guard<Client> lk(*waiterOpCtx->getClient());
            waiterOpCtx->markKilled(ErrorCodes::Interrupted);
        }
        waiter.join();
    }};

    // The waiter must not return while the build is still registered.
    auto deadline = Date_t::now() + kTimeout;
    while (!waiterOpCtx->isWaitingForConditionOrInterrupt() && Date_t::now() < deadline) {
        sleepFor(Milliseconds(10));
    }
    ASSERT_TRUE(waiterOpCtx->isWaitingForConditionOrInterrupt())
        << "the waiter did not block while an index build was registered";

    registry.remove(buildUUID);

    auto wakeDeadline = Date_t::now() + kTimeout;
    while (!finishedFuture.isReady() && Date_t::now() < wakeDeadline) {
        sleepFor(Milliseconds(10));
    }
    ASSERT_TRUE(finishedFuture.isReady()) << "removing the registry entry did not wake the waiter";
}

TEST_F(IndexBuildsCoordinatorTest, AbortRemovesBuildFromPrimaryDrivenRegistry) {
    // TODO (SERVER-116165): Remove.
    unittest::ServerParameterGuard ffContainerWrites("featureFlagContainerWrites", true);
    unittest::ServerParameterGuard ffPDIB("featureFlagPrimaryDrivenIndexBuilds", true);

    auto opCtx = operationContext();

    auto ns = NamespaceString::createNamespaceString_forTest(
        "IndexBuildsCoordinatorTest.AbortRemovesBuildFromPrimaryDrivenRegistry");
    createCollectionWithDuplicateDocs(opCtx, ns);
    auto collUUID = getCollectionExclusive(opCtx, ns).uuid();

    auto indexes =
        toIndexBuildInfoVec(std::vector<BSONObj>{BSON("v" << 2 << "key" << BSON("a" << 1) << "name"
                                                          << "a_1" << "unique" << true)},
                            *opCtx->getServiceContext()->getStorageEngine(),
                            ns.dbName());
    auto buildUUID = UUID::gen();

    auto& registry = index_builds::primary_driven::registry(opCtx->getServiceContext());
    registry.add(buildUUID, ns.dbName(), collUUID, indexes, boost::none);

    auto future = unittest::assertGet(IndexBuildsCoordinator::get(opCtx)->startIndexBuild(
        opCtx,
        ns.dbName(),
        collUUID,
        indexes,
        buildUUID,
        {.indexBuildMethod = IndexBuildMethodEnum::kPrimaryDriven,
         .indexBuildProtocol = IndexBuildProtocol::kPrimaryDriven,
         .commitQuorum = CommitQuorumOptions{CommitQuorumOptions::kPrimarySelfVote}}));
    ASSERT_EQ(future.getNoThrow().getStatus(), ErrorCodes::DuplicateKey);

    EXPECT_TRUE(registry.all().empty());
}

// Persists a minimal kPrimaryDriven ResumeIndexInfo for `buildUUID` at the supplied phase,
// wired to the side-writes/skipped/sorter idents that `index_builds::primary_driven::start`
// already created via `indexes`. Lets resume-on-step-up tests stage the same setup without
// duplicating the IndexStateInfo wiring.
void persistPrimaryDrivenResumeState(OperationContext* opCtx,
                                     const std::vector<IndexBuildInfo>& indexes,
                                     const UUID& buildUUID,
                                     const UUID& collectionUUID,
                                     const std::string& resumeStateIdent,
                                     IndexBuildPhaseEnum phase,
                                     boost::optional<int> resumesWithoutProgress = boost::none) {
    auto resumeIndexInfo =
        index_builds::synthesizeResumeIndexInfo(buildUUID, phase, collectionUUID, indexes);

    IndexBuildMetadata metadata;
    metadata.setBuildUUID(resumeIndexInfo.getBuildUUID());
    metadata.setPhase(resumeIndexInfo.getPhase());
    metadata.setCollectionUUID(resumeIndexInfo.getCollectionUUID());
    metadata.setResumesWithoutProgress(resumesWithoutProgress);
    auto metadataObj = metadata.toBSON();

    auto storageEngine = opCtx->getServiceContext()->getStorageEngine();
    WriteUnitOfWork wuow(opCtx);
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx);
    auto rs =
        storageEngine->getEngine()->getInternalRecordStore(ru, resumeStateIdent, KeyFormat::Long);
    ASSERT_OK(rs->insertRecord(
        opCtx, ru, RecordId(1), metadataObj.objdata(), metadataObj.objsize(), Timestamp()));
    auto& indexStates = resumeIndexInfo.getIndexes();
    for (size_t i = 0; i < indexStates.size(); ++i) {
        auto idxObj = indexStates[i].toBSON();
        ASSERT_OK(rs->insertRecord(opCtx,
                                   ru,
                                   RecordId(static_cast<int64_t>(i) + 2),
                                   idxObj.objdata(),
                                   idxObj.objsize(),
                                   Timestamp()));
    }
    wuow.commit();
}

// Stages a two-index kPrimaryDriven build, persists resume state at `phase`, drives a
// step-up, and asserts the build resumed.
void runResumePrimaryDrivenOnStepUpTest(OperationContext* opCtx,
                                        repl::StorageInterface* storageInterface,
                                        std::string_view testName,
                                        std::tuple<IndexBuildPhaseEnum, bool> param) {
    auto [phase, hasPersistedResumeState] = param;
    // TODO (SERVER-116165): Remove.
    unittest::ServerParameterGuard ffContainerWrites("featureFlagContainerWrites", true);
    unittest::ServerParameterGuard ffPDIB("featureFlagPrimaryDrivenIndexBuilds", true);
    // TODO(SERVER-124910): Remove.
    unittest::ServerParameterGuard ffPDIBResume("featureFlagResumablePrimaryDrivenIndexBuilds",
                                                true);

    auto opObserver = OpObserverMock::install(opCtx);
    auto* indexBuildsCoord = IndexBuildsCoordinator::get(opCtx);

    const auto nss = NamespaceString::createNamespaceString_forTest(
        std::string{"IndexBuildsCoordinatorTest."} + std::string{testName});
    ASSERT_OK(storageInterface->createCollection(opCtx, nss, CollectionOptions()));

    // Avoid the empty collection index build optimization.
    auto collectionUUID = [&] {
        auto collection = getCollectionExclusive(opCtx, nss);
        WriteUnitOfWork wuow(opCtx);
        ASSERT_OK(Helpers::insert(opCtx, collection.getCollectionPtr(), BSON("_id" << 1)));
        wuow.commit();
        return collection.uuid();
    }();

    auto storageEngine = opCtx->getServiceContext()->getStorageEngine();
    std::vector<IndexBuildInfo> indexes;
    indexes.emplace_back(
        BSON("v" << 2 << "key" << BSON("a" << 1) << "name" << "a_1"), "index-1", *storageEngine);
    indexes.emplace_back(
        BSON("v" << 2 << "key" << BSON("b" << 1) << "name" << "b_1"), "index-2", *storageEngine);

    auto buildUUID = UUID::gen();
    auto resumeStateIdent = ident::generateNewIndexBuildIdent(buildUUID);

    ASSERT_OK(index_builds::primary_driven::start(
        opCtx, nss.dbName(), collectionUUID, buildUUID, indexes, resumeStateIdent));

    if (!hasPersistedResumeState) {
        WriteUnitOfWork wuow(opCtx);
        opCtx->getServiceContext()->getStorageEngine()->makeInternalRecordStore(
            opCtx, resumeStateIdent, KeyFormat::Long);
        wuow.commit();
    } else {
        persistPrimaryDrivenResumeState(
            opCtx, indexes, buildUUID, collectionUUID, resumeStateIdent, phase);
    }

    indexBuildsCoord->onStepUp(opCtx, /*plannedHandoff=*/false);
    indexBuildsCoord->awaitStepUpThread_forTestOnly();
    indexBuildsCoord->awaitNoIndexBuildInProgressForCollection(opCtx, collectionUUID);

    // The resume-state temp table must be dropped on commit. If options.isResumable was not set,
    // MultiIndexBlock::commit() skips the drop and the ident lingers.
    ASSERT_OK(storageEngine->immediatelyCompletePendingDrop(opCtx, resumeStateIdent));
    {
        auto& resumeRu = *shard_role_details::getRecoveryUnit(opCtx);
        EXPECT_FALSE(storageEngine->getEngine()->hasIdent(resumeRu, resumeStateIdent));
    }

    std::vector<std::string> idents;
    for (auto& indexBuildInfo : indexes) {
        idents.push_back(indexBuildInfo.indexIdent);
    }

    auto collection = getCollectionExclusive(opCtx, nss);
    ASSERT_EQ(opObserver->startIndexBuildIdents, idents);
    ASSERT(collection.getCollectionPtr()->getIndexCatalog()->findIndexByIdent(
        opCtx, opObserver->startIndexBuildIdents[0]));
    ASSERT(collection.getCollectionPtr()->getIndexCatalog()->findIndexByIdent(
        opCtx, opObserver->startIndexBuildIdents[1]));

    // Any phase before load includes a collection scan, which indexes the one document in the
    // collection as {a: null} → 1 key. Drain skips straight to draining side-writes → 0 keys.
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx);
    const auto* indexEntry =
        collection.getCollectionPtr()->getIndexCatalog()->findIndexByName(opCtx, "a_1");
    ASSERT(indexEntry);
    auto expectedKeys = [phase] {
        switch (phase) {
            case IndexBuildPhaseEnum::kInitialized:
            case IndexBuildPhaseEnum::kCollectionScan:
                return 1;
            case IndexBuildPhaseEnum::kBulkLoad:
            case IndexBuildPhaseEnum::kDrainWrites:
                return 0;
        }
        MONGO_UNREACHABLE;
    }();
    EXPECT_EQ(expectedKeys, indexEntry->accessMethod()->numKeys(opCtx, ru));
}

class IndexBuildsCoordinatorResumeOnStepUpTest
    : public IndexBuildsCoordinatorTest,
      public testing::WithParamInterface<std::tuple<IndexBuildPhaseEnum, bool>> {};

TEST_P(IndexBuildsCoordinatorResumeOnStepUpTest, StepUpResumesPrimaryDriven) {
    runResumePrimaryDrivenOnStepUpTest(
        operationContext(),
        storageInterface(),
        ::testing::UnitTest::GetInstance()->current_test_info()->name(),
        GetParam());
}

TEST_F(IndexBuildsCoordinatorTest, StepUpSkipsPrimaryDrivenIndexBuildWhoseCollectionWasDropped) {
    unittest::ServerParameterGuard ffContainerWrites("featureFlagContainerWrites", true);
    unittest::ServerParameterGuard ffPDIB("featureFlagPrimaryDrivenIndexBuilds", true);

    auto opCtx = operationContext();
    auto& indexBuildsCoord = *IndexBuildsCoordinator::get(opCtx);
    auto& registry = index_builds::primary_driven::registry(opCtx->getServiceContext());

    // Two registry entries for collections that no longer exist.
    auto dbName =
        NamespaceString::createNamespaceString_forTest("IndexBuildsCoordinatorTest.test").dbName();
    for (int i = 0; i < 2; ++i) {
        registry.add(UUID::gen(),
                     dbName,
                     /*collectionUUID=*/UUID::gen(),
                     toIndexBuildInfoVec(
                         std::vector<BSONObj>{BSON("v" << 2 << "key" << BSON("a" << 1) << "name"
                                                       << "a_1")},
                         *opCtx->getServiceContext()->getStorageEngine(),
                         dbName),
                     /*indexBuildIdent=*/boost::none);
    }
    ASSERT_EQ(registry.all().size(), 2);

    indexBuildsCoord.onStepUp(opCtx, /*plannedHandoff=*/false);
    indexBuildsCoord.awaitStepUpThread_forTestOnly();

    EXPECT_TRUE(registry.all().empty());
}

struct StagedPrimaryDrivenBuild {
    NamespaceString nss;
    UUID collectionUUID;
    std::string resumeStateIdent;
};

// Stages a two-index kPrimaryDriven build whose resume state is at `phase` and carries the given
// resume count.
StagedPrimaryDrivenBuild stagePrimaryDrivenBuildWithResumesWithoutProgress(
    OperationContext* opCtx,
    repl::StorageInterface* storageInterface,
    std::string_view testName,
    IndexBuildPhaseEnum phase,
    boost::optional<int> resumesWithoutProgress) {
    const auto nss = NamespaceString::createNamespaceString_forTest(
        std::string{"IndexBuildsCoordinatorTest."} + std::string{testName});
    ASSERT_OK(storageInterface->createCollection(opCtx, nss, CollectionOptions()));

    // Avoid the empty collection index build optimization.
    auto collectionUUID = [&] {
        auto collection = getCollectionExclusive(opCtx, nss);
        WriteUnitOfWork wuow(opCtx);
        ASSERT_OK(Helpers::insert(opCtx, collection.getCollectionPtr(), BSON("_id" << 1)));
        wuow.commit();
        return collection.uuid();
    }();

    auto storageEngine = opCtx->getServiceContext()->getStorageEngine();
    std::vector<IndexBuildInfo> indexes;
    indexes.emplace_back(
        BSON("v" << 2 << "key" << BSON("a" << 1) << "name" << "a_1"), "index-1", *storageEngine);
    indexes.emplace_back(
        BSON("v" << 2 << "key" << BSON("b" << 1) << "name" << "b_1"), "index-2", *storageEngine);

    auto buildUUID = UUID::gen();
    auto resumeStateIdent = ident::generateNewIndexBuildIdent(buildUUID);
    ASSERT_OK(index_builds::primary_driven::start(
        opCtx, nss.dbName(), collectionUUID, buildUUID, indexes, resumeStateIdent));
    persistPrimaryDrivenResumeState(
        opCtx, indexes, buildUUID, collectionUUID, resumeStateIdent, phase, resumesWithoutProgress);
    return {nss, collectionUUID, resumeStateIdent};
}

class IndexBuildsCoordinatorResumeLimitTest : public IndexBuildsCoordinatorTest {
protected:
    std::string testName() const {
        return ::testing::UnitTest::GetInstance()->current_test_info()->name();
    }

    bool indexIsReady(const NamespaceString& nss) {
        auto collection = getCollectionExclusive(operationContext(), nss);
        return collection.getCollectionPtr()->getIndexCatalog()->findIndexByName(operationContext(),
                                                                                 "a_1") != nullptr;
    }

    bool indexExists(const NamespaceString& nss) {
        auto collection = getCollectionExclusive(operationContext(), nss);
        return collection.getCollectionPtr()->getIndexCatalog()->findIndexByName(
                   operationContext(), "a_1", IndexCatalog::InclusionPolicy::kUnfinished) !=
            nullptr;
    }

    boost::optional<int> readResumeCount(const std::string& ident) {
        auto opCtx = operationContext();
        shard_role_details::getRecoveryUnit(opCtx)->abandonSnapshot();
        auto info = index_builds::readAndParseResumeIndexInfo(
            opCtx->getServiceContext()->getStorageEngine(), opCtx, ident);
        ASSERT_TRUE(info);
        return info->getResumesWithoutProgress();
    }

    // TODO (SERVER-116165): Remove.
    unittest::ServerParameterGuard _ffContainerWrites{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard _ffPDIB{"featureFlagPrimaryDrivenIndexBuilds", true};
    // TODO(SERVER-124910): Remove.
    unittest::ServerParameterGuard _ffPDIBResume{"featureFlagResumablePrimaryDrivenIndexBuilds",
                                                 true};
    unittest::ServerParameterGuard _limit{"maxIndexBuildAttemptsAfterUncleanShutdown", 2};
};

TEST_F(IndexBuildsCoordinatorResumeLimitTest, StepUpAbortsBuildPastResumeLimit) {
    // The count is already at the limit, so another unplanned resume exceeds it.
    auto opCtx = operationContext();
    auto opObserver = OpObserverMock::install(opCtx);
    auto staged = stagePrimaryDrivenBuildWithResumesWithoutProgress(
        opCtx, storageInterface(), testName(), IndexBuildPhaseEnum::kCollectionScan, 2);

    auto* indexBuildsCoord = IndexBuildsCoordinator::get(opCtx);
    indexBuildsCoord->onStepUp(opCtx, /*plannedHandoff=*/false);
    indexBuildsCoord->awaitStepUpThread_forTestOnly();

    EXPECT_TRUE(index_builds::primary_driven::registry(opCtx->getServiceContext()).all().empty());
    ASSERT_EQ(opObserver->abortCauses.size(), 1U);
    EXPECT_EQ(opObserver->abortCauses[0], ErrorCodes::IndexBuildAborted);
    EXPECT_FALSE(indexExists(staged.nss));
}

TEST_F(IndexBuildsCoordinatorResumeLimitTest, StepUpKeepsCountOnPlannedHandoff) {
    // A planned handoff with the count at the limit doesn't add to it, so the build resumes.
    auto opCtx = operationContext();
    auto opObserver = OpObserverMock::install(opCtx);
    auto staged = stagePrimaryDrivenBuildWithResumesWithoutProgress(
        opCtx, storageInterface(), testName(), IndexBuildPhaseEnum::kCollectionScan, 2);

    auto* indexBuildsCoord = IndexBuildsCoordinator::get(opCtx);
    {
        FailPointEnableBlock beforeProgress("hangAfterInitializingIndexBuild");
        indexBuildsCoord->onStepUp(opCtx, /*plannedHandoff=*/true);
        indexBuildsCoord->awaitStepUpThread_forTestOnly();
        beforeProgress->waitForTimesEntered(beforeProgress.initialTimesEntered() + 1);
        EXPECT_EQ(2, readResumeCount(staged.resumeStateIdent));
    }
    indexBuildsCoord->awaitNoIndexBuildInProgressForCollection(opCtx, staged.collectionUUID);

    EXPECT_TRUE(opObserver->abortCauses.empty());
    EXPECT_TRUE(indexIsReady(staged.nss));
}

INSTANTIATE_TEST_SUITE_P(
    Phases,
    IndexBuildsCoordinatorResumeOnStepUpTest,
    testing::Values(std::tuple{IndexBuildPhaseEnum::kInitialized, false},
                    std::tuple{IndexBuildPhaseEnum::kInitialized, true},
                    std::tuple{IndexBuildPhaseEnum::kCollectionScan, true},
                    std::tuple{IndexBuildPhaseEnum::kBulkLoad, true},
                    std::tuple{IndexBuildPhaseEnum::kDrainWrites, true}),
    [](const testing::TestParamInfo<std::tuple<IndexBuildPhaseEnum, bool>>& info) {
        auto phase = std::get<0>(info.param);
        auto hasPersistedResumeState = std::get<1>(info.param);
        switch (phase) {
            case IndexBuildPhaseEnum::kInitialized:
                return hasPersistedResumeState ? "Initialized" : "MissingResumeState";
            case IndexBuildPhaseEnum::kCollectionScan:
                return "CollectionScan";
            case IndexBuildPhaseEnum::kBulkLoad:
                return "Load";
            case IndexBuildPhaseEnum::kDrainWrites:
                return "DrainWrites";
        }
        MONGO_UNREACHABLE;
    });

class UnresumedPrimaryDrivenAbortTest : public IndexBuildsCoordinatorTest {
protected:
    void setUp() override {
        IndexBuildsCoordinatorTest::setUp();
        _collectionUUID = createCollection(_nss);
    }

    UUID createCollection(const NamespaceString& nss) {
        ASSERT_OK(storageInterface()->createCollection(operationContext(), nss, {}));
        return getCollectionExclusive(operationContext(), nss).uuid();
    }

    std::vector<IndexBuildInfo> makeIndexes(const std::vector<std::string>& indexedFields,
                                            const DatabaseName& dbName) {
        std::vector<BSONObj> specs;
        for (const auto& field : indexedFields) {
            specs.push_back(
                BSON("v" << 2 << "key" << BSON(field << 1) << "name" << (field + "_1")));
        }
        return toIndexBuildInfoVec(
            specs, *operationContext()->getServiceContext()->getStorageEngine(), dbName);
    }

    /**
     * Registers a primary-driven index build without handing it to the coordinator, so that it has
     * durable state but no builder thread.
     */
    UUID startUnresumedBuild(const NamespaceString& nss,
                             const UUID& collectionUUID,
                             const std::vector<std::string>& indexedFields = {"a"},
                             boost::optional<std::string> indexBuildIdent = boost::none) {
        auto buildUUID = UUID::gen();
        ASSERT_OK(index_builds::primary_driven::start(operationContext(),
                                                      nss.dbName(),
                                                      collectionUUID,
                                                      buildUUID,
                                                      makeIndexes(indexedFields, nss.dbName()),
                                                      std::move(indexBuildIdent)));
        ASSERT_TRUE(registry().contains(buildUUID));
        return buildUUID;
    }

    UUID startUnresumedBuild(const std::vector<std::string>& indexedFields = {"a"},
                             boost::optional<std::string> indexBuildIdent = boost::none) {
        return startUnresumedBuild(
            _nss, _collectionUUID, indexedFields, std::move(indexBuildIdent));
    }

    /**
     * Starts a primary-driven index build and hands it to the coordinator. Returns the future for
     * the build's completion and the build's UUID.
     */
    std::pair<SharedSemiFuture<ReplIndexBuildState::IndexCatalogStats>, UUID> startRunningBuild(
        const std::vector<std::string>& indexedFields = {"a"}) {
        auto opCtx = operationContext();
        {
            auto collection = getCollectionExclusive(opCtx, _nss);
            WriteUnitOfWork wuow(opCtx);
            ASSERT_OK(Helpers::insert(opCtx, collection.getCollectionPtr(), BSON("_id" << 1)));
            wuow.commit();
        }

        auto indexes = makeIndexes(indexedFields, _nss.dbName());
        auto buildUUID = UUID::gen();
        registry().add(buildUUID, _nss.dbName(), _collectionUUID, indexes, boost::none);
        auto future = unittest::assertGet(IndexBuildsCoordinator::get(opCtx)->startIndexBuild(
            opCtx,
            _nss.dbName(),
            _collectionUUID,
            indexes,
            buildUUID,
            {.indexBuildMethod = IndexBuildMethodEnum::kPrimaryDriven,
             .indexBuildProtocol = IndexBuildProtocol::kPrimaryDriven,
             .commitQuorum = CommitQuorumOptions{CommitQuorumOptions::kPrimarySelfVote}}));
        return {std::move(future), buildUUID};
    }

    index_builds::primary_driven::Registry& registry() {
        return index_builds::primary_driven::registry(getServiceContext());
    }

    int numIndexesInProgress(const NamespaceString& nss) {
        return CollectionCatalog::get(operationContext())
            ->establishConsistentCollection(operationContext(), nss, boost::none)
            ->getIndexCatalog()
            ->numIndexesInProgress();
    }

    int numIndexesInProgress() {
        return numIndexesInProgress(_nss);
    }

    int numIndexesTotal(const NamespaceString& nss) {
        return CollectionCatalog::get(operationContext())
            ->establishConsistentCollection(operationContext(), nss, boost::none)
            ->getIndexCatalog()
            ->numIndexesTotal();
    }

    /**
     * Prepares this operation for aborting an index build, which the replication machinery does
     * outside of tests: the abort takes the collection X lock, which requires that no snapshot is
     * open -- reading the catalog above opens one -- and writes in a timestamped write unit of
     * work.
     */
    void abandonSnapshot() {
        shard_role_details::getRecoveryUnit(operationContext())->abandonSnapshot();
    }

    auto prepareToAbort() {
        auto& ru = *shard_role_details::getRecoveryUnit(operationContext());
        ru.abandonSnapshot();
        ru.setCommitTimestamp(Timestamp(100, 1));
        return ScopeGuard([&ru] { ru.clearCommitTimestamp(); });
    }

    IndexBuildsCoordinator* coordinator() {
        return IndexBuildsCoordinator::get(operationContext());
    }

    NamespaceString _nss = NamespaceString::createNamespaceString_forTest(
        "UnresumedPrimaryDrivenAbortTest.collection");
    UUID _collectionUUID = UUID::gen();
};

TEST_F(UnresumedPrimaryDrivenAbortTest, AbortCollectionIndexBuilds) {
    unittest::ServerParameterGuard ffContainerWrites("featureFlagContainerWrites", true);
    unittest::ServerParameterGuard ffPDIB("featureFlagPrimaryDrivenIndexBuilds", true);

    auto buildUUID = startUnresumedBuild();
    ASSERT_EQ(numIndexesInProgress(), 1);
    // The build exists, but this node is not running it: there is no builder thread to signal.
    ASSERT_FALSE(coordinator()->isIndexBuildRunning(buildUUID));

    auto abortGuard = prepareToAbort();
    auto abortedBuildUUIDs = coordinator()->abortCollectionIndexBuilds(
        operationContext(), _nss, _collectionUUID, "collection is being dropped");

    // The build is reported as aborted, as a running build that was aborted would be.
    EXPECT_EQ(abortedBuildUUIDs, std::vector<UUID>{buildUUID});
    EXPECT_FALSE(registry().contains(buildUUID));
    EXPECT_FALSE(coordinator()->inProgForCollection(_collectionUUID));
    EXPECT_EQ(numIndexesInProgress(), 0);
    // Only the '_id_' index is left behind.
    EXPECT_EQ(numIndexesTotal(_nss), 1);
}

// Oplog application aborts index builds that conflict with a command it is applying, on a node that
// is not primary and with writes unreplicated.
TEST_F(UnresumedPrimaryDrivenAbortTest, AbortCollectionIndexBuildsWithWritesUnreplicated) {
    unittest::ServerParameterGuard ffContainerWrites("featureFlagContainerWrites", true);
    unittest::ServerParameterGuard ffPDIB("featureFlagPrimaryDrivenIndexBuilds", true);

    auto buildUUID = startUnresumedBuild();

    auto abortGuard = prepareToAbort();
    repl::UnreplicatedWritesBlock unreplicatedWrites{operationContext()};
    coordinator()->abortCollectionIndexBuilds(
        operationContext(), _nss, _collectionUUID, "Aborting index builds during initial sync");

    EXPECT_FALSE(registry().contains(buildUUID));
    EXPECT_EQ(numIndexesInProgress(), 0);
}

TEST_F(UnresumedPrimaryDrivenAbortTest, AbortCollectionIndexBuildsAbortsEveryIndexOfABuild) {
    unittest::ServerParameterGuard ffContainerWrites("featureFlagContainerWrites", true);
    unittest::ServerParameterGuard ffPDIB("featureFlagPrimaryDrivenIndexBuilds", true);

    auto buildUUID = startUnresumedBuild({"a", "b", "c"});
    ASSERT_EQ(numIndexesInProgress(), 3);

    auto abortGuard = prepareToAbort();
    coordinator()->abortCollectionIndexBuilds(
        operationContext(), _nss, _collectionUUID, "collection is being dropped");

    EXPECT_FALSE(registry().contains(buildUUID));
    EXPECT_EQ(numIndexesInProgress(), 0);
    EXPECT_EQ(numIndexesTotal(_nss), 1);
}

TEST_F(UnresumedPrimaryDrivenAbortTest, AbortCollectionIndexBuildsDropsTheBuildsInternalTables) {
    unittest::ServerParameterGuard ffContainerWrites("featureFlagContainerWrites", true);
    unittest::ServerParameterGuard ffPDIB("featureFlagPrimaryDrivenIndexBuilds", true);

    startUnresumedBuild({"a"}, ident::generateNewIndexBuildIdent(UUID::gen()));
    auto numDropPendingIdentsBefore =
        getServiceContext()->getStorageEngine()->getNumDropPendingIdents();

    auto abortGuard = prepareToAbort();
    coordinator()->abortCollectionIndexBuilds(
        operationContext(), _nss, _collectionUUID, "collection is being dropped");

    EXPECT_TRUE(registry().all().empty());
    EXPECT_EQ(getServiceContext()->getStorageEngine()->getNumDropPendingIdents(),
              numDropPendingIdentsBefore + 5);
}

TEST_F(UnresumedPrimaryDrivenAbortTest, AbortCollectionIndexBuildsLeavesOtherCollectionsAlone) {
    unittest::ServerParameterGuard ffContainerWrites("featureFlagContainerWrites", true);
    unittest::ServerParameterGuard ffPDIB("featureFlagPrimaryDrivenIndexBuilds", true);

    const auto otherNss =
        NamespaceString::createNamespaceString_forTest(_nss.dbName(), "otherCollection");
    auto otherCollectionUUID = createCollection(otherNss);
    startUnresumedBuild();
    auto otherBuildUUID = startUnresumedBuild(otherNss, otherCollectionUUID);

    auto abortGuard = prepareToAbort();
    coordinator()->abortCollectionIndexBuilds(
        operationContext(), _nss, _collectionUUID, "collection is being dropped");

    EXPECT_EQ(numIndexesInProgress(), 0);
    // The build on the collection that is not being dropped is untouched.
    EXPECT_TRUE(registry().contains(otherBuildUUID));
    EXPECT_EQ(numIndexesInProgress(otherNss), 1);
}

TEST_F(UnresumedPrimaryDrivenAbortTest, AbortCollectionIndexBuildsAbortsRunningAndUnresumedBuilds) {
    unittest::ServerParameterGuard ffContainerWrites("featureFlagContainerWrites", true);
    unittest::ServerParameterGuard ffPDIB("featureFlagPrimaryDrivenIndexBuilds", true);

    // Park the builder thread so that its build ('a_1') is still in progress when it is aborted.
    FailPointEnableBlock hangAfterInitializingIndexBuild{"hangAfterInitializingIndexBuild"};
    auto [future, _] = startRunningBuild({"a"});
    auto unresumedBuildUUID = startUnresumedBuild({"b"});
    ASSERT_EQ(registry().all().size(), 2);
    ASSERT_EQ(numIndexesInProgress(), 2);

    auto abortGuard = prepareToAbort();
    coordinator()->abortCollectionIndexBuilds(
        operationContext(), _nss, _collectionUUID, "collection is being dropped");

    // The running build's thread was signalled and joined, and the unresumed one was aborted
    // through its durable state.
    EXPECT_EQ(future.getNoThrow().getStatus(), ErrorCodes::IndexBuildAborted);
    EXPECT_FALSE(registry().contains(unresumedBuildUUID));
    EXPECT_TRUE(registry().all().empty());
    EXPECT_FALSE(coordinator()->inProgForCollection(_collectionUUID));
    EXPECT_EQ(numIndexesInProgress(), 0);
}

TEST_F(UnresumedPrimaryDrivenAbortTest, AbortDatabaseIndexBuilds) {
    unittest::ServerParameterGuard ffContainerWrites("featureFlagContainerWrites", true);
    unittest::ServerParameterGuard ffPDIB("featureFlagPrimaryDrivenIndexBuilds", true);

    auto buildUUID = startUnresumedBuild();
    ASSERT_FALSE(coordinator()->isIndexBuildRunning(buildUUID));

    auto abortGuard = prepareToAbort();
    coordinator()->abortDatabaseIndexBuilds(
        operationContext(), _nss.dbName(), "dropDatabase command");

    EXPECT_FALSE(registry().contains(buildUUID));
    EXPECT_FALSE(coordinator()->inProgForDb(_nss.dbName()));
    EXPECT_EQ(numIndexesInProgress(), 0);
}

TEST_F(UnresumedPrimaryDrivenAbortTest,
       AbortDatabaseIndexBuildsAbortsEveryCollectionInTheDatabase) {
    unittest::ServerParameterGuard ffContainerWrites("featureFlagContainerWrites", true);
    unittest::ServerParameterGuard ffPDIB("featureFlagPrimaryDrivenIndexBuilds", true);

    const auto otherNss =
        NamespaceString::createNamespaceString_forTest(_nss.dbName(), "otherCollection");
    auto otherCollectionUUID = createCollection(otherNss);
    startUnresumedBuild();
    startUnresumedBuild(otherNss, otherCollectionUUID);
    ASSERT_EQ(registry().all().size(), 2);

    auto abortGuard = prepareToAbort();
    coordinator()->abortDatabaseIndexBuilds(
        operationContext(), _nss.dbName(), "dropDatabase command");

    EXPECT_TRUE(registry().all().empty());
    EXPECT_EQ(numIndexesInProgress(), 0);
    EXPECT_EQ(numIndexesInProgress(otherNss), 0);
    // Both collections and their '_id_' indexes are left behind.
    EXPECT_EQ(numIndexesTotal(_nss), 1);
    EXPECT_EQ(numIndexesTotal(otherNss), 1);
}

TEST_F(UnresumedPrimaryDrivenAbortTest, AbortDatabaseIndexBuildsLeavesOtherDatabasesAlone) {
    unittest::ServerParameterGuard ffContainerWrites("featureFlagContainerWrites", true);
    unittest::ServerParameterGuard ffPDIB("featureFlagPrimaryDrivenIndexBuilds", true);

    auto buildUUID = startUnresumedBuild();

    auto abortGuard = prepareToAbort();
    coordinator()->abortDatabaseIndexBuilds(
        operationContext(),
        DatabaseName::createDatabaseName_forTest(boost::none, "someOtherDatabase"),
        "dropDatabase command");

    EXPECT_TRUE(registry().contains(buildUUID));
    EXPECT_EQ(numIndexesInProgress(), 1);
}

TEST_F(UnresumedPrimaryDrivenAbortTest, AbortIndexBuildByIndexNamesMatchesTheExactIndexNameSet) {
    unittest::ServerParameterGuard ffContainerWrites("featureFlagContainerWrites", true);
    unittest::ServerParameterGuard ffPDIB("featureFlagPrimaryDrivenIndexBuilds", true);

    auto buildUUID = startUnresumedBuild({"a", "b"});
    ASSERT_EQ(numIndexesInProgress(), 2);

    auto abortGuard = prepareToAbort();
    auto abortNames = [&](const std::vector<std::string>& indexNames) {
        // Reading the catalog between aborts reopens the snapshot that taking the collection X lock
        // requires not to be open.
        abandonSnapshot();
        return coordinator()->abortIndexBuildByIndexNames(
            operationContext(), _collectionUUID, indexNames, "dropIndexes command");
    };

    // Only a build that is building exactly these indexes can be aborted, as for running builds: a
    // subset, a superset, and an unrelated name all leave it alone.
    EXPECT_FALSE(abortNames({"a_1"}).has_value());
    EXPECT_FALSE(abortNames({"a_1", "b_1", "c_1"}).has_value());
    EXPECT_FALSE(abortNames({"c_1"}).has_value());
    EXPECT_TRUE(registry().contains(buildUUID));
    EXPECT_EQ(numIndexesInProgress(), 2);

    // A permutation of exactly the build's index names matches it, since the order the caller lists
    // them in is not the order the build stores them in.
    EXPECT_EQ(abortNames({"b_1", "a_1"}), buildUUID);
    EXPECT_FALSE(registry().contains(buildUUID));
    EXPECT_EQ(numIndexesInProgress(), 0);
    EXPECT_EQ(numIndexesTotal(_nss), 1);
}

TEST_F(UnresumedPrimaryDrivenAbortTest, AbortIndexBuildByIndexNamesWhileAnotherBuildRuns) {
    unittest::ServerParameterGuard ffContainerWrites("featureFlagContainerWrites", true);
    unittest::ServerParameterGuard ffPDIB("featureFlagPrimaryDrivenIndexBuilds", true);

    FailPointEnableBlock hangAfterInitializingIndexBuild{"hangAfterInitializingIndexBuild"};
    auto [future, _] = startRunningBuild({"a"});
    auto unresumedBuildUUID = startUnresumedBuild({"b"});
    ASSERT_EQ(numIndexesInProgress(), 2);

    auto abortGuard = prepareToAbort();

    // The unresumed build is the one asked for; the running build is left alone rather than being
    // aborted through its durable state from underneath its builder thread.
    EXPECT_EQ(coordinator()->abortIndexBuildByIndexNames(
                  operationContext(), _collectionUUID, {"b_1"}, "dropIndexes command"),
              unresumedBuildUUID);
    EXPECT_FALSE(registry().contains(unresumedBuildUUID));
    EXPECT_FALSE(future.isReady());
    EXPECT_TRUE(coordinator()->hasIndexBuilder(operationContext(), _collectionUUID, {"a_1"}));
    EXPECT_EQ(numIndexesInProgress(), 1);

    // Asking for the running build's indexes signals its builder thread and joins it.
    abandonSnapshot();
    EXPECT_TRUE(coordinator()
                    ->abortIndexBuildByIndexNames(
                        operationContext(), _collectionUUID, {"a_1"}, "dropIndexes command")
                    .has_value());
    EXPECT_EQ(future.getNoThrow().getStatus(), ErrorCodes::IndexBuildAborted);
    EXPECT_TRUE(registry().all().empty());
    EXPECT_EQ(numIndexesInProgress(), 0);
}

TEST_F(UnresumedPrimaryDrivenAbortTest, StepUpSkipsLivePrimaryDrivenIndexBuild) {
    // A step-up must abort an unresumed leftover build (b_1) from a previous term and skip a
    // build (a_1) that started on this primary after step-up.

    unittest::ServerParameterGuard ffContainerWrites("featureFlagContainerWrites", true);
    unittest::ServerParameterGuard ffPDIB("featureFlagPrimaryDrivenIndexBuilds", true);

    auto opObserver = OpObserverMock::install(operationContext());

    SharedSemiFuture<ReplIndexBuildState::IndexCatalogStats> liveBuildFuture;
    UUID liveBuildUUID = UUID::gen();
    UUID leftoverBuildUUID = UUID::gen();
    {
        // Park the live build's builder thread so it is still running when the step-up task
        // handles registry builds.
        FailPointEnableBlock hangBuilderFp{"hangAfterInitializingIndexBuild"};
        {
            // Hold the step-up task after its wait for old-term builds and before it handles
            // registry builds, so the live build below starts in between.
            FailPointEnableBlock beforeResumePassFp{
                "hangOnStepUpAsyncTaskBeforeResumingPrimaryDrivenIndexBuilds"};
            coordinator()->onStepUp(operationContext(), /*plannedHandoff=*/false);
            beforeResumePassFp->waitForTimesEntered(beforeResumePassFp.initialTimesEntered() + 1);

            // Construct the live build: started on this primary after step-up, it must be
            // skipped rather than aborted.
            std::tie(liveBuildFuture, liveBuildUUID) = startRunningBuild({"a"});
            EXPECT_TRUE(registry().contains(liveBuildUUID));
            EXPECT_TRUE(coordinator()->isIndexBuildRunning(liveBuildUUID));

            // Construct the leftover build: registered, but it never runs.
            leftoverBuildUUID = startUnresumedBuild({"b"});
            EXPECT_TRUE(registry().contains(leftoverBuildUUID));
            EXPECT_FALSE(coordinator()->isIndexBuildRunning(leftoverBuildUUID));

            // Before the step-up task resumes or aborts registry builds: both builds are
            // registered with an index in progress, and nothing has been aborted.
            ASSERT_EQ(registry().all().size(), 2);
            EXPECT_EQ(numIndexesInProgress(), 2);
            EXPECT_TRUE(opObserver->abortCauses.empty());
        }

        // Let the step-up task resume or abort registry builds.
        coordinator()->awaitStepUpThread_forTestOnly();

        // The live build is skipped: it stays registered and running.
        EXPECT_TRUE(registry().contains(liveBuildUUID));
        EXPECT_TRUE(coordinator()->isIndexBuildRunning(liveBuildUUID));
        // The future resolves when the build finishes or fails; it is still unresolved.
        EXPECT_FALSE(liveBuildFuture.isReady());

        // The leftover build is aborted: it is deregistered and not running.
        EXPECT_FALSE(registry().contains(leftoverBuildUUID));
        EXPECT_FALSE(coordinator()->isIndexBuildRunning(leftoverBuildUUID));

        // After the step-up task resumes or aborts registry builds: only the live build is
        // registered and in progress, and one build was aborted with the step-up abort cause.
        EXPECT_EQ(registry().all().size(), 1);
        EXPECT_EQ(numIndexesInProgress(), 1);
        ASSERT_EQ(opObserver->abortCauses.size(), 1U);
        EXPECT_EQ(opObserver->abortCauses[0], ErrorCodes::InterruptedDueToReplStateChange);
    }

    // Confirm the live build completes.
    EXPECT_OK(liveBuildFuture.getNoThrow().getStatus());
    auto collection = getCollectionExclusive(operationContext(), _nss);
    EXPECT_TRUE(collection.getCollectionPtr()->getIndexCatalog()->findIndexByName(
        operationContext(), "a_1"));
    // The aborted leftover build leaves no index behind.
    EXPECT_FALSE(collection.getCollectionPtr()->getIndexCatalog()->findIndexByName(
        operationContext(), "b_1"));
    coordinator()->awaitNoIndexBuildInProgressForCollection(operationContext(), _collectionUUID);
    EXPECT_TRUE(registry().all().empty());
    EXPECT_EQ(numIndexesInProgress(), 0);
    // The collection is left with _id and the live build's index.
    EXPECT_EQ(numIndexesTotal(_nss), 2);
}

}  // namespace
}  // namespace mongo
