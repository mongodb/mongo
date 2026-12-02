// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/shard_role/shard_catalog/collection_catalog.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/oid.h"
#include "mongo/client/index_spec.h"
#include "mongo/db/aggregated_index_usage_tracker.h"
#include "mongo/db/client.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/index/index_access_method.h"
#include "mongo/db/index_builds/index_build_block.h"
#include "mongo/db/index_builds/index_builds_coordinator.h"
#include "mongo/db/index_builds/multi_index_block.h"
#include "mongo/db/index_builds/resumable_index_builds_gen.h"
#include "mongo/db/index_names.h"
#include "mongo/db/record_id.h"
#include "mongo/db/repl/replication_coordinator_mock.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/service_context_d_test_fixture.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/lock_manager/resource_catalog.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/db/shard_role/shard_catalog/collection_catalog_helper.h"
#include "mongo/db/shard_role/shard_catalog/collection_mock.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/db/shard_role/shard_catalog/collection_yield_restore.h"
#include "mongo/db/shard_role/shard_catalog/create_collection.h"
#include "mongo/db/shard_role/shard_catalog/database_holder.h"
#include "mongo/db/shard_role/shard_catalog/durable_catalog.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog.h"
#include "mongo/db/shard_role/shard_catalog/index_descriptor.h"
#include "mongo/db/shard_role/shard_catalog/uncommitted_catalog_updates.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/exceptions.h"
#include "mongo/db/storage/mdb_catalog.h"
#include "mongo/db/storage/record_store.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/db/timeseries/upgrade_downgrade_viewless_timeseries.h"
#include "mongo/stdx/thread.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/scopeguard.h"

#include <algorithm>
#include <initializer_list>
#include <map>
#include <string_view>

#include <boost/optional/optional.hpp>

namespace mongo {
namespace {

/**
 * A test fixture that creates a CollectionCatalog and const CollectionPtr& pointer to store in it.
 */
class CollectionCatalogTest : public ServiceContextMongoDTest {
public:
    CollectionCatalogTest()
        : nss(NamespaceString::createNamespaceString_forTest("testdb", "testcol")),
          col(CollectionPtr::CollectionPtr_UNSAFE(nullptr)),
          colUUID(UUID::gen()),
          nextUUID(UUID::gen()),
          prevUUID(UUID::gen()) {
        if (prevUUID > colUUID)
            std::swap(prevUUID, colUUID);
        if (colUUID > nextUUID)
            std::swap(colUUID, nextUUID);
        if (prevUUID > colUUID)
            std::swap(prevUUID, colUUID);
        ASSERT_GT(colUUID, prevUUID);
        ASSERT_GT(nextUUID, colUUID);
    }

    void setUp() override {
        ServiceContextMongoDTest::setUp();
        opCtx = makeOperationContext();
        globalLock.emplace(opCtx.get());

        std::shared_ptr<Collection> collection = std::make_shared<CollectionMock>(colUUID, nss);
        // The lifetime of the collection returned by the lookup is guaranteed to be valid as
        // it's controlled by the test. The initialization is therefore safe.
        col = CollectionPtr::CollectionPtr_UNSAFE(collection.get());
        // Register dummy collection in catalog.
        catalog.registerCollection(opCtx.get(), collection, boost::none);

        repl::ReplicationCoordinator::set(
            getServiceContext(),
            std::make_unique<repl::ReplicationCoordinatorMock>(getServiceContext()));
    }

    void tearDown() override {
        globalLock.reset();
    }

protected:
    std::shared_ptr<CollectionCatalog> sharedCatalog = std::make_shared<CollectionCatalog>();
    CollectionCatalog& catalog = *sharedCatalog;
    ServiceContext::UniqueOperationContext opCtx;
    boost::optional<Lock::GlobalWrite> globalLock;
    NamespaceString nss;
    CollectionPtr col;
    UUID colUUID;
    UUID nextUUID;
    UUID prevUUID;
};

class CollectionCatalogIterationTest : public ServiceContextMongoDTest {
public:
    void setUp() override {
        ServiceContextMongoDTest::setUp();
        opCtx = makeOperationContext();
        globalLock.emplace(opCtx.get());

        for (int counter = 0; counter < 5; ++counter) {
            NamespaceString fooNss = NamespaceString::createNamespaceString_forTest(
                "foo", "coll" + std::to_string(counter));
            NamespaceString barNss = NamespaceString::createNamespaceString_forTest(
                "bar", "coll" + std::to_string(counter));

            std::shared_ptr<Collection> fooColl = std::make_shared<CollectionMock>(fooNss);
            std::shared_ptr<Collection> barColl = std::make_shared<CollectionMock>(barNss);

            // The lifetime of the collection returned by the lookup is guaranteed to be valid as
            // it's controlled by the test. The initialization is therefore safe.
            dbMap["foo"].insert(std::make_pair(fooColl->uuid(),
                                               CollectionPtr::CollectionPtr_UNSAFE(fooColl.get())));
            dbMap["bar"].insert(std::make_pair(barColl->uuid(),
                                               CollectionPtr::CollectionPtr_UNSAFE(barColl.get())));

            catalog.registerCollection(opCtx.get(), fooColl, boost::none);
            catalog.registerCollection(opCtx.get(), barColl, boost::none);
        }
    }

    void tearDown() override {
        for (auto& it : dbMap) {
            for (auto& kv : it.second) {
                catalog.deregisterCollection(opCtx.get(), kv.first, boost::none);
            }
        }
        globalLock.reset();
    }

    std::map<UUID, CollectionPtr>::iterator collsIterator(std::string dbName) {
        auto it = dbMap.find(dbName);
        ASSERT(it != dbMap.end());
        return it->second.begin();
    }

    std::map<UUID, CollectionPtr>::iterator collsIteratorEnd(std::string dbName) {
        auto it = dbMap.find(dbName);
        ASSERT(it != dbMap.end());
        return it->second.end();
    }

    void checkCollections(const DatabaseName& dbName) {
        unsigned long counter = 0;
        const auto dbNameStr = dbName.toString_forTest();

        auto orderedIt = collsIterator(dbNameStr);
        auto catalogRange = catalog.range(dbName);
        auto catalogIt = catalogRange.begin();
        for (; catalogIt != catalogRange.end() && orderedIt != collsIteratorEnd(dbNameStr);
             ++catalogIt, ++orderedIt) {

            auto catalogColl = *catalogIt;
            ASSERT(catalogColl);
            const auto& orderedColl = orderedIt->second;
            ASSERT_EQ(catalogColl->ns(), orderedColl->ns());
            ++counter;
        }

        ASSERT_EQUALS(counter, dbMap[dbNameStr].size());
    }

    void dropColl(const std::string dbName, UUID uuid) {
        dbMap[dbName].erase(uuid);
    }

protected:
    CollectionCatalog catalog;
    ServiceContext::UniqueOperationContext opCtx;
    boost::optional<Lock::GlobalWrite> globalLock;
    std::map<std::string, std::map<UUID, CollectionPtr>> dbMap;
};

class CollectionCatalogResourceTest : public ServiceContextMongoDTest {
public:
    void setUp() override {
        ServiceContextMongoDTest::setUp();
        opCtx = makeOperationContext();
        globalLock.emplace(opCtx.get());

        for (int i = 0; i < 5; i++) {
            NamespaceString nss = NamespaceString::createNamespaceString_forTest(
                "resourceDb", "coll" + std::to_string(i));
            std::shared_ptr<Collection> collection = std::make_shared<CollectionMock>(nss);

            catalog.registerCollection(opCtx.get(), std::move(collection), boost::none);
        }

        int numEntries = 0;
        for (auto&& coll :
             catalog.range(DatabaseName::createDatabaseName_forTest(boost::none, "resourceDb"))) {
            auto collName = coll->ns();
            ResourceId rid(RESOURCE_COLLECTION, collName);

            ASSERT_NE(ResourceCatalog::get().name(rid), boost::none);
            numEntries++;
        }
        ASSERT_EQ(5, numEntries);
    }

    void tearDown() override {
        std::vector<UUID> collectionsToDeregister;
        for (auto&& coll :
             catalog.range(DatabaseName::createDatabaseName_forTest(boost::none, "resourceDb"))) {
            auto uuid = coll->uuid();
            if (!coll) {
                break;
            }

            collectionsToDeregister.push_back(uuid);
        }

        for (auto&& uuid : collectionsToDeregister) {
            catalog.deregisterCollection(opCtx.get(), uuid, boost::none);
        }

        int numEntries = 0;
        for ([[maybe_unused]] auto&& coll :
             catalog.range(DatabaseName::createDatabaseName_forTest(boost::none, "resourceDb"))) {
            numEntries++;
        }
        ASSERT_EQ(0, numEntries);
        globalLock.reset();
    }

protected:
    ServiceContext::UniqueOperationContext opCtx;
    CollectionCatalog catalog;
    boost::optional<Lock::GlobalWrite> globalLock;
};

TEST_F(CollectionCatalogResourceTest, RemoveAllResources) {
    catalog.deregisterAllCollectionsAndViews(getServiceContext());

    const DatabaseName dbName = DatabaseName::createDatabaseName_forTest(boost::none, "resourceDb");
    auto rid = ResourceId(RESOURCE_DATABASE, dbName);
    ASSERT_EQ(boost::none, ResourceCatalog::get().name(rid));

    for (int i = 0; i < 5; i++) {
        NamespaceString nss = NamespaceString::createNamespaceString_forTest(
            "resourceDb", "coll" + std::to_string(i));
        rid = ResourceId(RESOURCE_COLLECTION, nss);
        ASSERT_EQ(boost::none, ResourceCatalog::get().name(rid));
    }
}

TEST_F(CollectionCatalogResourceTest, LookupDatabaseResource) {
    const DatabaseName dbName = DatabaseName::createDatabaseName_forTest(boost::none, "resourceDb");
    auto rid = ResourceId(RESOURCE_DATABASE, dbName);
    auto ridStr = ResourceCatalog::get().name(rid);

    ASSERT(ridStr);
    ASSERT(ridStr->find(dbName.toStringWithTenantId_forTest()) != std::string::npos);
}

TEST_F(CollectionCatalogResourceTest, LookupMissingDatabaseResource) {
    const DatabaseName dbName = DatabaseName::createDatabaseName_forTest(boost::none, "missingDb");
    auto rid = ResourceId(RESOURCE_DATABASE, dbName);
    ASSERT(!ResourceCatalog::get().name(rid));
}

TEST_F(CollectionCatalogResourceTest, LookupCollectionResource) {
    const NamespaceString collNs =
        NamespaceString::createNamespaceString_forTest(boost::none, "resourceDb.coll1");
    auto rid = ResourceId(RESOURCE_COLLECTION, collNs);
    auto ridStr = ResourceCatalog::get().name(rid);

    ASSERT(ridStr);
    ASSERT(ridStr->find(collNs.toStringWithTenantId_forTest()) != std::string::npos);
}

TEST_F(CollectionCatalogResourceTest, LookupMissingCollectionResource) {
    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest(boost::none, "resourceDb.coll5");
    auto rid = ResourceId(RESOURCE_COLLECTION, nss);
    ASSERT(!ResourceCatalog::get().name(rid));
}

TEST_F(CollectionCatalogResourceTest, RemoveCollection) {
    const NamespaceString collNs =
        NamespaceString::createNamespaceString_forTest(boost::none, "resourceDb.coll1");
    auto coll = catalog.lookupCollectionByNamespace(opCtx.get(), NamespaceString(collNs));
    catalog.deregisterCollection(opCtx.get(), coll->uuid(), boost::none);
    auto rid = ResourceId(RESOURCE_COLLECTION, collNs);
    ASSERT(!ResourceCatalog::get().name(rid));
}

// Create an iterator over the CollectionCatalog and assert that all collections are present.
// Iteration ends when the end of the catalog is reached.
TEST_F(CollectionCatalogIterationTest, EndAtEndOfCatalog) {
    checkCollections(DatabaseName::createDatabaseName_forTest(boost::none, "foo"));
}

// Create an iterator over the CollectionCatalog and test that all collections are present.
// Iteration ends
// when the end of a database-specific section of the catalog is reached.
TEST_F(CollectionCatalogIterationTest, EndAtEndOfSection) {
    checkCollections(DatabaseName::createDatabaseName_forTest(boost::none, "bar"));
}

TEST_F(CollectionCatalogIterationTest, GetUUIDWontRepositionEvenIfEntryIsDropped) {
    auto range = catalog.range(DatabaseName::createDatabaseName_forTest(boost::none, "bar"));
    auto it = range.begin();
    auto collsIt = collsIterator("bar");
    auto uuid = collsIt->first;
    catalog.deregisterCollection(opCtx.get(), uuid, boost::none);
    dropColl("bar", uuid);

    ASSERT_EQUALS(uuid, (*it)->uuid());
}

TEST_F(CollectionCatalogTest, OnCreateCollection) {
    ASSERT(catalog.lookupCollectionByUUID(opCtx.get(), colUUID) == col.get());
}

TEST_F(CollectionCatalogTest, LookupCollectionByUUID) {
    // Ensure the string value of the NamespaceString of the obtained Collection is equal to
    // nss.ns_forTest().
    ASSERT_EQUALS(catalog.lookupCollectionByUUID(opCtx.get(), colUUID)->ns().ns_forTest(),
                  nss.ns_forTest());
    // Ensure lookups of unknown UUIDs result in null pointers.
    ASSERT(catalog.lookupCollectionByUUID(opCtx.get(), UUID::gen()) == nullptr);
}

TEST_F(CollectionCatalogTest, LookupNSSByUUID) {
    // Ensure the string value of the obtained NamespaceString is equal to nss.ns_forTest().
    ASSERT_EQUALS(catalog.lookupNSSByUUID(opCtx.get(), colUUID)->ns_forTest(), nss.ns_forTest());
    // Ensure namespace lookups of unknown UUIDs result in empty NamespaceStrings.
    ASSERT_EQUALS(catalog.lookupNSSByUUID(opCtx.get(), UUID::gen()), boost::none);
}

TEST_F(CollectionCatalogTest, InsertAfterLookup) {
    auto newUUID = UUID::gen();
    NamespaceString newNss = NamespaceString::createNamespaceString_forTest(nss.dbName(), "newcol");
    std::shared_ptr<Collection> newCollShared = std::make_shared<CollectionMock>(newUUID, newNss);
    auto newCol = newCollShared.get();

    // Ensure that looking up non-existing UUIDs doesn't affect later registration of those UUIDs.
    ASSERT(catalog.lookupCollectionByUUID(opCtx.get(), newUUID) == nullptr);
    ASSERT_EQUALS(catalog.lookupNSSByUUID(opCtx.get(), newUUID), boost::none);
    catalog.registerCollection(opCtx.get(), std::move(newCollShared), boost::none);
    ASSERT_EQUALS(catalog.lookupCollectionByUUID(opCtx.get(), newUUID), newCol);
    ASSERT_EQUALS(*catalog.lookupNSSByUUID(opCtx.get(), colUUID), nss);
}

TEST_F(CollectionCatalogTest, OnDropCollection) {
    // The lifetime of the collection returned by the lookup is guaranteed to be valid as
    // it's controlled by the test. The initialization is therefore safe.
    CollectionPtr yieldableColl =
        CollectionPtr::CollectionPtr_UNSAFE(catalog.lookupCollectionByUUID(opCtx.get(), colUUID));
    ASSERT(yieldableColl);
    ASSERT_EQUALS(yieldableColl, col);

    // Make the CollectionPtr yieldable by setting yield impl
    yieldableColl.makeYieldable(opCtx.get(),
                                LockedCollectionYieldRestore(opCtx.get(), yieldableColl));

    // Yielding resets a CollectionPtr's internal state to be restored later, provided
    // the collection has not been dropped or renamed.
    ASSERT_EQ(yieldableColl->uuid(), colUUID);  // Correct collection UUID is required for restore.
    yieldableColl.yield();
    ASSERT_FALSE(yieldableColl);

    // The global catalog is used to refresh the CollectionPtr's internal state, so we temporarily
    // replace the global instance initialized in the service context test fixture with our own.
    CollectionCatalog::stash(opCtx.get(), sharedCatalog);

    // Before dropping collection, confirm that the CollectionPtr can be restored successfully.
    yieldableColl.restore();
    ASSERT(yieldableColl);
    ASSERT_EQUALS(yieldableColl, col);

    // Reset CollectionPtr for post-drop restore test.
    yieldableColl.yield();
    ASSERT_FALSE(yieldableColl);

    catalog.deregisterCollection(opCtx.get(), colUUID, boost::none);
    // Ensure the lookup returns a null pointer upon removing the colUUID entry.
    ASSERT(catalog.lookupCollectionByUUID(opCtx.get(), colUUID) == nullptr);

    // After dropping the collection, we should fail to restore the CollectionPtr.
    yieldableColl.restore();
    ASSERT_FALSE(yieldableColl);
}

TEST_F(CollectionCatalogTest, RenameCollection) {
    auto uuid = UUID::gen();
    NamespaceString oldNss = NamespaceString::createNamespaceString_forTest(nss.dbName(), "oldcol");
    std::shared_ptr<Collection> collShared = std::make_shared<CollectionMock>(uuid, oldNss);
    auto collection = collShared.get();
    catalog.registerCollection(opCtx.get(), std::move(collShared), boost::none);
    // The lifetime of the collection returned by the lookup is guaranteed to be valid as
    // it's controlled by the test. The initialization is therefore safe.
    CollectionPtr yieldableColl =
        CollectionPtr::CollectionPtr_UNSAFE(catalog.lookupCollectionByUUID(opCtx.get(), uuid));
    ASSERT(yieldableColl);
    ASSERT_EQUALS(yieldableColl, CollectionPtr::CollectionPtr_UNSAFE(collection));

    // Make the CollectionPtr yieldable by setting yield impl
    yieldableColl.makeYieldable(opCtx.get(),
                                LockedCollectionYieldRestore(opCtx.get(), yieldableColl));

    // Yielding resets a CollectionPtr's internal state to be restored later, provided
    // the collection has not been dropped or renamed.
    ASSERT_EQ(yieldableColl->uuid(), uuid);  // Correct collection UUID is required for restore.
    yieldableColl.yield();
    ASSERT_FALSE(yieldableColl);

    // The global catalog is used to refresh the CollectionPtr's internal state, so we temporarily
    // replace the global instance initialized in the service context test fixture with our own.
    CollectionCatalog::stash(opCtx.get(), sharedCatalog);

    // Before renaming collection, confirm that the CollectionPtr can be restored successfully.
    yieldableColl.restore();
    ASSERT(yieldableColl);
    ASSERT_EQUALS(yieldableColl, CollectionPtr::CollectionPtr_UNSAFE(collection));

    // Reset CollectionPtr for post-rename restore test.
    yieldableColl.yield();
    ASSERT_FALSE(yieldableColl);

    NamespaceString newNss = NamespaceString::createNamespaceString_forTest(nss.dbName(), "newcol");
    ASSERT_OK(collection->rename(opCtx.get(), newNss, false));
    ASSERT_EQ(collection->ns(), newNss);
    ASSERT_EQUALS(catalog.lookupCollectionByUUID(opCtx.get(), uuid), collection);

    // After renaming the collection, we should fail to restore the CollectionPtr.
    yieldableColl.restore();
    ASSERT_FALSE(yieldableColl);
}

TEST_F(CollectionCatalogTest, LookupNSSByUUIDForClosedCatalogReturnsOldNSSIfDropped) {
    {
        Lock::GlobalLock globalLk(opCtx.get(), MODE_X);
        catalog.onCloseCatalog();
    }

    catalog.deregisterCollection(opCtx.get(), colUUID, boost::none);
    ASSERT(catalog.lookupCollectionByUUID(opCtx.get(), colUUID) == nullptr);
    ASSERT_EQUALS(*catalog.lookupNSSByUUID(opCtx.get(), colUUID), nss);

    {
        Lock::GlobalLock globalLk(opCtx.get(), MODE_X);
        catalog.onOpenCatalog();
    }

    ASSERT_EQUALS(catalog.lookupNSSByUUID(opCtx.get(), colUUID), boost::none);
}

TEST_F(CollectionCatalogTest, LookupNSSByUUIDForClosedCatalogReturnsNewlyCreatedNSS) {
    auto newUUID = UUID::gen();
    NamespaceString newNss = NamespaceString::createNamespaceString_forTest(nss.dbName(), "newcol");
    std::shared_ptr<Collection> newCollShared = std::make_shared<CollectionMock>(newUUID, newNss);
    auto newCol = newCollShared.get();

    // Ensure that looking up non-existing UUIDs doesn't affect later registration of those UUIDs.
    {
        Lock::GlobalLock globalLk(opCtx.get(), MODE_X);
        catalog.onCloseCatalog();
    }

    ASSERT(catalog.lookupCollectionByUUID(opCtx.get(), newUUID) == nullptr);
    ASSERT_EQUALS(catalog.lookupNSSByUUID(opCtx.get(), newUUID), boost::none);
    catalog.registerCollection(opCtx.get(), std::move(newCollShared), boost::none);
    ASSERT_EQUALS(catalog.lookupCollectionByUUID(opCtx.get(), newUUID), newCol);
    ASSERT_EQUALS(*catalog.lookupNSSByUUID(opCtx.get(), colUUID), nss);

    // Ensure that collection still exists after opening the catalog again.
    {
        Lock::GlobalLock globalLk(opCtx.get(), MODE_X);
        catalog.onOpenCatalog();
    }

    ASSERT_EQUALS(catalog.lookupCollectionByUUID(opCtx.get(), newUUID), newCol);
    ASSERT_EQUALS(*catalog.lookupNSSByUUID(opCtx.get(), colUUID), nss);
}

TEST_F(CollectionCatalogTest, LookupNSSByUUIDForClosedCatalogReturnsFreshestNSS) {
    NamespaceString newNss = NamespaceString::createNamespaceString_forTest(nss.dbName(), "newcol");
    std::shared_ptr<Collection> newCollShared = std::make_shared<CollectionMock>(colUUID, newNss);
    auto newCol = newCollShared.get();

    {
        Lock::GlobalLock globalLk(opCtx.get(), MODE_X);
        catalog.onCloseCatalog();
    }

    catalog.deregisterCollection(opCtx.get(), colUUID, boost::none);
    ASSERT(catalog.lookupCollectionByUUID(opCtx.get(), colUUID) == nullptr);
    ASSERT_EQUALS(*catalog.lookupNSSByUUID(opCtx.get(), colUUID), nss);
    {
        Lock::GlobalWrite lk(opCtx.get());
        catalog.registerCollection(opCtx.get(), std::move(newCollShared), boost::none);
    }

    ASSERT_EQUALS(catalog.lookupCollectionByUUID(opCtx.get(), colUUID), newCol);
    ASSERT_EQUALS(*catalog.lookupNSSByUUID(opCtx.get(), colUUID), newNss);

    // Ensure that collection still exists after opening the catalog again.
    {
        Lock::GlobalLock globalLk(opCtx.get(), MODE_X);
        catalog.onOpenCatalog();
    }

    ASSERT_EQUALS(catalog.lookupCollectionByUUID(opCtx.get(), colUUID), newCol);
    ASSERT_EQUALS(*catalog.lookupNSSByUUID(opCtx.get(), colUUID), newNss);
}

// Re-opening the catalog should increment the CollectionCatalog's epoch.
TEST_F(CollectionCatalogTest, CollectionCatalogEpoch) {
    auto originalEpoch = catalog.getEpoch();

    {
        Lock::GlobalLock globalLk(opCtx.get(), MODE_X);
        catalog.onCloseCatalog();
        catalog.onOpenCatalog();
    }

    auto incrementedEpoch = catalog.getEpoch();
    ASSERT_EQ(originalEpoch + 1, incrementedEpoch);
}

TEST_F(CollectionCatalogTest, StatsCalculation) {
    auto stats = catalog.getStats();

    NamespaceString nss = NamespaceString::createNamespaceString_forTest("dbFoo", "collFoo");
    std::shared_ptr<Collection> newColl = std::make_shared<CollectionMock>(nss);
    catalog.registerCollection(opCtx.get(), newColl, boost::none);

    catalog.deregisterCollection(opCtx.get(), newColl->uuid(), boost::none);

    ASSERT_EQ(catalog.getStats(), stats);

    catalog.deregisterAllCollectionsAndViews(getServiceContext());
    auto emptyStats = CollectionCatalog::Stats{};
    ASSERT_EQ(catalog.getStats(), emptyStats);
}

TEST_F(CollectionCatalogTest, GetAllCollectionNamesAndGetAllDbNames) {
    NamespaceString aColl = NamespaceString::createNamespaceString_forTest("dbA", "collA");
    NamespaceString b1Coll = NamespaceString::createNamespaceString_forTest("dbB", "collB1");
    NamespaceString b2Coll = NamespaceString::createNamespaceString_forTest("dbB", "collB2");
    NamespaceString cColl = NamespaceString::createNamespaceString_forTest("dbC", "collC");
    NamespaceString d1Coll = NamespaceString::createNamespaceString_forTest("dbD", "collD1");
    NamespaceString d2Coll = NamespaceString::createNamespaceString_forTest("dbD", "collD2");
    NamespaceString d3Coll = NamespaceString::createNamespaceString_forTest("dbD", "collD3");

    std::vector<NamespaceString> nsss = {aColl, b1Coll, b2Coll, cColl, d1Coll, d2Coll, d3Coll};
    for (auto& nss : nsss) {
        std::shared_ptr<Collection> newColl = std::make_shared<CollectionMock>(nss);
        catalog.registerCollection(opCtx.get(), std::move(newColl), boost::none);
    }

    std::vector<NamespaceString> dCollList = {d1Coll, d2Coll, d3Coll};

    Lock::DBLock dbLock(opCtx.get(), d1Coll.dbName(), MODE_S);
    auto res = catalog.getAllCollectionNamesFromDb(opCtx.get(), d1Coll.dbName());
    std::sort(res.begin(), res.end());
    ASSERT(res == dCollList);

    std::vector<DatabaseName> dbNames = {
        DatabaseName::createDatabaseName_forTest(boost::none, "dbA"),
        DatabaseName::createDatabaseName_forTest(boost::none, "dbB"),
        DatabaseName::createDatabaseName_forTest(boost::none, "dbC"),
        DatabaseName::createDatabaseName_forTest(boost::none, "dbD"),
        DatabaseName::createDatabaseName_forTest(boost::none, "testdb")};
    ASSERT(catalog.getAllDbNames() == dbNames);

    catalog.deregisterAllCollectionsAndViews(getServiceContext());
}

TEST_F(CollectionCatalogTest, GetAllDbNamesForTenantMultitenancyFalse) {
    TenantId tid1 = TenantId(OID::gen());
    TenantId tid2 = TenantId(OID::gen());
    // This is extremely contrived as we shouldn't be able to create nss's with tenantIds in
    // multitenancySupport=false mode, but the behavior of getAllDbNamesForTenant should be well
    // defined even in the event of a rollback.
    NamespaceString testDb = NamespaceString::createNamespaceString_forTest(boost::none, "testdb");
    NamespaceString dbA = NamespaceString::createNamespaceString_forTest(tid1, "dbA.collA");
    NamespaceString dbB = NamespaceString::createNamespaceString_forTest(tid1, "dbB.collA");
    NamespaceString dbC = NamespaceString::createNamespaceString_forTest(tid1, "dbC.collA");
    NamespaceString dbD = NamespaceString::createNamespaceString_forTest(tid2, "dbB.collA");

    std::vector<NamespaceString> nsss = {testDb, dbA, dbB, dbC, dbD};
    for (auto& nss : nsss) {
        std::shared_ptr<Collection> newColl = std::make_shared<CollectionMock>(nss);
        catalog.registerCollection(opCtx.get(), std::move(newColl), boost::none);
    }

    std::vector<DatabaseName> allDbNames = {
        DatabaseName::createDatabaseName_forTest(boost::none, "testdb"),
        DatabaseName::createDatabaseName_forTest(tid1, "dbA"),
        DatabaseName::createDatabaseName_forTest(tid1, "dbB"),
        DatabaseName::createDatabaseName_forTest(tid1, "dbC"),
        DatabaseName::createDatabaseName_forTest(tid2, "dbB")};
    ASSERT_EQ(catalog.getAllDbNamesForTenant(boost::none), allDbNames);

    catalog.deregisterAllCollectionsAndViews(getServiceContext());
}

TEST_F(CollectionCatalogTest, GetAllDbNamesForTenant) {
    unittest::ServerParameterGuard multitenancyController("multitenancySupport", true);
    TenantId tid1 = TenantId(OID::gen());
    TenantId tid2 = TenantId(OID::gen());
    NamespaceString dbA = NamespaceString::createNamespaceString_forTest(tid1, "dbA.collA");
    NamespaceString dbB = NamespaceString::createNamespaceString_forTest(tid1, "dbB.collA");
    NamespaceString dbC = NamespaceString::createNamespaceString_forTest(tid1, "dbC.collA");
    NamespaceString dbD = NamespaceString::createNamespaceString_forTest(tid2, "dbB.collA");

    std::vector<NamespaceString> nsss = {dbA, dbB, dbC, dbD};
    for (auto& nss : nsss) {
        std::shared_ptr<Collection> newColl = std::make_shared<CollectionMock>(nss);
        catalog.registerCollection(opCtx.get(), std::move(newColl), boost::none);
    }

    std::vector<DatabaseName> dbNamesForTid1 = {
        DatabaseName::createDatabaseName_forTest(tid1, "dbA"),
        DatabaseName::createDatabaseName_forTest(tid1, "dbB"),
        DatabaseName::createDatabaseName_forTest(tid1, "dbC")};
    ASSERT_EQ(catalog.getAllDbNamesForTenant(tid1), dbNamesForTid1);

    std::vector<DatabaseName> dbNamesForTid2 = {
        DatabaseName::createDatabaseName_forTest(tid2, "dbB")};
    ASSERT_EQ(catalog.getAllDbNamesForTenant(tid2), dbNamesForTid2);

    catalog.deregisterAllCollectionsAndViews(getServiceContext());
}

TEST_F(CollectionCatalogTest, GetAllTenantsMultitenancyFalse) {
    std::vector<NamespaceString> nsss = {
        NamespaceString::createNamespaceString_forTest(boost::none, "a"),
        NamespaceString::createNamespaceString_forTest(boost::none, "c"),
        NamespaceString::createNamespaceString_forTest(boost::none, "l")};

    for (auto& nss : nsss) {
        std::shared_ptr<Collection> newColl = std::make_shared<CollectionMock>(nss);
        catalog.registerCollection(opCtx.get(), std::move(newColl), boost::none);
    }

    ASSERT_EQ(catalog.getAllTenants(), std::set<TenantId>());

    catalog.deregisterAllCollectionsAndViews(getServiceContext());
}

TEST_F(CollectionCatalogTest, GetAllTenants) {
    unittest::ServerParameterGuard multitenancyController("multitenancySupport", true);
    TenantId tid1 = TenantId(OID::gen());
    TenantId tid2 = TenantId(OID::gen());
    std::vector<NamespaceString> nsss = {
        NamespaceString::createNamespaceString_forTest(boost::none, "a"),
        NamespaceString::createNamespaceString_forTest(boost::none, "c"),
        NamespaceString::createNamespaceString_forTest(boost::none, "l"),
        NamespaceString::createNamespaceString_forTest(tid1, "c"),
        NamespaceString::createNamespaceString_forTest(tid2, "c")};

    for (auto& nss : nsss) {
        std::shared_ptr<Collection> newColl = std::make_shared<CollectionMock>(nss);
        catalog.registerCollection(opCtx.get(), std::move(newColl), boost::none);
    }

    std::set<TenantId> expectedTenants = {tid1, tid2};
    ASSERT_EQ(catalog.getAllTenants(), expectedTenants);

    catalog.deregisterAllCollectionsAndViews(getServiceContext());
}

TEST_F(CollectionCatalogTest, DropPendingDatabase) {
    auto dbName = DatabaseName::createDatabaseName_forTest(boost::none, "DropPendingDatabase");
    ASSERT_FALSE(catalog.isDropPending(dbName));
    catalog.addDropPending(dbName);
    ASSERT_TRUE(catalog.isDropPending(dbName));
    catalog.addDropPending(dbName);
    ASSERT_TRUE(catalog.isDropPending(dbName));
    catalog.removeDropPending(dbName);
    ASSERT_FALSE(catalog.isDropPending(dbName));
    catalog.removeDropPending(dbName);
    ASSERT_FALSE(catalog.isDropPending(dbName));
}

// Adds foreign key helpers to a catalog test fixture that owns 'opCtx'.
template <typename Base>
class ForeignKeyFixture : public Base {
protected:
    // Returns options with one foreign key to each of 'parents'.
    static CollectionOptions collectionOptionsWithForeignKeyConstraints(
        std::initializer_list<UUID> parents) {
        CollectionOptions options;
        for (const auto& parent : parents) {
            options.foreignKeyConstraints.emplace_back(
                "fk_" + std::to_string(options.foreignKeyConstraints.size()),
                std::vector<std::string>{"parentId"},
                ForeignKeyConstraintReferences(parent, {"_id"}),
                ForeignKeyConstraintStateEnum::kUnvalidated,
                false);
        }
        return options;
    }

    // Asserts that 'inbound' holds exactly 'children'.
    static void assertChildren(const InboundForeignKeyConstraints& inbound,
                               std::initializer_list<UUID> children) {
        ASSERT_EQ(inbound.children.size(), children.size());
        for (const auto& uuid : children) {
            ASSERT(inbound.children.count(uuid));
        }
    }
};

// Foreign key tests that register collections directly, as catalog loading does.
class CollectionCatalogForeignKeyTest : public ForeignKeyFixture<CollectionCatalogTest> {
protected:
    // Registers 'testdb.<coll>' without foreign keys.
    void registerCollection(const UUID& uuid, std::string_view coll) {
        registerCollectionWithParents(uuid, coll, {});
    }

    // Registers 'testdb.<coll>' with foreign keys to 'parents' and returns its namespace.
    NamespaceString registerCollectionWithParents(const UUID& uuid,
                                                  std::string_view coll,
                                                  std::initializer_list<UUID> parents) {
        auto collNss = NamespaceString::createNamespaceString_forTest("testdb", coll);
        catalog.registerCollection(
            opCtx.get(),
            std::make_shared<CollectionMock>(
                uuid, collNss, nullptr, collectionOptionsWithForeignKeyConstraints(parents)),
            boost::none);
        return collNss;
    }

    void deregisterCollection(const UUID& uuid) {
        catalog.deregisterCollection(opCtx.get(), uuid, boost::none);
    }

    // Checks the inbound constraints of 'parent' in the fixture's catalog.
    void assertInbound(const UUID& parent, std::initializer_list<UUID> children) {
        assertChildren(catalog.getInboundForeignKeyConstraints_forTest(parent), children);
    }
};

TEST_F(CollectionCatalogForeignKeyTest, RegisterChildWithExistingParent) {
    // The fixture already registered colUUID, which acts as the parent in this test.
    const auto childUUID = UUID::gen();
    registerCollectionWithParents(childUUID, "child", {colUUID});
    assertInbound(colUUID, {childUUID});
}

TEST_F(CollectionCatalogForeignKeyTest, RegisterChildBeforeParent) {
    const auto parentUUID = UUID::gen();
    const auto childUUID = UUID::gen();
    registerCollectionWithParents(childUUID, "child", {parentUUID});
    ASSERT_FALSE(catalog.lookupCollectionByUUID(opCtx.get(), parentUUID));
    // The reference is kept while the parent is missing and still applies once the parent
    // registers.
    assertInbound(parentUUID, {childUUID});
    registerCollection(parentUUID, "parent");
    assertInbound(parentUUID, {childUUID});
}

TEST_F(CollectionCatalogForeignKeyTest, RegisterSelfReferencingCollection) {
    const auto uuid = UUID::gen();
    // The collection is its own parent.
    registerCollectionWithParents(uuid, "self", {uuid});
    assertInbound(uuid, {uuid});
}

TEST_F(CollectionCatalogForeignKeyTest, UnregisterChild) {
    const auto childUUID = UUID::gen();
    const auto childNss = registerCollectionWithParents(childUUID, "child", {colUUID});
    assertInbound(colUUID, {childUUID});

    deregisterCollection(childUUID);
    ASSERT_FALSE(catalog.lookupCollectionByUUID(opCtx.get(), childUUID));
    ASSERT_FALSE(catalog.lookupCollectionByNamespace(opCtx.get(), childNss));
    assertInbound(colUUID, {});
}

// Deregistering a parent must keep its inbound constraints, because the parent can be registered
// again with the same UUID while its children stay registered. For example, repairing a collection.
TEST_F(CollectionCatalogForeignKeyTest, UnregisterParentPreservesChildReferences) {
    const auto childUUID = UUID::gen();
    registerCollectionWithParents(childUUID, "child", {colUUID});
    assertInbound(colUUID, {childUUID});

    // Removing the parent must not remove constraints owned by the child.
    deregisterCollection(colUUID);
    ASSERT_FALSE(catalog.lookupCollectionByUUID(opCtx.get(), colUUID));
    ASSERT_FALSE(catalog.lookupCollectionByNamespace(opCtx.get(), nss));
    const auto* child = catalog.lookupCollectionByUUID(opCtx.get(), childUUID);
    ASSERT(child);
    const auto& constraints = child->getForeignKeyConstraints();
    ASSERT_EQ(constraints.size(), 1U);
    ASSERT_EQ(constraints.front().getReferences().getParentCollection(), colUUID);

    // Restoring the same parent UUID must expose the surviving child's reference again.
    registerCollection(colUUID, nss.coll());
    assertInbound(colUUID, {childUUID});
}

TEST_F(CollectionCatalogForeignKeyTest, RegisterChildWithMultipleParents) {
    const auto childUUID = UUID::gen();
    registerCollection(nextUUID, "otherParent");
    registerCollectionWithParents(childUUID, "child", {colUUID, nextUUID});
    assertInbound(colUUID, {childUUID});
    assertInbound(nextUUID, {childUUID});
}

TEST_F(CollectionCatalogForeignKeyTest, DeduplicateChildren) {
    // Two constraints from one child to one parent must produce only one inbound child entry.
    const auto childUUID = UUID::gen();
    registerCollectionWithParents(childUUID, "child", {colUUID, colUUID});
    assertInbound(colUUID, {childUUID});
}

TEST_F(CollectionCatalogForeignKeyTest, DroppingChildUpdatesAllParents) {
    const auto childUUID = UUID::gen();
    registerCollection(nextUUID, "otherParent");
    registerCollectionWithParents(childUUID, "child", {colUUID, nextUUID});
    assertInbound(colUUID, {childUUID});
    assertInbound(nextUUID, {childUUID});

    deregisterCollection(childUUID);
    assertInbound(colUUID, {});
    assertInbound(nextUUID, {});
}

TEST_F(CollectionCatalogForeignKeyTest, RegisterParentWithMultipleChildren) {
    const auto parentUUID = UUID::gen();
    const auto firstUUID = UUID::gen();
    const auto secondUUID = UUID::gen();
    registerCollectionWithParents(firstUUID, "first", {parentUUID});
    registerCollectionWithParents(secondUUID, "second", {parentUUID});

    // Both children precede the parent; the parent sees both references once it registers.
    registerCollection(parentUUID, "parent");
    assertInbound(parentUUID, {firstUUID, secondUUID});

    // Removing one child must not discard the other child's reference.
    deregisterCollection(firstUUID);
    ASSERT_FALSE(catalog.lookupCollectionByUUID(opCtx.get(), firstUUID));
    ASSERT(catalog.lookupCollectionByUUID(opCtx.get(), secondUUID));
    assertInbound(parentUUID, {secondUUID});
    deregisterCollection(secondUUID);
    assertInbound(parentUUID, {});
}

TEST_F(CollectionCatalogForeignKeyTest, ParentIdentityUsesUUIDNotNamespace) {
    const auto parentUUID = UUID::gen();
    const auto childUUID = UUID::gen();
    registerCollection(parentUUID, "parent");
    registerCollectionWithParents(childUUID, "child", {parentUUID});

    // A replacement at the same namespace must not inherit references to the original UUID.
    deregisterCollection(parentUUID);
    const auto replacementUUID = UUID::gen();
    registerCollection(replacementUUID, "parent");
    assertInbound(replacementUUID, {});
    deregisterCollection(replacementUUID);
    // Only restoring the original UUID makes the child's reference apply again.
    registerCollection(parentUUID, "parent");
    assertInbound(parentUUID, {childUUID});
}

TEST_F(CollectionCatalogForeignKeyTest, DroppingChildRemovesMissingParentReferences) {
    const auto parentUUID = UUID::gen();
    const auto childUUID = UUID::gen();
    registerCollectionWithParents(childUUID, "child", {parentUUID});

    // Remove the child before its parent appears to check that no stale reverse-index entry
    // survives.
    deregisterCollection(childUUID);
    registerCollection(parentUUID, "parent");
    assertInbound(parentUUID, {});
}

TEST_F(CollectionCatalogForeignKeyTest, DropCollectionWithIncomingAndOutgoingReferences) {
    const auto parentUUID = UUID::gen();
    const auto childUUID = UUID::gen();
    // Use the acyclic chain childUUID -> parentUUID -> colUUID to cover both FK directions.
    registerCollectionWithParents(parentUUID, "parent", {colUUID});
    registerCollectionWithParents(childUUID, "child", {parentUUID});
    assertInbound(colUUID, {parentUUID});
    assertInbound(parentUUID, {childUUID});

    // Dropping the middle collection removes its outgoing edge but must preserve the child's
    // incoming edge.
    deregisterCollection(parentUUID);
    assertInbound(colUUID, {});
    ASSERT(catalog.lookupCollectionByUUID(opCtx.get(), childUUID));
    // Restore the middle UUID without outgoing constraints to isolate its surviving incoming edge.
    registerCollection(parentUUID, "parent");
    assertInbound(parentUUID, {childUUID});
}

TEST_F(CollectionCatalogForeignKeyTest, CatalogResetClearsAllReferences) {
    const auto missingParentUUID = UUID::gen();
    const auto childUUID = UUID::gen();
    // Cover references to both a registered parent and a parent that has never been registered.
    const auto childNss =
        registerCollectionWithParents(childUUID, "child", {colUUID, missingParentUUID});
    assertInbound(colUUID, {childUUID});

    catalog.deregisterAllCollectionsAndViews(getServiceContext());
    ASSERT_FALSE(catalog.lookupCollectionByUUID(opCtx.get(), colUUID));
    ASSERT_FALSE(catalog.lookupCollectionByUUID(opCtx.get(), childUUID));
    ASSERT_FALSE(catalog.lookupCollectionByNamespace(opCtx.get(), nss));
    ASSERT_FALSE(catalog.lookupCollectionByNamespace(opCtx.get(), childNss));
    ASSERT(catalog.range(nss.dbName()).empty());

    // Re-register both parent UUIDs to expose any stale reverse-index entries left by the reset.
    registerCollection(colUUID, nss.coll());
    registerCollection(missingParentUUID, "parent");
    assertInbound(colUUID, {});
    assertInbound(missingParentUUID, {});
}

class ForEachCollectionFromDbTest : public CatalogTestFixture {
public:
    void createTestData() {
        CollectionOptions emptyCollOptions;

        CollectionOptions tempCollOptions;
        tempCollOptions.temp = true;

        ASSERT_OK(storageInterface()->createCollection(
            operationContext(),
            NamespaceString::createNamespaceString_forTest("db", "coll1"),
            emptyCollOptions));
        ASSERT_OK(storageInterface()->createCollection(
            operationContext(),
            NamespaceString::createNamespaceString_forTest("db", "coll2"),
            tempCollOptions));
        ASSERT_OK(storageInterface()->createCollection(
            operationContext(),
            NamespaceString::createNamespaceString_forTest("db", "coll3"),
            tempCollOptions));
        ASSERT_OK(storageInterface()->createCollection(
            operationContext(),
            NamespaceString::createNamespaceString_forTest("db2", "coll4"),
            emptyCollOptions));
    }
};

TEST_F(ForEachCollectionFromDbTest, ForEachCollectionFromDb) {
    createTestData();
    auto opCtx = operationContext();

    {
        const DatabaseName dbName = DatabaseName::createDatabaseName_forTest(boost::none, "db");
        auto dbLock = std::make_unique<Lock::DBLock>(opCtx, dbName, MODE_IX);
        int numCollectionsTraversed = 0;
        catalog::forEachCollectionFromDb(opCtx, dbName, MODE_X, [&](const Collection* collection) {
            ASSERT_TRUE(shard_role_details::getLocker(opCtx)->isCollectionLockedForMode(
                collection->ns(), MODE_X));
            numCollectionsTraversed++;
            return true;
        });

        ASSERT_EQUALS(numCollectionsTraversed, 3);
    }

    {
        const DatabaseName dbName = DatabaseName::createDatabaseName_forTest(boost::none, "db2");
        auto dbLock = std::make_unique<Lock::DBLock>(opCtx, dbName, MODE_IX);
        int numCollectionsTraversed = 0;
        catalog::forEachCollectionFromDb(opCtx, dbName, MODE_IS, [&](const Collection* collection) {
            ASSERT_TRUE(shard_role_details::getLocker(opCtx)->isCollectionLockedForMode(
                collection->ns(), MODE_IS));
            numCollectionsTraversed++;
            return true;
        });

        ASSERT_EQUALS(numCollectionsTraversed, 1);
    }

    {
        const DatabaseName dbName = DatabaseName::createDatabaseName_forTest(boost::none, "db3");
        auto dbLock = std::make_unique<Lock::DBLock>(opCtx, dbName, MODE_IX);
        int numCollectionsTraversed = 0;
        catalog::forEachCollectionFromDb(opCtx, dbName, MODE_S, [&](const Collection* collection) {
            numCollectionsTraversed++;
            return true;
        });

        ASSERT_EQUALS(numCollectionsTraversed, 0);
    }
}

TEST_F(ForEachCollectionFromDbTest, ForEachCollectionFromDbWithPredicate) {
    createTestData();
    auto opCtx = operationContext();

    {
        const DatabaseName dbName = DatabaseName::createDatabaseName_forTest(boost::none, "db");
        auto dbLock = std::make_unique<Lock::DBLock>(opCtx, dbName, MODE_IX);
        int numCollectionsTraversed = 0;
        catalog::forEachCollectionFromDb(
            opCtx,
            dbName,
            MODE_X,
            [&](const Collection* collection) {
                ASSERT_TRUE(shard_role_details::getLocker(opCtx)->isCollectionLockedForMode(
                    collection->ns(), MODE_X));
                numCollectionsTraversed++;
                return true;
            },
            [&](const Collection* collection) {
                ASSERT_TRUE(shard_role_details::getLocker(opCtx)->isCollectionLockedForMode(
                    collection->ns(), MODE_NONE));
                return collection->getCollectionOptions().temp;
            });

        ASSERT_EQUALS(numCollectionsTraversed, 2);
    }

    {
        const DatabaseName dbName = DatabaseName::createDatabaseName_forTest(boost::none, "db");
        auto dbLock = std::make_unique<Lock::DBLock>(opCtx, dbName, MODE_IX);
        int numCollectionsTraversed = 0;
        catalog::forEachCollectionFromDb(
            opCtx,
            dbName,
            MODE_IX,
            [&](const Collection* collection) {
                ASSERT_TRUE(shard_role_details::getLocker(opCtx)->isCollectionLockedForMode(
                    collection->ns(), MODE_IX));
                numCollectionsTraversed++;
                return true;
            },
            [&](const Collection* collection) {
                ASSERT_TRUE(shard_role_details::getLocker(opCtx)->isCollectionLockedForMode(
                    collection->ns(), MODE_NONE));
                return !collection->getCollectionOptions().temp;
            });

        ASSERT_EQUALS(numCollectionsTraversed, 1);
    }
}

TEST_F(ForEachCollectionFromDbTest, ModifyAllCollectionsMatchingHandlesConcurrentClone) {
    auto opCtx = operationContext();
    auto originalNss = NamespaceString::createNamespaceString_forTest("db", "original");
    auto cloneNss = NamespaceString::createNamespaceString_forTest("db", "clone_of_original");

    // Start with a single temp collection.
    CollectionOptions tempCollOptions;
    tempCollOptions.temp = true;
    ASSERT_OK(storageInterface()->createCollection(opCtx, originalNss, tempCollOptions));

    // Simulate a concurrent clone: on the first callback invocation, create another temp
    // collection. modifyAllCollectionsMatching should re-iterate and modify it too.
    int numModified = 0;
    catalog::modifyAllCollectionsMatching(
        opCtx,
        [&](const Collection* collection) {
            if (collection->ns() == originalNss) {
                ASSERT_OK(storageInterface()->createCollection(opCtx, cloneNss, tempCollOptions));
            }
            auto acq =
                acquireCollection(opCtx,
                                  CollectionAcquisitionRequest::fromOpCtx(
                                      opCtx, collection->ns(), AcquisitionPrerequisites::kWrite),
                                  MODE_X);
            WriteUnitOfWork wuow(opCtx);
            CollectionWriter writer(opCtx, &acq);
            writer.getWritableCollection(opCtx)->setIsTemp(opCtx, false);
            wuow.commit();
            numModified++;
        },
        [&](const Collection* collection) { return collection->getCollectionOptions().temp; });

    // Both original collection and the clone should have been modified.
    ASSERT_EQUALS(numModified, 2);
    ASSERT(!CollectionCatalog::get(opCtx)
                ->lookupCollectionByNamespace(opCtx, originalNss)
                ->isTemporary());
    ASSERT(!CollectionCatalog::get(opCtx)
                ->lookupCollectionByNamespace(opCtx, cloneNss)
                ->isTemporary());
}

TEST_F(ForEachCollectionFromDbTest, ForEachCollectionInAllDbsIteratesAllDatabases) {
    createTestData();
    auto opCtx = operationContext();

    // forEachCollectionFromAllDbs should visit all 4 user-created collections.
    std::set<NamespaceString> visited;
    auto result =
        catalog::forEachCollectionFromAllDbs(opCtx, MODE_IS, [&](const Collection* collection) {
            visited.insert(collection->ns());
            return true;
        });

    ASSERT_TRUE(visited.contains(NamespaceString::createNamespaceString_forTest("db", "coll1")));
    ASSERT_TRUE(visited.contains(NamespaceString::createNamespaceString_forTest("db", "coll2")));
    ASSERT_TRUE(visited.contains(NamespaceString::createNamespaceString_forTest("db", "coll3")));
    ASSERT_TRUE(visited.contains(NamespaceString::createNamespaceString_forTest("db2", "coll4")));
    ASSERT_EQ(result, catalog::CollectionCatalogIterationResult::kSomeMatches);
}

TEST_F(ForEachCollectionFromDbTest, ForEachCollectionInAllDbsWithPredicate) {
    createTestData();
    auto opCtx = operationContext();

    // Only the 2 temp collections should be visited when using a predicate.
    std::set<NamespaceString> visited;
    auto result = catalog::forEachCollectionFromAllDbs(
        opCtx,
        MODE_X,
        [&](const Collection* collection) {
            visited.insert(collection->ns());
            return true;
        },
        [&](const Collection* collection) { return collection->getCollectionOptions().temp; });

    std::set<NamespaceString> expected{
        NamespaceString::createNamespaceString_forTest("db", "coll2"),
        NamespaceString::createNamespaceString_forTest("db", "coll3"),
    };
    ASSERT_EQ(visited, expected);
    ASSERT_EQ(result, catalog::CollectionCatalogIterationResult::kSomeMatches);
}

TEST_F(ForEachCollectionFromDbTest, ForEachCollectionInAllDbsPredicateNoMatch) {
    createTestData();
    auto opCtx = operationContext();

    // Use a predicate that matches nothing — expect kNoMatches and callback never called.
    int numCollectionsTraversed = 0;
    auto result = catalog::forEachCollectionFromAllDbs(
        opCtx,
        MODE_IS,
        [&](const Collection* collection) {
            numCollectionsTraversed++;
            return true;
        },
        [&](const Collection* collection) {
            return false;  // never matches
        });

    ASSERT_EQUALS(numCollectionsTraversed, 0);
    ASSERT_EQ(result, catalog::CollectionCatalogIterationResult::kNoMatches);
}

TEST_F(ForEachCollectionFromDbTest, ForEachCollectionInAllDbsStopsWhenCallbackReturnsFalse) {
    createTestData();
    auto opCtx = operationContext();

    // Callback returns false after first collection — iteration should stop.
    int numCollectionsTraversed = 0;
    catalog::forEachCollectionFromAllDbs(opCtx, MODE_IS, [&](const Collection* collection) {
        numCollectionsTraversed++;
        return false;  // stop after first
    });

    ASSERT_EQUALS(numCollectionsTraversed, 1);
}

TEST_F(ForEachCollectionFromDbTest, ForEachCollectionInAllDbsLockModes) {
    createTestData();
    auto opCtx = operationContext();

    // For each (collLockMode, expected dbLockMode) pair, verify that the DB is locked at the
    // derived mode (IS for shared modes, IX for intent-exclusive/exclusive modes).
    const std::vector<std::pair<LockMode, LockMode>> cases = {
        {MODE_IS, MODE_IS},
        {MODE_S, MODE_IS},
        {MODE_IX, MODE_IX},
        {MODE_X, MODE_IX},
    };

    for (auto [collMode, expectedDbMode] : cases) {
        catalog::forEachCollectionFromAllDbs(opCtx, collMode, [&](const Collection* collection) {
            ASSERT_TRUE(shard_role_details::getLocker(opCtx)->isDbLockedForMode(
                collection->ns().dbName(), expectedDbMode));
            ASSERT_TRUE(shard_role_details::getLocker(opCtx)->isCollectionLockedForMode(
                collection->ns(), collMode));
            return true;
        });
    }
}

/**
 * RAII type for operating at a timestamp. Will remove any timestamping when the object destructs.
 */
class OneOffRead {
public:
    OneOffRead(OperationContext* opCtx, const Timestamp& ts) : _opCtx(opCtx) {
        shard_role_details::getRecoveryUnit(_opCtx)->abandonSnapshot();
        if (ts.isNull()) {
            shard_role_details::getRecoveryUnit(_opCtx)->setTimestampReadSource(
                RecoveryUnit::ReadSource::kNoTimestamp);
        } else {
            shard_role_details::getRecoveryUnit(_opCtx)->setTimestampReadSource(
                RecoveryUnit::ReadSource::kProvided, ts);
        }
    }

    ~OneOffRead() {
        shard_role_details::getRecoveryUnit(_opCtx)->abandonSnapshot();
        shard_role_details::getRecoveryUnit(_opCtx)->setTimestampReadSource(
            RecoveryUnit::ReadSource::kNoTimestamp);
    }

private:
    OperationContext* _opCtx;
};

class CollectionCatalogTimestampTest : public ServiceContextMongoDTest {
public:
    // Disable table logging. When table logging is enabled, timestamps are discarded by WiredTiger.
    Options makeServiceContextOptions() override {
        return ServiceContextMongoDTest::makeServiceContextOptions().forceDisableTableLogging();
    }

    void setUp() override {
        ServiceContextMongoDTest::setUp();
        opCtx = makeOperationContext();
    }

    std::shared_ptr<const CollectionCatalog> catalog() {
        return CollectionCatalog::get(opCtx.get());
    }

    UUID createCollection(OperationContext* opCtx,
                          const NamespaceString& nss,
                          Timestamp timestamp,
                          bool allowMixedModeWrites = false,
                          CollectionOptions options = {}) {
        _setupDDLOperation(opCtx, timestamp);
        WriteUnitOfWork wuow(opCtx);
        UUID uuid =
            _createCollection(opCtx, nss, boost::none, allowMixedModeWrites, std::move(options));
        wuow.commit();
        return uuid;
    }

    void createCollectionWithUUID(OperationContext* opCtx,
                                  const NamespaceString& nss,
                                  Timestamp timestamp,
                                  UUID uuid,
                                  CollectionOptions options = {}) {
        _setupDDLOperation(opCtx, timestamp);
        WriteUnitOfWork wuow(opCtx);
        _createCollection(opCtx, nss, uuid, false, std::move(options));
        wuow.commit();
    }

    void createCollectionWithUUIDAndLeaveUncommitted(OperationContext* opCtx,
                                                     const NamespaceString& nss,
                                                     Timestamp timestamp,
                                                     UUID uuid,
                                                     boost::optional<WriteUnitOfWork>& wuow,
                                                     CollectionOptions options = {}) {
        _setupDDLOperation(opCtx, timestamp);
        wuow.emplace(opCtx);
        _createCollection(opCtx, nss, uuid, false, std::move(options));
    }

    void createCollectionWithUUIDAndCommitInNestedUnitOnly(OperationContext* opCtx,
                                                           const NamespaceString& nss,
                                                           Timestamp timestamp,
                                                           UUID uuid,
                                                           boost::optional<WriteUnitOfWork>& wuow) {
        _setupDDLOperation(opCtx, timestamp);
        wuow.emplace(opCtx);
        WriteUnitOfWork nestedWuow(opCtx);
        _createCollection(opCtx, nss, uuid, false);
        nestedWuow.commit();
    }

    void dropCollection(OperationContext* opCtx, const NamespaceString& nss, Timestamp timestamp) {
        _setupDDLOperation(opCtx, timestamp);
        WriteUnitOfWork wuow(opCtx);
        _dropCollection(opCtx, nss, timestamp);
        wuow.commit();
    }

    void dropCollectionAndLeaveUncommitted(OperationContext* opCtx,
                                           const NamespaceString& nss,
                                           Timestamp timestamp,
                                           boost::optional<WriteUnitOfWork>& wuow) {
        _setupDDLOperation(opCtx, timestamp);
        wuow.emplace(opCtx);
        _dropCollection(opCtx, nss, timestamp);
    }

    void writableCollectionAndLeaveUncommitted(OperationContext* opCtx,
                                               const NamespaceString& nss,
                                               Timestamp timestamp,
                                               boost::optional<WriteUnitOfWork>& wuow) {
        _setupDDLOperation(opCtx, timestamp);
        auto acq = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kWrite),
            MODE_X);
        wuow.emplace(opCtx);
        CollectionWriter collection(opCtx, &acq);
        ASSERT(collection.getWritableCollection(opCtx));
    }

    void renameCollectionAndLeaveUncommitted(OperationContext* opCtx,
                                             const NamespaceString& from,
                                             const NamespaceString& to,
                                             Timestamp timestamp,
                                             boost::optional<WriteUnitOfWork>& wuow) {
        _setupDDLOperation(opCtx, timestamp);
        wuow.emplace(opCtx);
        _renameCollection(opCtx, from, to, timestamp);
    }

    void recreateCollectionWithUUIDInCurrentWUOW(OperationContext* opCtx,
                                                 const NamespaceString& nss,
                                                 UUID uuid,
                                                 CollectionOptions options = {}) {
        _createCollection(opCtx, nss, uuid, false, std::move(options));
    }

    void rollbackAfterCatalogPrecommit(boost::optional<WriteUnitOfWork>& wuow) {
        shard_role_details::getRecoveryUnit(opCtx.get())
            ->registerPreCommitHook([](OperationContext*, boost::optional<Timestamp>) {
                throwWriteConflictException("Force rollback after catalog precommit");
            });
        ASSERT_THROWS(wuow->commit(), WriteConflictException);
    }

    void renameCollection(OperationContext* opCtx,
                          const NamespaceString& from,
                          const NamespaceString& to,
                          Timestamp timestamp) {
        _setupDDLOperation(opCtx, timestamp);
        WriteUnitOfWork wuow(opCtx);
        _renameCollection(opCtx, from, to, timestamp);
        wuow.commit();
    }

    void createIndex(OperationContext* opCtx,
                     const NamespaceString& nss,
                     BSONObj indexSpec,
                     Timestamp timestamp) {
        _setupDDLOperation(opCtx, timestamp);
        WriteUnitOfWork wuow(opCtx);
        _createIndex(opCtx, nss, indexSpec);
        wuow.commit();
    }

    void dropIndex(OperationContext* opCtx,
                   const NamespaceString& nss,
                   const std::string& indexName,
                   Timestamp timestamp) {
        _setupDDLOperation(opCtx, timestamp);
        WriteUnitOfWork wuow(opCtx);
        _dropIndex(opCtx, nss, indexName);
        wuow.commit();
    }

    void insertDocsWithArray(OperationContext* opCtx,
                             const NamespaceString& nss,
                             const std::vector<BSONObj>& docs,
                             Timestamp timestamp) {
        _setupDDLOperation(opCtx, timestamp);

        auto acq = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kWrite),
            MODE_X);
        auto coll = CollectionCatalog::get(opCtx)->lookupCollectionByNamespace(opCtx, nss);
        ASSERT(coll);
        CollectionPtr collPtr = CollectionPtr::CollectionPtr_UNSAFE(coll);

        WriteUnitOfWork wuow(opCtx);
        for (const auto& doc : docs) {
            ASSERT_OK(Helpers::insert(opCtx, collPtr, doc));
        }
        wuow.commit();
    }

    /**
     * Starts an index build, but leaves the build in progress rather than ready. Returns the
     * IndexBuildBlock performing the build, necessary to finish the build later via
     * finishIndexBuild below.
     */
    std::unique_ptr<IndexBuildBlock> createIndexWithoutFinishingBuild(OperationContext* opCtx,
                                                                      const NamespaceString& nss,
                                                                      BSONObj indexSpec,
                                                                      Timestamp createTimestamp) {
        _setupDDLOperation(opCtx, createTimestamp);

        auto acq = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kWrite),
            MODE_X);
        WriteUnitOfWork wuow(opCtx);
        CollectionWriter collection(opCtx, &acq);

        auto writableColl = collection.getWritableCollection(opCtx);
        auto storageEngine = getServiceContext()->getStorageEngine();

        // The lifetime of the collection returned by the lookup is guaranteed to be valid as
        // it's controlled by the test. The initialization is therefore safe.
        StatusWith<BSONObj> statusWithSpec = writableColl->getIndexCatalog()->prepareSpecForCreate(
            opCtx, CollectionPtr::CollectionPtr_UNSAFE(writableColl), indexSpec, boost::none);
        uassertStatusOK(statusWithSpec.getStatus());
        indexSpec = statusWithSpec.getValue();

        auto indexBuildBlock = std::make_unique<IndexBuildBlock>(
            writableColl->ns(), indexSpec, IndexBuildMethodEnum::kForeground, UUID::gen());
        IndexBuildInfo indexBuildInfo(indexSpec, *storageEngine, nss.dbName());
        uassertStatusOK(indexBuildBlock->init(opCtx,
                                              writableColl,
                                              indexBuildInfo,
                                              /*forRecovery=*/false));
        uassertStatusOK(indexBuildBlock->getWritableEntry(opCtx, writableColl)
                            ->accessMethod()
                            ->initializeAsEmpty());
        wuow.commit();

        return indexBuildBlock;
    }

    /**
     * Finishes an index build that was started by createIndexWithoutFinishingBuild.
     */
    void finishIndexBuild(OperationContext* opCtx,
                          const NamespaceString& nss,
                          std::unique_ptr<IndexBuildBlock> indexBuildBlock,
                          Timestamp readyTimestamp) {
        _setupDDLOperation(opCtx, readyTimestamp);

        auto acq = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kWrite),
            MODE_X);
        WriteUnitOfWork wuow(opCtx);
        CollectionWriter collection(opCtx, &acq);
        indexBuildBlock->success(opCtx, collection.getWritableCollection(opCtx));
        wuow.commit();
    }

    void concurrentCreateCollectionAndEstablishConsistentCollection(
        OperationContext* opCtx,
        const NamespaceString& nss,
        boost::optional<UUID> uuid,
        Timestamp timestamp,
        bool openSnapshotBeforeCommit,
        bool expectedExistence,
        int expectedNumIndexes,
        boost::optional<Timestamp> lookupTimestamp = boost::none) {
        NamespaceStringOrUUID readNssOrUUID = [&]() {
            if (uuid) {
                return NamespaceStringOrUUID(nss.dbName(), *uuid);
            } else {
                return NamespaceStringOrUUID(nss);
            }
        }();
        _concurrentDDLOperationAndEstablishConsistentCollection(
            opCtx,
            readNssOrUUID,
            timestamp,
            [this, &nss, &uuid](OperationContext* opCtx) { _createCollection(opCtx, nss, uuid); },
            openSnapshotBeforeCommit,
            lookupTimestamp,
            expectedExistence,
            expectedNumIndexes);
    }

    void concurrentCreateAndRunCatalogOperations(
        OperationContext* opCtx,
        const NamespaceString& nss,
        boost::optional<UUID> uuid,
        Timestamp timestamp,
        std::function<void(OperationContext* opCtx)> catalogOperations) {
        _concurrentDDLOperationAndCatalogQueries(
            opCtx,
            timestamp,
            [this, &nss, &uuid](OperationContext* opCtx) { _createCollection(opCtx, nss, uuid); },
            catalogOperations);
    }

    void concurrentCreateIndexAndRunCatalogOperations(
        OperationContext* opCtx,
        const NamespaceString& nss,
        BSONObj indexSpec,
        Timestamp timestamp,
        std::function<void(OperationContext* opCtx)> catalogOperations) {
        _concurrentDDLOperationAndCatalogQueries(
            opCtx,
            timestamp,
            [this, &nss, &indexSpec](OperationContext* opCtx) {
                _createIndex(opCtx, nss, indexSpec);
            },
            catalogOperations);
    }

    void concurrentDropCollectionAndEstablishConsistentCollection(
        OperationContext* opCtx,
        const NamespaceString& nss,
        const NamespaceStringOrUUID& readNssOrUUID,
        Timestamp timestamp,
        bool openSnapshotBeforeCommit,
        bool expectedExistence,
        int expectedNumIndexes,
        boost::optional<Timestamp> lookupTimestamp = boost::none) {
        _concurrentDDLOperationAndEstablishConsistentCollection(
            opCtx,
            readNssOrUUID,
            timestamp,
            [this, &nss, &timestamp](OperationContext* opCtx) {
                _dropCollection(opCtx, nss, timestamp);
            },
            openSnapshotBeforeCommit,
            lookupTimestamp,
            expectedExistence,
            expectedNumIndexes);
    }

    void concurrentDropAndRunCatalogOperations(
        OperationContext* opCtx,
        const NamespaceString& nss,
        Timestamp timestamp,
        std::function<void(OperationContext* opCtx)> catalogOperations) {
        _concurrentDDLOperationAndCatalogQueries(
            opCtx,
            timestamp,
            [this, &nss, &timestamp](OperationContext* opCtx) {
                _dropCollection(opCtx, nss, timestamp);
            },
            catalogOperations);
    }

    void concurrentRenameCollectionAndEstablishConsistentCollection(
        OperationContext* opCtx,
        const NamespaceString& from,
        const NamespaceString& to,
        const NamespaceStringOrUUID& lookupNssOrUUID,
        Timestamp timestamp,
        bool openSnapshotBeforeCommit,
        bool expectedExistence,
        int expectedNumIndexes,
        std::function<void()> verifyStateCallback = {},
        boost::optional<Timestamp> lookupTimestamp = boost::none) {
        _concurrentDDLOperationAndEstablishConsistentCollection(
            opCtx,
            lookupNssOrUUID,
            timestamp,
            [this, &from, &to, &timestamp](OperationContext* opCtx) {
                _renameCollection(opCtx, from, to, timestamp);
            },
            openSnapshotBeforeCommit,
            lookupTimestamp,
            expectedExistence,
            expectedNumIndexes,
            std::move(verifyStateCallback));
    }

    void concurrentRenameAndRunCatalogOperations(
        OperationContext* opCtx,
        const NamespaceString& from,
        const NamespaceString& to,
        Timestamp timestamp,
        std::function<void(OperationContext* opCtx)> catalogOperations) {
        _concurrentDDLOperationAndCatalogQueries(
            opCtx,
            timestamp,
            [this, &from, &to, &timestamp](OperationContext* opCtx) {
                _renameCollection(opCtx, from, to, timestamp);
            },
            catalogOperations);
    }

    void concurrentCreateIndexAndEstablishConsistentCollection(
        OperationContext* opCtx,
        const NamespaceString& nss,
        const NamespaceStringOrUUID& readNssOrUUID,
        BSONObj indexSpec,
        Timestamp timestamp,
        bool openSnapshotBeforeCommit,
        bool expectedExistence,
        int expectedNumIndexes,
        std::function<void(OperationContext*)> extraOpHook = {},
        boost::optional<Timestamp> lookupTimestamp = boost::none) {
        _concurrentDDLOperationAndEstablishConsistentCollection(
            opCtx,
            readNssOrUUID,
            timestamp,
            [this, &nss, &indexSpec, extraOpHook](OperationContext* opCtx) {
                _createIndex(opCtx, nss, indexSpec);
                if (extraOpHook) {
                    extraOpHook(opCtx);
                }
            },
            openSnapshotBeforeCommit,
            lookupTimestamp,
            expectedExistence,
            expectedNumIndexes);
    }

    void concurrentDropIndexAndEstablishConsistentCollection(
        OperationContext* opCtx,
        const NamespaceString& nss,
        const NamespaceStringOrUUID& readNssOrUUID,
        const std::string& indexName,
        Timestamp timestamp,
        bool openSnapshotBeforeCommit,
        bool expectedExistence,
        int expectedNumIndexes,
        std::function<void(OperationContext*)> extraOpHook = {},
        boost::optional<Timestamp> lookupTimestamp = boost::none) {
        _concurrentDDLOperationAndEstablishConsistentCollection(
            opCtx,
            readNssOrUUID,
            timestamp,
            [this, &nss, &indexName, extraOpHook](OperationContext* opCtx) {
                _dropIndex(opCtx, nss, indexName);
                if (extraOpHook) {
                    extraOpHook(opCtx);
                }
            },
            openSnapshotBeforeCommit,
            lookupTimestamp,
            expectedExistence,
            expectedNumIndexes);
    }

    void _concurrentMultikeyIndexBuildAndEstablishConsistentCollection(
        OperationContext* opCtx,
        const NamespaceString& nss,
        const NamespaceStringOrUUID& lookupNssOrUUID,
        BSONObj arrayDoc,
        BSONObj indexSpec,
        Timestamp insertDocsTs,
        Timestamp initBuildTs,
        Timestamp commitBuildTs,
        boost::optional<Timestamp> lookupTs,
        bool openSnapshotBeforeCommit,
        bool expectedExistence,
        int expectedNumIndexes) {
        insertDocsWithArray(opCtx, nss, {arrayDoc}, insertDocsTs);

        _setupDDLOperation(opCtx, initBuildTs);

        MultiIndexBlock multiIndexBlock;
        bool committed = false;
        ScopeGuard abortOnExit([&] {
            if (committed) {
                return;
            }
            auto acq = acquireCollection(opCtx,
                                         CollectionAcquisitionRequest::fromOpCtx(
                                             opCtx, nss, AcquisitionPrerequisites::kWrite),
                                         MODE_X);
            CollectionWriter collection(opCtx, &acq);
            multiIndexBlock.abortIndexBuild(opCtx, collection, MultiIndexBlock::kNoopOnCleanUpFn);
        });

        {
            auto acq = acquireCollection(opCtx,
                                         CollectionAcquisitionRequest::fromOpCtx(
                                             opCtx, nss, AcquisitionPrerequisites::kWrite),
                                         MODE_X);
            CollectionWriter collection(opCtx, &acq);
            auto storageEngine = getServiceContext()->getStorageEngine();
            auto specs =
                multiIndexBlock.init(opCtx,
                                     collection,
                                     {IndexBuildInfo(indexSpec, *storageEngine, nss.dbName())},
                                     MultiIndexBlock::kNoopOnInitFn,
                                     MultiIndexBlock::InitMode::SteadyState,
                                     boost::none);
            uassertStatusOK(specs.getStatus());
        }

        ASSERT_OK(multiIndexBlock.insertAllDocumentsInCollection(opCtx, nss));
        {
            auto acq = acquireCollection(opCtx,
                                         CollectionAcquisitionRequest::fromOpCtx(
                                             opCtx, nss, AcquisitionPrerequisites::kWrite),
                                         MODE_X);
            ASSERT_OK(multiIndexBlock.drainBackgroundWrites(
                opCtx,
                RecoveryUnit::ReadSource::kNoTimestamp,
                IndexBuildInterceptor::DrainYieldPolicy::kNoYield,
                IndexBuildInterceptor::DrainPhase::kFinal));
        }

        _concurrentDDLOperationAndEstablishConsistentCollection(
            opCtx,
            lookupNssOrUUID,
            commitBuildTs,
            [&multiIndexBlock, &nss, &committed](OperationContext* threadOpCtx) {
                auto acq =
                    acquireCollection(threadOpCtx,
                                      CollectionAcquisitionRequest::fromOpCtx(
                                          threadOpCtx, nss, AcquisitionPrerequisites::kWrite),
                                      MODE_X);
                CollectionWriter collection(threadOpCtx, &acq);
                uassertStatusOK(
                    multiIndexBlock.commit(threadOpCtx,
                                           collection.getWritableCollection(threadOpCtx),
                                           MultiIndexBlock::kNoopOnCreateEachFn,
                                           MultiIndexBlock::kNoopOnCommitFn));
                committed = true;
            },
            openSnapshotBeforeCommit,
            lookupTs,
            expectedExistence,
            expectedNumIndexes);

        abortOnExit.dismiss();
    }

protected:
    ServiceContext::UniqueOperationContext opCtx;

    /**
     * RAII class that runs a DDL operation on a background thread, with the ability to hang
     * before or after durable commit.
     */
    class ConcurrentDDL {
    public:
        template <typename Callable>
        ConcurrentDDL(ServiceContext* svcCtx, Timestamp timestamp, Callable&& ddlOperation) {
            _thread = stdx::thread(
                [this, svcCtx, timestamp, ddlOperation = std::forward<Callable>(ddlOperation)]() {
                    ThreadClient client(svcCtx->getService());
                    auto opCtx = client->makeOperationContext();
                    shard_role_details::getRecoveryUnit(opCtx.get())->setCommitTimestamp(timestamp);

                    WriteUnitOfWork wuow(opCtx.get());

                    // The onCommit handler must be registered prior to the DDL operation so it's
                    // executed before any onCommit handlers set up in the operation.
                    class ChangeForCatalogVisibility : public RecoveryUnit::Change {
                    public:
                        ChangeForCatalogVisibility(ConcurrentDDL* op) : _op(op) {}
                        void commit(OperationContext*, boost::optional<Timestamp>) noexcept final {
                            _op->_reachedCommit.emplaceValue();
                            _op->_unhangCommit.getFuture().get();
                        }
                        void rollback(OperationContext*) noexcept final {}
                        ConcurrentDDL* _op;
                    };
                    shard_role_details::getRecoveryUnit(opCtx.get())
                        ->registerChangeForCatalogVisibility(
                            std::make_unique<ChangeForCatalogVisibility>(this));

                    ddlOperation(opCtx.get());

                    // The preCommit handler must be registered after the DDL operation so it's
                    // executed after any preCommit hooks set up in the operation.
                    shard_role_details::getRecoveryUnit(opCtx.get())
                        ->registerPreCommitHook(
                            [this](OperationContext*, boost::optional<Timestamp>) {
                                _reachedPreCommit.emplaceValue();
                                _unhangPreCommit.getFuture().get();
                            });

                    wuow.commit();
                });
        }

        void hangAfterPreCommit() {
            _reachedPreCommit.getFuture().get();
        }

        void hangAfterCommit() {
            _unhangPreCommit.emplaceValue();
            _reachedCommit.getFuture().get();
        }

        ~ConcurrentDDL() {
            if (!_unhangPreCommit.getFuture().isReady()) {
                _unhangPreCommit.emplaceValue();
            }
            _unhangCommit.emplaceValue();
            _thread.join();
        }

    private:
        SharedPromise<void> _reachedPreCommit;
        SharedPromise<void> _unhangPreCommit;
        SharedPromise<void> _reachedCommit;
        SharedPromise<void> _unhangCommit;
        stdx::thread _thread;
    };

private:
    void _setupDDLOperation(OperationContext* opCtx, Timestamp timestamp) {
        RecoveryUnit* recoveryUnit = shard_role_details::getRecoveryUnit(opCtx);

        recoveryUnit->setTimestampReadSource(RecoveryUnit::ReadSource::kNoTimestamp);
        recoveryUnit->abandonSnapshot();

        if (!recoveryUnit->getCommitTimestamp().isNull()) {
            recoveryUnit->clearCommitTimestamp();
        }
        recoveryUnit->setCommitTimestamp(timestamp);
    }

    UUID _createCollection(OperationContext* opCtx,
                           const NamespaceString& nss,
                           boost::optional<UUID> uuid = boost::none,
                           bool allowMixedModeWrites = false,
                           CollectionOptions options = {}) {
        auto acq = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kWrite),
            MODE_IX);
        auto db = DatabaseHolder::get(opCtx)->openDb(opCtx, nss.dbName());
        ASSERT(db);

        if (uuid) {
            options.uuid.emplace(*uuid);
        } else {
            options.uuid.emplace(UUID::gen());
        }

        // Adds the collection to the durable catalog.
        auto storageEngine = getServiceContext()->getStorageEngine();
        const auto ident = storageEngine->generateNewCollectionIdent(nss.dbName());
        auto mdbCatalog = storageEngine->getMDBCatalog();
        const auto catalogId = mdbCatalog->reserveCatalogId(opCtx);
        auto rs = unittest::assertGet(
            durable_catalog::createCollection(opCtx, catalogId, nss, ident, options, mdbCatalog));
        auto catalogEntry = durable_catalog::getParsedCatalogEntry(opCtx, catalogId, mdbCatalog);
        ASSERT_EQUALS(catalogEntry->catalogId, catalogId);
        ASSERT_EQUALS(catalogEntry->ident, ident);

        auto metadata = catalogEntry->metadata;
        std::shared_ptr<Collection> ownedCollection =
            Collection::Factory::get(opCtx)->make(opCtx, nss, catalogId, metadata, std::move(rs));
        ownedCollection->init(opCtx);
        invariant(ownedCollection->getSharedDecorations());
        historicalIDTrackerAllowsMixedModeWrites(ownedCollection->getSharedDecorations())
            .store(allowMixedModeWrites);

        // Adds the collection to the in-memory catalog.
        CollectionCatalog::get(opCtx)->onCreateCollection(opCtx, std::move(ownedCollection));
        return *options.uuid;
    }

    void _dropCollection(OperationContext* opCtx, const NamespaceString& nss, Timestamp timestamp) {
        auto acq = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kWrite),
            MODE_X);
        CollectionWriter collection(opCtx, &acq);

        Collection* writableCollection = collection.getWritableCollection(opCtx);

        // Drop all remaining indexes before dropping the collection.
        std::vector<std::string> indexNames;
        writableCollection->getAllIndexes(&indexNames);
        for (const auto& indexName : indexNames) {
            IndexCatalog* indexCatalog = writableCollection->getIndexCatalog();
            auto writableEntry = indexCatalog->getWritableEntryByName(
                opCtx, indexName, IndexCatalog::InclusionPolicy::kReady);

            // This also adds the index ident to the drop-pending reaper.
            ASSERT_OK(indexCatalog->dropIndexEntry(opCtx, writableCollection, writableEntry));
        }

        // Add the collection ident to the drop-pending reaper.
        opCtx->getServiceContext()->getStorageEngine()->addDropPendingIdent(
            StorageEngine::OldestTimestamp{timestamp},
            collection->getRecordStore()->getSharedIdent());

        // Drops the collection from the durable catalog.
        auto storageEngine = getServiceContext()->getStorageEngine();
        uassertStatusOK(durable_catalog::dropCollection(
            opCtx, writableCollection->getCatalogId(), storageEngine->getMDBCatalog()));

        // Drops the collection from the in-memory catalog.
        CollectionCatalog::get(opCtx)->dropCollection(opCtx, writableCollection);
    }

    void _renameCollection(OperationContext* opCtx,
                           const NamespaceString& from,
                           const NamespaceString& to,
                           Timestamp timestamp) {
        invariant(from != to);

        auto acq = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest::fromOpCtx(opCtx, from, AcquisitionPrerequisites::kWrite),
            MODE_X);
        Lock::CollectionLock toLk(opCtx, to, MODE_X);

        // Drop the collection if it exists. This triggers the same behavior as renaming with
        // dropTarget=true.
        if (CollectionCatalog::get(opCtx)->lookupCollectionByNamespace(opCtx, to)) {
            _dropCollection(opCtx, to, timestamp);
        }

        CollectionWriter collection(opCtx, &acq);

        ASSERT_OK(collection.getWritableCollection(opCtx)->rename(opCtx, to, false));
        CollectionCatalog::get(opCtx)->onCollectionRename(
            opCtx, collection.getWritableCollection(opCtx), from);
    }

    void _createIndex(OperationContext* opCtx, const NamespaceString& nss, BSONObj indexSpec) {
        auto acq = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kWrite),
            MODE_X);
        CollectionWriter collection(opCtx, &acq);
        IndexBuildsCoordinator::createIndexesOnEmptyCollection(
            opCtx, collection, {indexSpec}, /*fromMigrate=*/false);
    }

    void _dropIndex(OperationContext* opCtx,
                    const NamespaceString& nss,
                    const std::string& indexName) {
        auto acq = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kWrite),
            MODE_X);

        CollectionWriter collection(opCtx, &acq);

        Collection* writableCollection = collection.getWritableCollection(opCtx);

        IndexCatalog* indexCatalog = writableCollection->getIndexCatalog();
        auto writableEntry = indexCatalog->getWritableEntryByName(
            opCtx, indexName, IndexCatalog::InclusionPolicy::kReady);

        // This also adds the index ident to the drop-pending reaper.
        ASSERT_OK(indexCatalog->dropIndexEntry(opCtx, writableCollection, writableEntry));
    }

    /**
     * Simulates performing a given ddlOperation concurrently with some passed in calls to the
     * collection catalog.
     *
     * The ddl operation willl stall right after writing to the durable catalog but before
     * updating the in-memory catalog.
     */
    template <typename Callable>
    void _concurrentDDLOperationAndCatalogQueries(
        OperationContext* opCtx,
        Timestamp timestamp,
        Callable&& ddlOperation,
        std::function<void(OperationContext* opCtx)> catalogOperations) {
        ConcurrentDDL ddl(getServiceContext(), timestamp, std::forward<Callable>(ddlOperation));
        ddl.hangAfterCommit();
        catalogOperations(opCtx);
    }

    /**
     * Simulates performing a given ddlOperation concurrently with an untimestamped openCollection
     * lookup.
     *
     * If openSnapshotBeforeCommit is true, the ddlOperation stalls right after the catalog places
     * the collection in _pendingCommitNamespaces but before writing to the durable catalog.
     * Otherwise, the ddlOperation stalls right after writing to the durable catalog but before
     * updating the in-memory catalog.
     */
    template <typename Callable>
    void _concurrentDDLOperationAndEstablishConsistentCollection(
        OperationContext* opCtx,
        const NamespaceStringOrUUID& nssOrUUID,
        Timestamp timestamp,
        Callable&& ddlOperation,
        bool openSnapshotBeforeCommit,
        boost::optional<Timestamp> lookupTimestamp,
        bool expectedExistence,
        int expectedNumIndexes,
        std::function<void()> verifyStateCallback = {}) {
        boost::optional<ConcurrentDDL> ddl;
        ddl.emplace(getServiceContext(), timestamp, std::forward<Callable>(ddlOperation));

        if (openSnapshotBeforeCommit) {
            ddl->hangAfterPreCommit();
        } else {
            ddl->hangAfterCommit();
        }

        // Perform the openCollection lookup.
        OneOffRead oor(opCtx, lookupTimestamp ? *lookupTimestamp : Timestamp());
        Lock::GlobalLock globalLock(opCtx, MODE_IS);
        // Stash the catalog so we may perform multiple lookups that will be in sync with our
        // snapshot
        CollectionCatalog::stash(opCtx, CollectionCatalog::get(opCtx));
        auto coll = CollectionCatalog::get(opCtx)->establishConsistentCollection(
            opCtx, nssOrUUID, lookupTimestamp);

        ddl.reset();

        auto catalog = CollectionCatalog::get(opCtx);
        auto mdbCatalog = MDBCatalog::get(opCtx);
        if (expectedExistence) {
            ASSERT(coll);

            NamespaceString nss = catalog->resolveNamespaceStringOrUUID(opCtx, nssOrUUID);

            ASSERT_EQ(coll->ns(), nss);
            // Check that lookup returns the same instance as openCollection above
            ASSERT_EQ(catalog->lookupCollectionByNamespace(opCtx, coll->ns()), coll.get());
            ASSERT_EQ(catalog->lookupCollectionByUUID(opCtx, coll->uuid()), coll.get());
            ASSERT_EQ(catalog->lookupNSSByUUID(opCtx, coll->uuid()), nss);
            ASSERT_EQ(coll->getIndexCatalog()->numIndexesTotal(), expectedNumIndexes);

            auto catalogEntry =
                durable_catalog::getParsedCatalogEntry(opCtx, coll->getCatalogId(), mdbCatalog);
            ASSERT(catalogEntry);
            ASSERT(coll->isMetadataEqual(catalogEntry->metadata->toBSON()));

            // Lookups from the catalog should return the newly opened collection.
            ASSERT_EQ(catalog->lookupCollectionByNamespace(opCtx, coll->ns()), coll.get());
            ASSERT_EQ(catalog->lookupCollectionByUUID(opCtx, coll->uuid()), coll.get());
        } else {
            ASSERT(!coll);
            if (nssOrUUID.isNamespaceString()) {
                auto catalogEntry =
                    durable_catalog::scanForCatalogEntryByNss(opCtx, nssOrUUID.nss(), mdbCatalog);
                ASSERT(!catalogEntry);

                // Lookups from the catalog should return the newly opened collection (in this case
                // nullptr).
                ASSERT_EQ(catalog->lookupCollectionByNamespace(opCtx, nssOrUUID.nss()), coll.get());
            } else {
                auto catalogEntry =
                    durable_catalog::scanForCatalogEntryByUUID(opCtx, nssOrUUID.uuid(), mdbCatalog);
                ASSERT(!catalogEntry);

                // Lookups from the catalog should return the newly opened collection (in this case
                // nullptr).
                ASSERT_EQ(catalog->lookupCollectionByUUID(opCtx, nssOrUUID.uuid()), coll.get());
            }
        }

        if (verifyStateCallback) {
            verifyStateCallback();
        }
    }
};

TEST_F(CollectionCatalogTimestampTest, MinimumValidSnapshot) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createXIndexTs = Timestamp(20, 20);
    const Timestamp createYIndexTs = Timestamp(30, 30);
    const Timestamp dropIndexTs = Timestamp(40, 40);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createXIndexTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "y_1"
                         << "key" << BSON("y" << 1)),
                createYIndexTs);

    auto coll = CollectionCatalog::get(opCtx.get())->lookupCollectionByNamespace(opCtx.get(), nss);
    ASSERT(coll);
    ASSERT_EQ(coll->getMinimumValidSnapshot(), createYIndexTs);

    dropIndex(opCtx.get(), nss, "x_1", dropIndexTs);
    dropIndex(opCtx.get(), nss, "y_1", dropIndexTs);

    // Fetch the latest collection instance without the indexes.
    coll = CollectionCatalog::get(opCtx.get())->lookupCollectionByNamespace(opCtx.get(), nss);
    ASSERT(coll);
    ASSERT_EQ(coll->getMinimumValidSnapshot(), dropIndexTs);
}

TEST_F(CollectionCatalogTimestampTest, MinimumValidSnapshotSetForCommitPendingCreate) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(20, 20);

    concurrentCreateAndRunCatalogOperations(
        opCtx.get(), nss, boost::none, createCollectionTs, [&](OperationContext* readOpCtx) {
            OneOffRead oor(readOpCtx, Timestamp());
            Lock::GlobalLock globalLock(readOpCtx, MODE_IS);

            auto coll = CollectionCatalog::get(readOpCtx)->establishConsistentCollection(
                readOpCtx, nss, boost::none);
            ASSERT(coll);

            auto minValid = coll->getMinimumValidSnapshot();
            ASSERT(minValid) << "A commit pending collection must have its minimum valid snapshot.";
            ASSERT_EQ(*minValid, createCollectionTs);
        });
}

TEST_F(CollectionCatalogTimestampTest, MinimumValidSnapshotBumpedForCommitPendingClone) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createIndexTs = Timestamp(20, 20);

    createCollection(opCtx.get(), nss, createCollectionTs);

    concurrentCreateIndexAndRunCatalogOperations(
        opCtx.get(),
        nss,
        BSON("v" << 2 << "name"
                 << "x_1"
                 << "key" << BSON("x" << 1)),
        createIndexTs,
        [&](OperationContext* readOpCtx) {
            OneOffRead oor(readOpCtx, Timestamp());
            Lock::GlobalLock globalLock(readOpCtx, MODE_IS);

            auto coll = CollectionCatalog::get(readOpCtx)->establishConsistentCollection(
                readOpCtx, nss, boost::none);
            ASSERT(coll);

            auto minValid = coll->getMinimumValidSnapshot();
            ASSERT(minValid) << "Pending collection must have a minimum valid snapshot.";
            ASSERT_EQ(*minValid, createIndexTs)
                << "Pending clone's minimum valid snapshot must equal the current DDL commit "
                   "timestamp, not the previous DDL timestamp inherited from the source.";
        });
}

TEST_F(CollectionCatalogTimestampTest, OpenCollectionBeforeCreateTimestamp) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);

    createCollection(opCtx.get(), nss, createCollectionTs);

    // Try to open the collection before it was created.
    const Timestamp readTimestamp(5, 5);
    Lock::GlobalLock globalLock(opCtx.get(), MODE_IS);
    OneOffRead oor(opCtx.get(), readTimestamp);
    auto coll = CollectionCatalog::get(opCtx.get())
                    ->establishConsistentCollection(opCtx.get(), nss, readTimestamp);
    ASSERT(!coll);

    // Lookups from the catalog should return the newly opened collection (in this case nullptr).
    ASSERT_EQ(CollectionCatalog::get(opCtx.get())->lookupCollectionByNamespace(opCtx.get(), nss),
              coll.get());
}

TEST_F(CollectionCatalogTimestampTest, OpenEarlierCollection) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createIndexTs = Timestamp(20, 20);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createIndexTs);

    // Open an instance of the collection before the index was created.
    const Timestamp readTimestamp(15, 15);
    OneOffRead oor(opCtx.get(), readTimestamp);
    Lock::GlobalLock globalLock(opCtx.get(), MODE_IS);
    auto coll = CollectionCatalog::get(opCtx.get())
                    ->establishConsistentCollection(opCtx.get(), nss, readTimestamp);
    ASSERT(coll);
    ASSERT_EQ(0, coll->getIndexCatalog()->numIndexesTotal());

    // Verify that the CollectionCatalog returns the latest collection with the index present. This
    // has to be done in an alternative client as we already have an open snapshot from an earlier
    // point-in-time above.
    auto newClient = opCtx->getServiceContext()->getService()->makeClient("AlternativeClient");
    AlternativeClientRegion acr(newClient);
    auto newOpCtx = cc().makeOperationContext();
    auto latestColl =
        CollectionCatalog::get(newOpCtx.get())->lookupCollectionByNamespace(newOpCtx.get(), nss);
    ASSERT(latestColl);
    ASSERT_EQ(1, latestColl->getIndexCatalog()->numIndexesTotal());

    // Ensure the idents are shared between the collection instances.
    ASSERT_NE(coll.get(), latestColl);
    ASSERT_EQ(coll->getSharedIdent(), latestColl->getSharedIdent());
}

TEST_F(CollectionCatalogTimestampTest, OpenEarlierCollectionWithIndex) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createXIndexTs = Timestamp(20, 20);
    const Timestamp createYIndexTs = Timestamp(30, 30);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createXIndexTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "y_1"
                         << "key" << BSON("y" << 1)),
                createYIndexTs);

    const auto* indexUsageTracker = AggregatedIndexUsageTracker::get(getServiceContext());
    const auto indexCount = indexUsageTracker->getCount();

    {
        // Open an instance of the collection when only one of the two indexes was present.
        const Timestamp readTimestamp(25, 25);
        OneOffRead oor(opCtx.get(), readTimestamp);
        Lock::GlobalLock globalLock(opCtx.get(), MODE_IS);
        auto coll = CollectionCatalog::get(opCtx.get())
                        ->establishConsistentCollection(opCtx.get(), nss, readTimestamp);
        ASSERT(coll);
        ASSERT_EQ(1, coll->getIndexCatalog()->numIndexesTotal());

        // Verify that the CollectionCatalog returns the latest collection. This has to be done in
        // an alternative client because an earlier point-in-time snapshot is already open.
        auto newClient = opCtx->getServiceContext()->getService()->makeClient("AlternativeClient");
        AlternativeClientRegion acr(newClient);
        auto newOpCtx = cc().makeOperationContext();
        auto latestColl = CollectionCatalog::get(newOpCtx.get())
                              ->lookupCollectionByNamespace(newOpCtx.get(), nss);
        ASSERT(latestColl);
        ASSERT_EQ(2, latestColl->getIndexCatalog()->numIndexesTotal());

        // Ensure the idents are shared between the collection and index instances.
        ASSERT_NE(coll.get(), latestColl);
        ASSERT_EQ(coll->getSharedIdent(), latestColl->getSharedIdent());

        auto indexEntryPast = coll->getIndexCatalog()->findIndexByName(opCtx.get(), "x_1");
        auto indexEntryLatest =
            latestColl->getIndexCatalog()->findIndexByName(newOpCtx.get(), "x_1");
        ASSERT_BSONOBJ_EQ(indexEntryPast->descriptor()->infoObj(),
                          indexEntryLatest->descriptor()->infoObj());
        ASSERT_EQ(indexEntryPast->getSharedIdent(), indexEntryLatest->getSharedIdent());

        ASSERT_EQ(indexCount, indexUsageTracker->getCount());
    }
    ASSERT_EQ(indexCount, indexUsageTracker->getCount());
}

TEST_F(CollectionCatalogTimestampTest, OpenLatestCollectionWithIndex) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createXIndexTs = Timestamp(20, 20);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createXIndexTs);

    // Setting the read timestamp to the last DDL operation on the collection returns the latest
    // collection.
    const Timestamp readTimestamp(20, 20);
    OneOffRead oor(opCtx.get(), readTimestamp);
    Lock::GlobalLock globalLock(opCtx.get(), MODE_IS);
    auto coll = CollectionCatalog::get(opCtx.get())
                    ->establishConsistentCollection(opCtx.get(), nss, readTimestamp);
    ASSERT(coll);

    // Verify that the CollectionCatalog returns the latest collection.
    auto currentColl =
        CollectionCatalog::get(opCtx.get())->lookupCollectionByNamespace(opCtx.get(), nss);
    ASSERT_EQ(coll.get(), currentColl);

    // Ensure the idents are shared between the collection and index instances.
    ASSERT_EQ(coll->getSharedIdent(), currentColl->getSharedIdent());

    auto indexEntry = coll->getIndexCatalog()->findIndexByName(opCtx.get(), "x_1");
    auto indexEntryCurrent = currentColl->getIndexCatalog()->findIndexByName(opCtx.get(), "x_1");
    ASSERT_BSONOBJ_EQ(indexEntry->descriptor()->infoObj(),
                      indexEntryCurrent->descriptor()->infoObj());
    ASSERT_EQ(indexEntry->getSharedIdent(), indexEntryCurrent->getSharedIdent());
}

TEST_F(CollectionCatalogTimestampTest, OpenEarlierCollectionWithDropPendingIndex) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createIndexTs = Timestamp(20, 20);
    const Timestamp dropIndexTs = Timestamp(30, 30);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createIndexTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "y_1"
                         << "key" << BSON("y" << 1)),
                createIndexTs);

    // Maintain a shared_ptr to "x_1", so it's not expired in drop pending map, but not for "y_1".
    std::shared_ptr<const IndexCatalogEntry> index;
    {
        auto latestColl =
            CollectionCatalog::get(opCtx.get())->lookupCollectionByNamespace(opCtx.get(), nss);
        auto entry = latestColl->getIndexCatalog()->findIndexByName(opCtx.get(), "x_1");
        index = entry->shared_from_this();
    }

    dropIndex(opCtx.get(), nss, "x_1", dropIndexTs);
    dropIndex(opCtx.get(), nss, "y_1", dropIndexTs);

    // Open the collection while both indexes were present.
    const Timestamp readTimestamp(20, 20);
    OneOffRead oor(opCtx.get(), readTimestamp);
    Lock::GlobalLock globalLock(opCtx.get(), MODE_IS);
    auto coll = CollectionCatalog::get(opCtx.get())
                    ->establishConsistentCollection(opCtx.get(), nss, readTimestamp);
    ASSERT(coll);
    ASSERT_EQ(coll->getIndexCatalog()->numIndexesReady(), 2);

    // Collection is not shared from the latest instance. This has to be done in an  alternative
    // client as we already have an open snapshot from an earlier point-in-time above.
    auto newClient = opCtx->getServiceContext()->getService()->makeClient("AlternativeClient");
    AlternativeClientRegion acr(newClient);
    auto newOpCtx = cc().makeOperationContext();
    auto latestColl =
        CollectionCatalog::get(newOpCtx.get())->lookupCollectionByNamespace(newOpCtx.get(), nss);
    ASSERT_NE(coll.get(), latestColl);

    auto indexEntryX = coll->getIndexCatalog()->findIndexByName(opCtx.get(), "x_1");
    auto indexEntryY = coll->getIndexCatalog()->findIndexByName(opCtx.get(), "y_1");

    auto indexEntryXIdent = indexEntryX->getSharedIdent();
    auto indexEntryYIdent = indexEntryY->getSharedIdent();

    // Check use_count(). 2 in the unit test, 1 in the opened collection.
    ASSERT_EQ(3, indexEntryXIdent.use_count());

    // Check use_count(). 1 in the unit test, 1 in the opened collection.
    ASSERT_EQ(2, indexEntryYIdent.use_count());

    // Verify that "x_1"'s ident was retrieved from the drop pending map for the opened collection.
    ASSERT_EQ(index->getSharedIdent(), indexEntryXIdent);
}

TEST_F(CollectionCatalogTimestampTest,
       OpenEarlierCollectionWithDropPendingIndexDoesNotCrashWhenCheckingMultikey) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");

    const std::string xIndexName{"x_1"};
    const std::string yIndexName{"y_1"};
    const std::string zIndexName{"z_1"};

    const Timestamp createCollectionTs = Timestamp(10, 10);

    const Timestamp createXIndexTs = Timestamp(20, 20);
    const Timestamp createYIndexTs = Timestamp(21, 21);
    const Timestamp createZIndexTs = Timestamp(22, 22);

    const Timestamp dropYIndexTs = Timestamp(30, 30);
    const Timestamp tsBetweenDroppingYAndZ = Timestamp(31, 31);
    const Timestamp dropZIndexTs = Timestamp(33, 33);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name" << xIndexName << "key" << BSON("x" << 1)),
                createXIndexTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name" << yIndexName << "key" << BSON("y" << 1)),
                createYIndexTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name" << zIndexName << "key" << BSON("z" << 1)),
                createZIndexTs);

    // Maintain a shared_ptr to "z_1", so it's not expired in drop pending map. This is required so
    // that this index entry's ident will be re-used when openCollection is called.
    std::shared_ptr<const IndexCatalogEntry> index = [&] {
        auto latestColl =
            CollectionCatalog::get(opCtx.get())->lookupCollectionByNamespace(opCtx.get(), nss);
        auto entry = latestColl->getIndexCatalog()->findIndexByName(opCtx.get(), zIndexName);
        return entry->shared_from_this();
    }();

    dropIndex(opCtx.get(), nss, yIndexName, dropYIndexTs);
    dropIndex(opCtx.get(), nss, zIndexName, dropZIndexTs);

    // Open the collection after the first index drop but before the second. This ensures we get a
    // version of the collection whose indexes are {x, z} in the durable catalog, while the
    // metadata for the in-memory latest collection contains indexes {x, {}, {}} (where {}
    // corresponds to a default-constructed object). The index catalog entry for the z index will be
    // contained in the drop pending reaper. So the CollectionImpl object created by openCollection
    // will reuse index idents for indexes x and z.
    //
    // This test originally reproduced a bug where:
    //     * The index catalog entry object for z contained an _indexOffset of 2, because of its
    //       location in the latest catalog entry's metadata.indexes array
    //     * openCollection would re-use the index catalog entry for z (with _indexOffset=2), but
    //       it would store this entry at position 1 in its metadata.indexes array
    //     * Something would try to check if the index was multikey, and it would use the offset of
    //       2 contained in the IndexCatalogEntry, but this was incorrect for the CollectionImpl
    //       object, so it would fire an invariant.
    const Timestamp readTimestamp = tsBetweenDroppingYAndZ;
    OneOffRead oor(opCtx.get(), readTimestamp);
    Lock::GlobalLock globalLock(opCtx.get(), MODE_IS);
    auto coll = CollectionCatalog::get(opCtx.get())
                    ->establishConsistentCollection(opCtx.get(), nss, readTimestamp);
    ASSERT(coll);
    ASSERT_EQ(coll->getIndexCatalog()->numIndexesReady(), 2);

    // Collection is not shared from the latest instance. This has to be done in an  alternative
    // client as we already have an open snapshot from an earlier point-in-time above.
    auto newClient = opCtx->getServiceContext()->getService()->makeClient("AlternativeClient");
    AlternativeClientRegion acr(newClient);
    auto newOpCtx = cc().makeOperationContext();
    auto latestColl =
        CollectionCatalog::get(newOpCtx.get())->lookupCollectionByNamespace(newOpCtx.get(), nss);

    ASSERT_NE(coll.get(), latestColl);

    auto indexEntryZ = coll->getIndexCatalog()->findIndexByName(opCtx.get(), zIndexName);
    auto indexEntryZIsMultikey = indexEntryZ->isMultikey(newOpCtx.get(), CollectionPtr(coll));

    ASSERT_FALSE(indexEntryZIsMultikey);
}

TEST_F(CollectionCatalogTimestampTest, OpenEarlierAlreadyDropPendingCollection) {
    const NamespaceString firstNss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString secondNss = NamespaceString::createNamespaceString_forTest("c.d");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp dropCollectionTs = Timestamp(30, 30);

    createCollection(opCtx.get(), firstNss, createCollectionTs);
    createCollection(opCtx.get(), secondNss, createCollectionTs);

    // Maintain a shared_ptr to the catalog so that collection "a.b" isn't expired in the drop
    // pending map after we drop the collections.
    auto catalog = CollectionCatalog::get(opCtx.get());
    auto coll = catalog->lookupCollectionByNamespace(opCtx.get(), firstNss);
    ASSERT(coll);

    // Make the collections drop pending.
    dropCollection(opCtx.get(), firstNss, dropCollectionTs);
    dropCollection(opCtx.get(), secondNss, dropCollectionTs);

    // Set the read timestamp to be before the drop timestamp.
    const Timestamp readTimestamp(20, 20);

    {
        OneOffRead oor(opCtx.get(), readTimestamp);

        // Open "a.b", which is not expired in the drop pending map.
        Lock::GlobalLock globalLock(opCtx.get(), MODE_IS);
        auto openedColl = CollectionCatalog::get(opCtx.get())
                              ->establishConsistentCollection(opCtx.get(), firstNss, readTimestamp);
        ASSERT(openedColl);
        ASSERT_EQ(
            CollectionCatalog::get(opCtx.get())->lookupCollectionByNamespace(opCtx.get(), firstNss),
            openedColl.get());

        // Release the consistent collection reference so we can advance the snapshot.
        auto ptr = openedColl.get();
        openedColl = ConsistentCollection{};
        shard_role_details::getRecoveryUnit(opCtx.get())->abandonSnapshot();

        // Once snapshot is abandoned, openedColl has been released so it should not match the
        // collection lookup.
        ASSERT_NE(
            CollectionCatalog::get(opCtx.get())->lookupCollectionByNamespace(opCtx.get(), firstNss),
            ptr);
    }

    {
        OneOffRead oor(opCtx.get(), readTimestamp);

        // Open "c.d" which is expired in the drop pending map.
        Lock::GlobalLock globalLock(opCtx.get(), MODE_IS);

        // Before openCollection, looking up the collection returns null.
        ASSERT(!CollectionCatalog::get(opCtx.get())
                    ->lookupCollectionByNamespace(opCtx.get(), secondNss));
        auto openedColl =
            CollectionCatalog::get(opCtx.get())
                ->establishConsistentCollection(opCtx.get(), secondNss, readTimestamp);
        ASSERT(openedColl);
        ASSERT_EQ(CollectionCatalog::get(opCtx.get())
                      ->lookupCollectionByNamespace(opCtx.get(), secondNss),
                  openedColl.get());
    }
}

TEST_F(CollectionCatalogTimestampTest, OpenNewCollectionUsingDropPendingCollectionSharedState) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createIndexTs = Timestamp(20, 20);
    const Timestamp dropCollectionTs = Timestamp(30, 30);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createIndexTs);

    // Maintain a shared_ptr to the catalog so that the collection "a.b" isn't expired in the drop
    // pending map after we drop it.
    auto catalog = CollectionCatalog::get(opCtx.get());
    auto coll = catalog->lookupCollectionByNamespace(opCtx.get(), nss);

    ASSERT(coll);
    ASSERT_EQ(coll->getMinimumValidSnapshot(), createIndexTs);

    // Make the collection drop pending.
    dropCollection(opCtx.get(), nss, dropCollectionTs);

    // Open the collection before the index was created. The drop pending collection is incompatible
    // as it has an index entry. But we can still use the drop pending collections shared state to
    // instantiate a new collection.
    const Timestamp readTimestamp(10, 10);
    OneOffRead oor(opCtx.get(), readTimestamp);

    Lock::GlobalLock globalLock(opCtx.get(), MODE_IS);
    auto openedColl = CollectionCatalog::get(opCtx.get())
                          ->establishConsistentCollection(opCtx.get(), nss, readTimestamp);
    ASSERT(openedColl);
    ASSERT_NE(coll, openedColl.get());
    // Ensure the idents are shared between the opened collection and the drop pending collection.
    ASSERT_EQ(coll->getSharedIdent(), openedColl->getSharedIdent());
}

TEST_F(CollectionCatalogTimestampTest, CollectionLifetimeTiedToStorageTransactionLifetime) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createIndexTs = Timestamp(20, 20);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createIndexTs);

    const Timestamp readTimestamp(15, 15);

    {
        // Test that the collection is released when the storage snapshot is abandoned.
        OneOffRead oor(opCtx.get(), readTimestamp);
        Lock::GlobalLock globalLock(opCtx.get(), MODE_IS);

        {
            auto coll = CollectionCatalog::get(opCtx.get())
                            ->establishConsistentCollection(opCtx.get(), nss, readTimestamp);
            ASSERT(coll);

            std::shared_ptr<const Collection> fetchedColl =
                OpenedCollections::get(opCtx.get()).lookupByNamespace(nss).value();
            ASSERT(fetchedColl);
            ASSERT_EQ(coll.get(), fetchedColl.get());
            ASSERT_EQ(coll->getSharedIdent(), fetchedColl->getSharedIdent());
        }
        shard_role_details::getRecoveryUnit(opCtx.get())->abandonSnapshot();
        ASSERT(!OpenedCollections::get(opCtx.get()).lookupByNamespace(nss));
    }

    {
        // Test that the collection is released when the storage snapshot is committed.
        OneOffRead oor(opCtx.get(), readTimestamp);
        Lock::GlobalLock globalLock(opCtx.get(), MODE_IS);

        auto coll = CollectionCatalog::get(opCtx.get())
                        ->establishConsistentCollection(opCtx.get(), nss, readTimestamp);
        ASSERT(coll);

        WriteUnitOfWork wuow(opCtx.get());

        std::shared_ptr<const Collection> fetchedColl =
            OpenedCollections::get(opCtx.get()).lookupByNamespace(nss).value();
        ASSERT(fetchedColl);
        ASSERT_EQ(coll.get(), fetchedColl.get());
        ASSERT_EQ(coll->getSharedIdent(), fetchedColl->getSharedIdent());

        coll = ConsistentCollection{};

        wuow.commit();
        ASSERT(!OpenedCollections::get(opCtx.get()).lookupByNamespace(nss));

        shard_role_details::getRecoveryUnit(opCtx.get())->abandonSnapshot();
        ASSERT(!OpenedCollections::get(opCtx.get()).lookupByNamespace(nss));
    }

    {
        // Test that the collection is released when the storage snapshot is aborted.
        OneOffRead oor(opCtx.get(), readTimestamp);
        Lock::GlobalLock globalLock(opCtx.get(), MODE_IS);

        auto coll = CollectionCatalog::get(opCtx.get())
                        ->establishConsistentCollection(opCtx.get(), nss, readTimestamp);
        ASSERT(coll);

        boost::optional<WriteUnitOfWork> wuow(opCtx.get());

        std::shared_ptr<const Collection> fetchedColl =
            OpenedCollections::get(opCtx.get()).lookupByNamespace(nss).value();
        ASSERT(fetchedColl);
        ASSERT_EQ(coll.get(), fetchedColl.get());
        ASSERT_EQ(coll->getSharedIdent(), fetchedColl->getSharedIdent());

        coll = ConsistentCollection{};

        // The storage snapshot is aborted when the WriteUnitOfWork destructor runs.
        wuow.reset();
        ASSERT(!OpenedCollections::get(opCtx.get()).lookupByNamespace(nss));

        shard_role_details::getRecoveryUnit(opCtx.get())->abandonSnapshot();
        ASSERT(!OpenedCollections::get(opCtx.get()).lookupByNamespace(nss));
    }
}

// TODO(SERVER-136424): Re-enable tests after fixing replicated fast count issue.
#if 0
TEST_F(CollectionCatalogTimestampTest, OpenCollectionAlwaysForDebugBuilds) {
    if constexpr (!kDebugBuild) {
        return;
    }

    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);

    createCollection(opCtx.get(), nss, createCollectionTs);

    {
        const Timestamp readTimestamp(20, 20);
        OneOffRead oor(opCtx.get(), readTimestamp);
        Lock::GlobalLock globalLock(opCtx.get(), MODE_IS);

        auto coll = CollectionCatalog::get(opCtx.get())
                        ->establishConsistentCollection(opCtx.get(), nss, readTimestamp);
        ASSERT(coll);

        const auto& openedColls = OpenedCollections::get(opCtx.get());
        auto openedColl = openedColls.lookupByNamespace(nss);
        ASSERT_EQ(openedColl->get(), coll.get());
    }

    const auto& openedColls = OpenedCollections::get(opCtx.get());
    ASSERT_FALSE(openedColls.lookupByNamespace(nss));
}

#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer) || \
    __has_feature(memory_sanitizer)
TEST_F(CollectionCatalogTimestampTest, OpenCollectionAlwaysForSanitizerBuilds) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);

    createCollection(opCtx.get(), nss, createCollectionTs);

    {
        const Timestamp readTimestamp(20, 20);
        OneOffRead oor(opCtx.get(), readTimestamp);
        Lock::GlobalLock globalLock(opCtx.get(), MODE_IS);

        auto coll = CollectionCatalog::get(opCtx.get())
                        ->establishConsistentCollection(opCtx.get(), nss, readTimestamp);
        ASSERT(coll);

        const auto& openedColls = OpenedCollections::get(opCtx.get());
        auto openedColl = openedColls.lookupByNamespace(nss);
        ASSERT_EQ(openedColl->get(), coll.get());
    }

    const auto& openedColls = OpenedCollections::get(opCtx.get());
    ASSERT_FALSE(openedColls.lookupByNamespace(nss));
}
#endif
#endif

TEST_F(CollectionCatalogTimestampTest, EstablishConsistentCollectionReadYourWrites) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const UUID expectedUUID = UUID::gen();

    boost::optional<WriteUnitOfWork> wuow;
    createCollectionWithUUIDAndLeaveUncommitted(
        opCtx.get(), nss, createCollectionTs, expectedUUID, wuow);

    auto coll =
        CollectionCatalog::get(opCtx.get())
            ->establishConsistentCollection(opCtx.get(), nss, /*readTimestamp=*/boost::none);
    ASSERT(coll);
    ASSERT_EQ(expectedUUID, coll->uuid());

    wuow->commit();
}

TEST_F(CollectionCatalogTimestampTest, EstablishConsistentCollectionReadYourWritesChildWUOW) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const UUID expectedUUID = UUID::gen();

    boost::optional<WriteUnitOfWork> wuow;
    createCollectionWithUUIDAndCommitInNestedUnitOnly(
        opCtx.get(), nss, createCollectionTs, expectedUUID, wuow);

    auto coll =
        CollectionCatalog::get(opCtx.get())
            ->establishConsistentCollection(opCtx.get(), nss, /*readTimestamp=*/boost::none);
    ASSERT(coll);
    ASSERT_EQ(expectedUUID, coll->uuid());

    wuow->commit();
}

// Regression test for SERVER-108988:
// (1) Operation 1 starts a WriteUnitOfWork.
// (2) Operation 1 starts a nested WriteUnitOfWork, creates a collection and commits it.
//     (Note that this does not really commit until the toplevel WriteUnitOfWork commits.)
// (3) Concurrently, operation 2 is committing that same collection.
// (4) Operation 1 tries to read the collection using EstablishConsistentCollection.
//
// In this scenario, (4) should read the instance of the collection created by (2), as we provide
// "read your writes" consistency, even though Operation 1 ultimately fails to commit.
TEST_F(CollectionCatalogTimestampTest,
       EstablishConsistentCollectionReadYourWritesChildWUOWWithWriteConflict) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);

    concurrentCreateAndRunCatalogOperations(
        opCtx.get(), nss, UUID::gen(), createCollectionTs, [&](OperationContext* opCtx) {
            const UUID expectedUUID = UUID::gen();

            // Create the collection in a nested WriteUnitOfWork, so it's not yet committed
            boost::optional<WriteUnitOfWork> wuow;
            createCollectionWithUUIDAndCommitInNestedUnitOnly(
                opCtx, nss, createCollectionTs, expectedUUID, wuow);

            // Establish the collection and assert we get the one we just created in the child
            // WriteUnitOfWork (not the one which is being concurrently committed)
            auto coll = CollectionCatalog::get(opCtx)->establishConsistentCollection(
                opCtx, nss, /*readTimestamp=*/boost::none);
            ASSERT(coll);
            ASSERT_EQ(expectedUUID, coll->uuid());

            // The concurrent operation is already committing that namespace, so we fail to commit.
            ASSERT_THROWS(wuow->commit(), WriteConflictException);
        });
}

/**
 * Validates the possibility to replace a collection with a view within a single WriteUnitOfWork.
 * TODO(SERVER-114573): Remove this which is only needed for viewless timeseries downgrade.
 */
TEST_F(CollectionCatalogTimestampTest, DropCollectionAndCreateViewOnSameNSS) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString viewOnNs = NamespaceString::createNamespaceString_forTest("a.target");

    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp dropCollectionTs = Timestamp(20, 20);

    AutoGetDb autoDb(opCtx.get(), nss.dbName(), MODE_X);
    autoDb.ensureDbExists(opCtx.get())->createSystemDotViewsIfNecessary(opCtx.get());
    createCollection(opCtx.get(), nss, createCollectionTs);

    // Start a thread that will drop the collection & create the view on a single WriteUnitOfWork;
    // we hang it at certain points to verify the visiblity of the catalog changes.
    SharedPromise<void> updatedCatalogInWuowAndReadyToCommit;
    SharedPromise<void> commitWuow;

    stdx::thread t([&, svcCtx = getServiceContext()] {
        ThreadClient client(svcCtx->getService());
        auto newOpCtx = client->makeOperationContext();

        boost::optional<WriteUnitOfWork> wuow;
        dropCollectionAndLeaveUncommitted(opCtx.get(), nss, dropCollectionTs, wuow);
        uassertStatusOK(CollectionCatalog::get(opCtx.get())
                            ->createView(
                                opCtx.get(),
                                nss,
                                viewOnNs,
                                /*pipeline=*/BSONArray(),
                                /*validatePipeline=*/
                                [](auto&&...) { return stdx::unordered_set<NamespaceString>{}; },
                                /*collation=*/BSONObj()));

        // Signal that we're ready to commit and wait until we are signaled to actually commit
        updatedCatalogInWuowAndReadyToCommit.emplaceValue();
        commitWuow.getFuture().get();

        wuow->commit();

        // The state is visible after the WUOW is committed
        ASSERT(!CollectionCatalog::get(opCtx.get())->lookupCollectionByNamespace(opCtx.get(), nss));
        ASSERT(CollectionCatalog::get(opCtx.get())->lookupView(opCtx.get(), nss));
    });

    auto assertCatalogChangesVisiblity = [svcCtx = opCtx->getServiceContext(), &nss](bool visible) {
        auto newClient = svcCtx->getService()->makeClient("AlternativeClient");
        auto newOpCtx = newClient->makeOperationContext();
        auto catalog = CollectionCatalog::get(newOpCtx.get());
        if (visible) {
            ASSERT(!catalog->lookupCollectionByNamespace(newOpCtx.get(), nss));
            ASSERT(catalog->lookupView(newOpCtx.get(), nss));
        } else {
            ASSERT(catalog->lookupCollectionByNamespace(newOpCtx.get(), nss));
            ASSERT(!catalog->lookupView(newOpCtx.get(), nss));
        }
    };

    // No catalog change should not yet be visible before commit.
    updatedCatalogInWuowAndReadyToCommit.getFuture().get();
    assertCatalogChangesVisiblity(false);

    // Verify changes are not visible after pre-commit.
    auto hangPreCommit = globalFailPointRegistry().find("hangAfterPreCommittingCatalogUpdates");
    auto hangPreCommitInitialTimesEntered = hangPreCommit->setMode(FailPoint::alwaysOn);
    commitWuow.emplaceValue();
    hangPreCommit->waitForTimesEntered(hangPreCommitInitialTimesEntered + 1);
    assertCatalogChangesVisiblity(false);

    // Verify changes are not visible after committing to storage, but before updating the catalog.
    auto hangCommit = globalFailPointRegistry().find("hangBeforePublishingCatalogUpdates");
    auto hangCommitInitialTimesEntered = hangCommit->setMode(FailPoint::alwaysOn);
    hangPreCommit->setMode(FailPoint::off);
    hangCommit->waitForTimesEntered(hangCommitInitialTimesEntered + 1);
    assertCatalogChangesVisiblity(false);

    // Verify changes are visible after commit.
    hangCommit->setMode(FailPoint::off);
    t.join();
    assertCatalogChangesVisiblity(true);
}

// TODO(SERVER-114573): Remove this which is only needed for viewless timeseries downgrade.
class CollectionCatalogTimeseriesUpgradeDowngradeTest : public CollectionCatalogTimestampTest {
public:
    void setUp() override {
        CollectionCatalogTimestampTest::setUp();

        // Ensure that we are primary.
        auto replCoord = repl::ReplicationCoordinator::get(getServiceContext());
        ASSERT_OK(replCoord->setFollowerMode(repl::MemberState::RS_PRIMARY));
    }

    /**
     * Validates that during viewless timeseries upgrade/downgrade, the rename from 'coll' to
     * 'system.buckets.coll' or viceversa is only visible in establishConsistentCollection after
     * updating the in-memory catalog, rather than when it is committed to durable storage.
     * See the documentation of `_hasPendingTimeseriesUpgradeDowngradeCommit` for why this is done.
     */
    void testConcurrentTimeseriesUpgradeDowngradeAndOpenCollection(bool isUpgrade) {
        const Timestamp upgradeDowngradeTs = Timestamp(20, 20);
        const auto mainNs = NamespaceString::createNamespaceString_forTest("a.b");
        const auto bucketsNs = mainNs.makeTimeseriesBucketsNamespace();

        // Create viewful timeseries (for upgrade) or viewless timeseries (for downgrade).
        {
            unittest::ServerParameterGuard featureFlagController(
                "featureFlagCreateViewlessTimeseriesCollections", !isUpgrade);
            CreateCommand cmd = CreateCommand(mainNs);
            cmd.getCreateCollectionRequest().setTimeseries(TimeseriesOptions("t"));
            ASSERT_OK(mongo::createCollection(opCtx.get(), cmd));

            // Pre-create system.views to avoid downgrade trying to create it on a separate WUOW.
            AutoGetDb autoDb(opCtx.get(), mainNs.dbName(), MODE_X);
            autoDb.ensureDbExists(opCtx.get())->createSystemDotViewsIfNecessary(opCtx.get());
        }

        // Viewless: collection at mainNs, no view.
        // Viewful: view at mainNs, collection at bucketsNs.
        auto assertCatalogState = [&](bool expectViewless) {
            auto newClient =
                getServiceContext()->getService()->makeClient("AssertCatalogStateClient");
            auto newOpCtx = newClient->makeOperationContext();
            auto catalog = CollectionCatalog::get(newOpCtx.get());
            if (expectViewless) {
                ASSERT(catalog->lookupCollectionByNamespace(newOpCtx.get(), mainNs));
                ASSERT(!catalog->lookupView(newOpCtx.get(), mainNs));
                ASSERT(catalog->establishConsistentCollection(
                    newOpCtx.get(), mainNs, /*readTimestamp=*/boost::none));
                ASSERT(!catalog->establishConsistentCollection(
                    newOpCtx.get(), bucketsNs, /*readTimestamp=*/boost::none));
            } else {
                ASSERT(!catalog->lookupCollectionByNamespace(newOpCtx.get(), mainNs));
                ASSERT(catalog->lookupView(newOpCtx.get(), mainNs));
                ASSERT(!catalog->establishConsistentCollection(
                    newOpCtx.get(), mainNs, /*readTimestamp=*/boost::none));
                ASSERT(catalog->establishConsistentCollection(
                    newOpCtx.get(), bucketsNs, /*readTimestamp=*/boost::none));
            }
        };

        {
            ConcurrentDDL ddl(
                getServiceContext(), upgradeDowngradeTs, [&](OperationContext* opCtx) {
                    unittest::ServerParameterGuard featureFlagController(
                        "featureFlagCreateViewlessTimeseriesCollections", isUpgrade);
                    if (isUpgrade) {
                        timeseries::upgradeToViewlessTimeseries(opCtx, mainNs);
                    } else {
                        timeseries::downgradeFromViewlessTimeseries(opCtx, mainNs);
                    }
                });

            // Before durable commit: no changes visible.
            ddl.hangAfterPreCommit();
            assertCatalogState(/*expectViewless=*/!isUpgrade);

            // After durable commit, before catalog update: no changes visible, neither in the
            // collection nor the view (this is special behavior for timeseries upgrade/downgrade:
            // normally the collection would become visible after durable commit).
            ddl.hangAfterCommit();
            assertCatalogState(/*expectViewless=*/!isUpgrade);
        }

        // After in-memory state updated: all changes visible.
        assertCatalogState(/*expectViewless=*/isUpgrade);
    }
};

TEST_F(CollectionCatalogTimeseriesUpgradeDowngradeTest,
       ConcurrentTimeseriesDowngradeAndOpenCollection) {
    testConcurrentTimeseriesUpgradeDowngradeAndOpenCollection(/*isUpgrade=*/false);
}

TEST_F(CollectionCatalogTimeseriesUpgradeDowngradeTest,
       ConcurrentTimeseriesUpgradeAndOpenCollection) {
    testConcurrentTimeseriesUpgradeDowngradeAndOpenCollection(/*isUpgrade=*/true);
}

// Tests that lookupView hides a timeseries view for PIT reads at a timestamp before the
// viewless->viewful downgrade, since at that point the namespace was a viewless timeseries
// collection, not a view.
// TODO(SERVER-114573): Remove this which is only needed for viewless timeseries downgrade.
TEST_F(CollectionCatalogTimeseriesUpgradeDowngradeTest,
       LookupViewHidesTimeseriesViewForPITReadBeforeDowngrade) {
    const Timestamp downgradeTs = Timestamp(20, 20);
    const Timestamp beforeDowngradeTs = Timestamp(15, 15);
    const auto mainNs = NamespaceString::createNamespaceString_forTest("a.b");
    const auto bucketsNs = mainNs.makeTimeseriesBucketsNamespace();

    // Create a viewless timeseries collection.
    {
        unittest::ServerParameterGuard featureFlagController(
            "featureFlagCreateViewlessTimeseriesCollections", true);
        CreateCommand cmd = CreateCommand(mainNs);
        cmd.getCreateCollectionRequest().setTimeseries(TimeseriesOptions("t"));
        ASSERT_OK(mongo::createCollection(opCtx.get(), cmd));

        // Pre-create system.views to avoid downgrade trying to create it on a separate WUOW.
        AutoGetDb autoDb(opCtx.get(), mainNs.dbName(), MODE_X);
        autoDb.ensureDbExists(opCtx.get())->createSystemDotViewsIfNecessary(opCtx.get());
    }

    // Verify initial viewless state.
    {
        auto catalog = CollectionCatalog::get(opCtx.get());
        ASSERT(catalog->lookupCollectionByNamespace(opCtx.get(), mainNs));
        ASSERT(!catalog->lookupView(opCtx.get(), mainNs));
    }

    // Downgrade to viewful format at downgradeTs.
    {
        ConcurrentDDL ddl(getServiceContext(), downgradeTs, [&](OperationContext* opCtx) {
            unittest::ServerParameterGuard featureFlagController(
                "featureFlagCreateViewlessTimeseriesCollections", false);
            timeseries::downgradeFromViewlessTimeseries(opCtx, mainNs);
        });
    }

    // Verify post-downgrade state: viewful (view at mainNs, collection at bucketsNs).
    auto catalog = CollectionCatalog::get(opCtx.get());
    ASSERT(!catalog->lookupCollectionByNamespace(opCtx.get(), mainNs));
    ASSERT(catalog->lookupView(opCtx.get(), mainNs));
    ASSERT(catalog->lookupCollectionByNamespace(opCtx.get(), bucketsNs));

    // PIT read BEFORE the downgrade: lookupView should hide the timeseries view because at that
    // point the namespace was a viewless timeseries collection.
    {
        auto pitClient = getServiceContext()->getService()->makeClient("PITBeforeDowngradeClient");
        auto pitOpCtx = pitClient->makeOperationContext();
        OneOffRead oor(pitOpCtx.get(), beforeDowngradeTs);
        ASSERT_FALSE(catalog->lookupView(pitOpCtx.get(), mainNs));

        // The viewless collection should be visible at this timestamp.
        auto coll =
            catalog->establishConsistentCollection(pitOpCtx.get(), mainNs, beforeDowngradeTs);
        ASSERT(coll);
        ASSERT(coll->isTimeseriesCollection());
    }

    // PIT read AT the downgrade timestamp: lookupView should return the view because the
    // downgrade is already visible at this point.
    {
        auto pitClient = getServiceContext()->getService()->makeClient("PITAtDowngradeClient");
        auto pitOpCtx = pitClient->makeOperationContext();
        OneOffRead oor(pitOpCtx.get(), downgradeTs);
        ASSERT(catalog->lookupView(pitOpCtx.get(), mainNs));
    }

    // Non-PIT read: lookupView should return the view (latest state).
    {
        auto latestClient = getServiceContext()->getService()->makeClient("LatestReadClient");
        auto latestOpCtx = latestClient->makeOperationContext();
        ASSERT(catalog->lookupView(latestOpCtx.get(), mainNs));
    }
}

using CollectionCatalogTimestampTestDeathTest = CollectionCatalogTimestampTest;
#ifdef MONGO_CONFIG_DEBUG_BUILD
DEATH_TEST_F(CollectionCatalogTimestampTestDeathTest,
             DetectLeftoverOpenCollections,
             "Server encountered potential use-after free") {
    const NamespaceString collNss = NamespaceString::createNamespaceString_forTest("a.coll");
    const Timestamp createCollectionTs = Timestamp(10, 10);

    // We put this line here in order to make it the last to be destroyed.
    ConsistentCollection collection;

    createCollection(opCtx.get(), collNss, createCollectionTs);

    const Timestamp readTimestamp(15, 15);

    // This will leave a stale reference to the Collection once we abandon the snapshot during
    // destruction of the GlobalLock.
    Lock::GlobalLock globalLock(opCtx.get(), MODE_IS);
    collection = CollectionCatalog::get(opCtx.get())
                     ->establishConsistentCollection(opCtx.get(), collNss, readTimestamp);
}
#endif

DEATH_TEST_F(CollectionCatalogTimestampTestDeathTest,
             OpenCollectionInWriteUnitOfWork,
             "invariant") {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createIndexTs = Timestamp(20, 20);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createIndexTs);

    const Timestamp readTimestamp(15, 15);

    WriteUnitOfWork wuow(opCtx.get());

    Lock::GlobalLock globalLock(opCtx.get(), MODE_IS);
    CollectionCatalog::get(opCtx.get())
        ->establishConsistentCollection(opCtx.get(), nss, readTimestamp);
}

TEST_F(CollectionCatalogTimestampTest, ConcurrentCreateCollectionAndOpenCollectionBeforeCommit) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);

    // When the snapshot is opened right before the create is committed to the durable catalog, the
    // collection instance should not exist yet.
    concurrentCreateCollectionAndEstablishConsistentCollection(
        opCtx.get(), nss, boost::none, createCollectionTs, true, false, 0);
}

TEST_F(CollectionCatalogTimestampTest, ConcurrentCreateCollectionAndOpenCollectionAfterCommit) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);

    // When the snapshot is opened right after the create is committed to the durable catalog, the
    // collection instance should exist.
    concurrentCreateCollectionAndEstablishConsistentCollection(
        opCtx.get(), nss, boost::none, createCollectionTs, false, true, 0);
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentCreateCollectionAndOpenCollectionByUUIDBeforeCommit) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    UUID uuid = UUID::gen();

    // When the snapshot is opened right before the create is committed to the durable catalog, the
    // collection instance should not exist yet.
    concurrentCreateCollectionAndEstablishConsistentCollection(
        opCtx.get(), nss, uuid, createCollectionTs, true, false, 0);
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentCreateCollectionAndOpenCollectionByUUIDAfterCommit) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    UUID uuid = UUID::gen();

    // When the snapshot is opened right after the create is committed to the durable catalog, the
    // collection instance should exist.
    concurrentCreateCollectionAndEstablishConsistentCollection(
        opCtx.get(), nss, uuid, createCollectionTs, false, true, 0);
}

TEST_F(CollectionCatalogTimestampTest, UUIDLookupWhileCommitPendingCreate) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    UUID uuid = UUID::gen();

    concurrentCreateAndRunCatalogOperations(
        opCtx.get(), nss, uuid, createCollectionTs, [this, &nss, &uuid](OperationContext* opCtx) {
            auto catalog = CollectionCatalog::get(opCtx);
            ASSERT_THROWS(catalog->resolveNamespaceStringOrUUID(opCtx, {nss.dbName(), uuid}),
                          ExceptionFor<ErrorCodes::NamespaceNotFound>);
            ASSERT_THROWS_CODE(catalog->resolveNamespaceStringFromDBNameAndUUIDThrowIfCommitPending(
                                   opCtx, nss.dbName(), uuid),
                               DBException,
                               ErrorCodes::CommitPendingNamespaceOrUUID);
            ASSERT_EQ(catalog->resolveNamespaceStringOrUUIDWithCommitPendingEntries_UNSAFE(
                          opCtx, {nss.dbName(), uuid}),
                      nss);
        });
}

TEST_F(CollectionCatalogTimestampTest, ConcurrentDropCollectionAndOpenCollectionBeforeCommit) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp dropCollectionTs = Timestamp(20, 20);

    createCollection(opCtx.get(), nss, createCollectionTs);

    // When the snapshot is opened right before the drop is committed to the durable catalog, the
    // collection instance should be returned.
    concurrentDropCollectionAndEstablishConsistentCollection(
        opCtx.get(), nss, nss, dropCollectionTs, true, true, 0);
}

TEST_F(CollectionCatalogTimestampTest, ConcurrentDropCollectionAndOpenCollectionAfterCommit) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp dropCollectionTs = Timestamp(20, 20);

    createCollection(opCtx.get(), nss, createCollectionTs);

    // When the snapshot is opened right after the drop is committed to the durable catalog, no
    // collection instance should be returned.
    concurrentDropCollectionAndEstablishConsistentCollection(
        opCtx.get(), nss, nss, dropCollectionTs, false, false, 0);
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentDropCollectionAndOpenCollectionByUUIDBeforeCommit) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp dropCollectionTs = Timestamp(20, 20);

    createCollection(opCtx.get(), nss, createCollectionTs);
    UUID uuid =
        CollectionCatalog::get(opCtx.get())->lookupCollectionByNamespace(opCtx.get(), nss)->uuid();
    NamespaceStringOrUUID uuidWithDbName(nss.dbName(), uuid);

    // When the snapshot is opened right before the drop is committed to the durable catalog, the
    // collection instance should be returned.
    concurrentDropCollectionAndEstablishConsistentCollection(
        opCtx.get(), nss, uuidWithDbName, dropCollectionTs, true, true, 0);
}

TEST_F(CollectionCatalogTimestampTest, ConcurrentDropCollectionAndOpenCollectionByUUIDAfterCommit) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp dropCollectionTs = Timestamp(20, 20);

    createCollection(opCtx.get(), nss, createCollectionTs);
    UUID uuid =
        CollectionCatalog::get(opCtx.get())->lookupCollectionByNamespace(opCtx.get(), nss)->uuid();
    NamespaceStringOrUUID uuidWithDbName(nss.dbName(), uuid);

    // When the snapshot is opened right after the drop is committed to the durable catalog, no
    // collection instance should be returned.
    concurrentDropCollectionAndEstablishConsistentCollection(
        opCtx.get(), nss, uuidWithDbName, dropCollectionTs, false, false, 0);
}

TEST_F(CollectionCatalogTimestampTest, UUIDLookupWhileCommitPendingDrop) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp dropCollectionTs = Timestamp(20, 20);

    createCollection(opCtx.get(), nss, createCollectionTs);
    UUID uuid =
        CollectionCatalog::get(opCtx.get())->lookupCollectionByNamespace(opCtx.get(), nss)->uuid();

    concurrentDropAndRunCatalogOperations(
        opCtx.get(), nss, dropCollectionTs, [this, &nss, &uuid](OperationContext* opCtx) {
            auto catalog = CollectionCatalog::get(opCtx);
            ASSERT_EQ(catalog->resolveNamespaceStringOrUUID(opCtx, {nss.dbName(), uuid}), nss);
            ASSERT_EQ(catalog->resolveNamespaceStringOrUUIDWithCommitPendingEntries_UNSAFE(
                          opCtx, {nss.dbName(), uuid}),
                      nss);
        });
}

TEST_F(CollectionCatalogTimestampTest, NamespaceAndUUIDPendingEntriesRemovedAfterDropRollback) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const UUID uuid = createCollection(opCtx.get(), nss, Timestamp(10, 10));
    const auto* original =
        CollectionCatalog::latest(opCtx.get())->lookupCollectionByUUID(opCtx.get(), uuid);

    {
        boost::optional<WriteUnitOfWork> wuow;
        dropCollectionAndLeaveUncommitted(opCtx.get(), nss, Timestamp(20, 20), wuow);

        rollbackAfterCatalogPrecommit(wuow);
    }

    auto catalog = CollectionCatalog::latest(opCtx.get());
    ASSERT_FALSE(catalog->isNamespaceOrUUIDCommitPending_forTest(NamespaceStringOrUUID(nss)));
    ASSERT_FALSE(
        catalog->isNamespaceOrUUIDCommitPending_forTest(NamespaceStringOrUUID(nss.dbName(), uuid)));
    ASSERT_EQ(catalog->lookupCollectionByUUID(opCtx.get(), uuid), original);
}

TEST_F(CollectionCatalogTimestampTest, CreatedCollectionPendingEntriesRemovedAfterRollback) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const UUID uuid = UUID::gen();

    {
        boost::optional<WriteUnitOfWork> wuow;
        createCollectionWithUUIDAndLeaveUncommitted(
            opCtx.get(), nss, Timestamp(10, 10), uuid, wuow);
        rollbackAfterCatalogPrecommit(wuow);
    }

    auto catalog = CollectionCatalog::latest(opCtx.get());
    ASSERT_FALSE(catalog->isNamespaceOrUUIDCommitPending_forTest(NamespaceStringOrUUID(nss)));
    ASSERT_FALSE(
        catalog->isNamespaceOrUUIDCommitPending_forTest(NamespaceStringOrUUID(nss.dbName(), uuid)));
    ASSERT_FALSE(catalog->lookupCollectionByNamespace(opCtx.get(), nss));
    ASSERT_FALSE(catalog->lookupCollectionByUUID(opCtx.get(), uuid));
}

TEST_F(CollectionCatalogTimestampTest, WritableCollectionPendingEntriesRemovedAfterRollback) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const UUID uuid = createCollection(opCtx.get(), nss, Timestamp(10, 10));
    const auto* original =
        CollectionCatalog::latest(opCtx.get())->lookupCollectionByUUID(opCtx.get(), uuid);

    {
        boost::optional<WriteUnitOfWork> wuow;
        writableCollectionAndLeaveUncommitted(opCtx.get(), nss, Timestamp(20, 20), wuow);
        rollbackAfterCatalogPrecommit(wuow);
    }

    auto catalog = CollectionCatalog::latest(opCtx.get());
    ASSERT_FALSE(catalog->isNamespaceOrUUIDCommitPending_forTest(NamespaceStringOrUUID(nss)));
    ASSERT_FALSE(
        catalog->isNamespaceOrUUIDCommitPending_forTest(NamespaceStringOrUUID(nss.dbName(), uuid)));
    ASSERT_EQ(catalog->lookupCollectionByNamespace(opCtx.get(), nss), original);
    ASSERT_EQ(catalog->lookupCollectionByUUID(opCtx.get(), uuid), original);
}

TEST_F(CollectionCatalogTimestampTest, RenamedCollectionPendingEntriesRemovedAfterRollback) {
    const NamespaceString originalNss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString renamedNss = NamespaceString::createNamespaceString_forTest("a.c");
    const UUID uuid = createCollection(opCtx.get(), originalNss, Timestamp(10, 10));
    const auto* original =
        CollectionCatalog::latest(opCtx.get())->lookupCollectionByUUID(opCtx.get(), uuid);

    {
        boost::optional<WriteUnitOfWork> wuow;
        renameCollectionAndLeaveUncommitted(
            opCtx.get(), originalNss, renamedNss, Timestamp(20, 20), wuow);
        rollbackAfterCatalogPrecommit(wuow);
    }

    auto catalog = CollectionCatalog::latest(opCtx.get());
    ASSERT_FALSE(
        catalog->isNamespaceOrUUIDCommitPending_forTest(NamespaceStringOrUUID(originalNss)));
    ASSERT_FALSE(
        catalog->isNamespaceOrUUIDCommitPending_forTest(NamespaceStringOrUUID(renamedNss)));
    ASSERT_FALSE(catalog->isNamespaceOrUUIDCommitPending_forTest(
        NamespaceStringOrUUID(originalNss.dbName(), uuid)));
    ASSERT_EQ(catalog->lookupCollectionByNamespace(opCtx.get(), originalNss), original);
    ASSERT_FALSE(catalog->lookupCollectionByNamespace(opCtx.get(), renamedNss));
    ASSERT_EQ(catalog->lookupCollectionByUUID(opCtx.get(), uuid), original);
}

TEST_F(CollectionCatalogTimestampTest, RecreatedCollectionPendingEntriesRemovedAfterRollback) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const UUID oldUuid = createCollection(opCtx.get(), nss, Timestamp(10, 10));
    const UUID newUuid = UUID::gen();
    const auto* original =
        CollectionCatalog::latest(opCtx.get())->lookupCollectionByUUID(opCtx.get(), oldUuid);

    {
        boost::optional<WriteUnitOfWork> wuow;
        dropCollectionAndLeaveUncommitted(opCtx.get(), nss, Timestamp(20, 20), wuow);
        recreateCollectionWithUUIDInCurrentWUOW(opCtx.get(), nss, newUuid);
        rollbackAfterCatalogPrecommit(wuow);
    }

    auto catalog = CollectionCatalog::latest(opCtx.get());
    ASSERT_FALSE(catalog->isNamespaceOrUUIDCommitPending_forTest(NamespaceStringOrUUID(nss)));
    ASSERT_FALSE(catalog->isNamespaceOrUUIDCommitPending_forTest(
        NamespaceStringOrUUID(nss.dbName(), oldUuid)));
    ASSERT_FALSE(catalog->isNamespaceOrUUIDCommitPending_forTest(
        NamespaceStringOrUUID(nss.dbName(), newUuid)));
    ASSERT_EQ(catalog->lookupCollectionByNamespace(opCtx.get(), nss), original);
    ASSERT_EQ(catalog->lookupCollectionByUUID(opCtx.get(), oldUuid), original);
    ASSERT_FALSE(catalog->lookupCollectionByUUID(opCtx.get(), newUuid));
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentRenameCollectionAndOpenCollectionWithOriginalNameBeforeCommit) {
    const NamespaceString originalNss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString newNss = NamespaceString::createNamespaceString_forTest("a.c");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp renameCollectionTs = Timestamp(20, 20);

    createCollection(opCtx.get(), originalNss, createCollectionTs);

    // When the snapshot is opened right before the rename is committed to the durable catalog, and
    // the openCollection looks for the originalNss, the collection instance should be returned.
    concurrentRenameCollectionAndEstablishConsistentCollection(
        opCtx.get(), originalNss, newNss, originalNss, renameCollectionTs, true, true, 0);
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentRenameCollectionAndOpenCollectionWithOriginalNameAfterCommit) {
    const NamespaceString originalNss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString newNss = NamespaceString::createNamespaceString_forTest("a.c");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp renameCollectionTs = Timestamp(20, 20);

    createCollection(opCtx.get(), originalNss, createCollectionTs);
    UUID uuid = CollectionCatalog::get(opCtx.get())
                    ->lookupCollectionByNamespace(opCtx.get(), originalNss)
                    ->uuid();

    // When the snapshot is opened right after the rename is committed to the durable catalog, and
    // the openCollection looks for the originalNss, no collection instance should be returned.
    concurrentRenameCollectionAndEstablishConsistentCollection(
        opCtx.get(), originalNss, newNss, originalNss, renameCollectionTs, false, false, 0, [&]() {
            // Verify that we can find the Collection when we search by UUID when the setup occured
            // during concurrent rename (rename is not affecting UUID), even if we can't find it by
            // namespace.
            auto coll =
                CollectionCatalog::get(opCtx.get())->lookupCollectionByUUID(opCtx.get(), uuid);
            ASSERT(coll);
            ASSERT_EQ(coll->ns(), newNss);

            ASSERT_EQ(CollectionCatalog::get(opCtx.get())->lookupNSSByUUID(opCtx.get(), uuid),
                      newNss);
        });
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentRenameCollectionAndOpenCollectionWithNewNameBeforeCommit) {
    const NamespaceString originalNss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString newNss = NamespaceString::createNamespaceString_forTest("a.c");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp renameCollectionTs = Timestamp(20, 20);

    createCollection(opCtx.get(), originalNss, createCollectionTs);
    UUID uuid = CollectionCatalog::get(opCtx.get())
                    ->lookupCollectionByNamespace(opCtx.get(), originalNss)
                    ->uuid();

    // When the snapshot is opened right before the rename is committed to the durable catalog, and
    // the openCollection looks for the newNss, no collection instance should be returned.
    concurrentRenameCollectionAndEstablishConsistentCollection(
        opCtx.get(), originalNss, newNss, newNss, renameCollectionTs, true, false, 0, [&]() {
            // Verify that we can find the Collection when we search by UUID when the setup occured
            // during concurrent rename (rename is not affecting UUID), even if we can't find it by
            // namespace.
            auto coll =
                CollectionCatalog::get(opCtx.get())->lookupCollectionByUUID(opCtx.get(), uuid);
            ASSERT(coll);
            ASSERT_EQ(coll->ns(), originalNss);

            ASSERT_EQ(CollectionCatalog::get(opCtx.get())->lookupNSSByUUID(opCtx.get(), uuid),
                      originalNss);
        });
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentRenameCollectionAndOpenCollectionWithNewNameAfterCommit) {
    const NamespaceString originalNss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString newNss = NamespaceString::createNamespaceString_forTest("a.c");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp renameCollectionTs = Timestamp(20, 20);

    createCollection(opCtx.get(), originalNss, createCollectionTs);

    // When the snapshot is opened right after the rename is committed to the durable catalog, and
    // the openCollection looks for the newNss, the collection instance should be returned.
    concurrentRenameCollectionAndEstablishConsistentCollection(
        opCtx.get(), originalNss, newNss, newNss, renameCollectionTs, false, true, 0);
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentRenameCollectionAndOpenCollectionWithUUIDBeforeCommit) {
    const NamespaceString originalNss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString newNss = NamespaceString::createNamespaceString_forTest("a.c");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp renameCollectionTs = Timestamp(20, 20);

    createCollection(opCtx.get(), originalNss, createCollectionTs);
    UUID uuid = CollectionCatalog::get(opCtx.get())
                    ->lookupCollectionByNamespace(opCtx.get(), originalNss)
                    ->uuid();
    NamespaceStringOrUUID uuidWithDbName(originalNss.dbName(), uuid);
    // When the snapshot is opened right before the rename is committed to the durable catalog, and
    // the openCollection looks for the originalNss, the collection instance should be returned.
    concurrentRenameCollectionAndEstablishConsistentCollection(
        opCtx.get(), originalNss, newNss, uuidWithDbName, renameCollectionTs, true, true, 0, [&]() {
            // Verify that we cannot find the Collection when we search by the new namespace as
            // the rename was committed when we read.
            auto coll = CollectionCatalog::get(opCtx.get())
                            ->lookupCollectionByNamespace(opCtx.get(), newNss);
            ASSERT(!coll);
        });
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentRenameCollectionAndOpenCollectionWithUUIDAfterCommit) {
    const NamespaceString originalNss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString newNss = NamespaceString::createNamespaceString_forTest("a.c");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp renameCollectionTs = Timestamp(20, 20);

    createCollection(opCtx.get(), originalNss, createCollectionTs);
    UUID uuid = CollectionCatalog::get(opCtx.get())
                    ->lookupCollectionByNamespace(opCtx.get(), originalNss)
                    ->uuid();
    NamespaceStringOrUUID uuidWithDbName(originalNss.dbName(), uuid);

    // When the snapshot is opened right after the rename is committed to the durable catalog, and
    // the openCollection looks for the originalNss, no collection instance should be returned.
    concurrentRenameCollectionAndEstablishConsistentCollection(
        opCtx.get(),
        originalNss,
        newNss,
        uuidWithDbName,
        renameCollectionTs,
        false,
        true,
        0,
        [&]() {
            // Verify that we cannot find the Collection
            // when we search by the original namespace as
            // the rename was committed when we read.
            auto coll = CollectionCatalog::get(opCtx.get())
                            ->lookupCollectionByNamespace(opCtx.get(), originalNss);
            ASSERT(!coll);
        });
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentRenameCollectionWithDropTargetAndOpenCollectionBeforeCommit) {
    const NamespaceString originalNss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString targetNss = NamespaceString::createNamespaceString_forTest("a.c");
    const Timestamp createOriginalCollectionTs = Timestamp(10, 10);
    const Timestamp createTargetCollectionTs = Timestamp(15, 15);
    const Timestamp renameCollectionTs = Timestamp(20, 20);

    createCollection(opCtx.get(), originalNss, createOriginalCollectionTs);
    createCollection(opCtx.get(), targetNss, createTargetCollectionTs);

    // We expect to find the UUID for the original collection
    UUID uuid = CollectionCatalog::get(opCtx.get())
                    ->lookupCollectionByNamespace(opCtx.get(), originalNss)
                    ->uuid();

    // When the snapshot is opened right before the rename is committed to the durable catalog, and
    // the openCollection looks for the targetNss, we find the target collection.
    concurrentRenameCollectionAndEstablishConsistentCollection(
        opCtx.get(), originalNss, targetNss, targetNss, renameCollectionTs, true, true, 0, [&]() {
            // Verify that we can find the original Collection when we search by original UUID.
            auto coll =
                CollectionCatalog::get(opCtx.get())->lookupCollectionByUUID(opCtx.get(), uuid);
            ASSERT(coll);
            ASSERT_EQ(coll->ns(), originalNss);

            ASSERT_EQ(CollectionCatalog::get(opCtx.get())->lookupNSSByUUID(opCtx.get(), uuid),
                      originalNss);
        });
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentRenameCollectionWithDropTargetAndOpenCollectionAfterCommit) {
    const NamespaceString originalNss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString targetNss = NamespaceString::createNamespaceString_forTest("a.c");
    const Timestamp createOriginalCollectionTs = Timestamp(10, 10);
    const Timestamp createTargetCollectionTs = Timestamp(15, 15);
    const Timestamp renameCollectionTs = Timestamp(20, 20);

    createCollection(opCtx.get(), originalNss, createOriginalCollectionTs);
    createCollection(opCtx.get(), targetNss, createTargetCollectionTs);

    // We expect to find the UUID for the original collection
    UUID uuid = CollectionCatalog::get(opCtx.get())
                    ->lookupCollectionByNamespace(opCtx.get(), originalNss)
                    ->uuid();
    UUID uuidDropped = CollectionCatalog::get(opCtx.get())
                           ->lookupCollectionByNamespace(opCtx.get(), targetNss)
                           ->uuid();

    // When the snapshot is opened right after the rename is committed to the durable catalog, and
    // the openCollection looks for the targetNss, we find the original collection.
    concurrentRenameCollectionAndEstablishConsistentCollection(
        opCtx.get(), originalNss, targetNss, targetNss, renameCollectionTs, false, true, 0, [&]() {
            // Verify that search by UUID is as expected and returns the target collection
            auto coll =
                CollectionCatalog::get(opCtx.get())->lookupCollectionByUUID(opCtx.get(), uuid);
            ASSERT(coll);
            ASSERT_EQ(coll->ns(), targetNss);
            ASSERT(!CollectionCatalog::get(opCtx.get())
                        ->lookupCollectionByUUID(opCtx.get(), uuidDropped));

            ASSERT_EQ(CollectionCatalog::get(opCtx.get())->lookupNSSByUUID(opCtx.get(), uuid),
                      targetNss);
        });
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentRenameCollectionWithDropTargetAndOpenCollectionWithOriginalUUIDBeforeCommit) {
    const NamespaceString originalNss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString targetNss = NamespaceString::createNamespaceString_forTest("a.c");
    const Timestamp createOriginalCollectionTs = Timestamp(10, 10);
    const Timestamp createTargetCollectionTs = Timestamp(15, 15);
    const Timestamp renameCollectionTs = Timestamp(20, 20);

    createCollection(opCtx.get(), originalNss, createOriginalCollectionTs);
    createCollection(opCtx.get(), targetNss, createTargetCollectionTs);

    // We expect to find the UUID for the original collection
    UUID originalUUID = CollectionCatalog::get(opCtx.get())
                            ->lookupCollectionByNamespace(opCtx.get(), originalNss)
                            ->uuid();
    UUID targetUUID = CollectionCatalog::get(opCtx.get())
                          ->lookupCollectionByNamespace(opCtx.get(), targetNss)
                          ->uuid();
    NamespaceStringOrUUID uuidWithDbName(originalNss.dbName(), originalUUID);

    // When the snapshot is opened right before the rename is committed to the durable catalog, and
    // the openCollection looks for the original UUID, we should find the original collection
    concurrentRenameCollectionAndEstablishConsistentCollection(
        opCtx.get(),
        originalNss,
        targetNss,
        uuidWithDbName,
        renameCollectionTs,
        true,
        true,
        0,
        [&]() {
            // Verify that we can find the original Collection when we search by namespace as rename
            // has not committed yet.
            auto coll = CollectionCatalog::get(opCtx.get())
                            ->lookupCollectionByNamespace(opCtx.get(), originalNss);
            ASSERT(coll);
            ASSERT_EQ(coll->uuid(), originalUUID);

            // Verify that we can find the target Collection when we search by namespace as rename
            // has not committed yet.
            coll = CollectionCatalog::get(opCtx.get())
                       ->lookupCollectionByNamespace(opCtx.get(), targetNss);
            ASSERT(coll);
            ASSERT_EQ(coll->uuid(), targetUUID);
        });
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentRenameCollectionWithDropTargetAndOpenCollectionWithOriginalUUIDAfterCommit) {
    const NamespaceString originalNss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString targetNss = NamespaceString::createNamespaceString_forTest("a.c");
    const Timestamp createOriginalCollectionTs = Timestamp(10, 10);
    const Timestamp createTargetCollectionTs = Timestamp(15, 15);
    const Timestamp renameCollectionTs = Timestamp(20, 20);

    createCollection(opCtx.get(), originalNss, createOriginalCollectionTs);
    createCollection(opCtx.get(), targetNss, createTargetCollectionTs);

    // We expect to find the UUID for the original collection
    UUID uuid = CollectionCatalog::get(opCtx.get())
                    ->lookupCollectionByNamespace(opCtx.get(), originalNss)
                    ->uuid();
    NamespaceStringOrUUID uuidWithDbName(originalNss.dbName(), uuid);

    // When the snapshot is opened right after the rename is committed to the durable catalog, and
    // the openCollection looks for the newNss, no collection instance should be returned.
    concurrentRenameCollectionAndEstablishConsistentCollection(
        opCtx.get(),
        originalNss,
        targetNss,
        uuidWithDbName,
        renameCollectionTs,
        false,
        true,
        0,
        [&]() {
            // Verify that we cannot find the Collection when we search by the original namespace.
            auto coll = CollectionCatalog::get(opCtx.get())
                            ->lookupCollectionByNamespace(opCtx.get(), originalNss);
            ASSERT(!coll);

            // Verify that we can find the original Collection UUID when we search by namespace.
            coll = CollectionCatalog::get(opCtx.get())
                       ->lookupCollectionByNamespace(opCtx.get(), targetNss);
            ASSERT(coll);
            ASSERT_EQ(coll->uuid(), uuid);
        });
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentRenameCollectionWithDropTargetAndOpenCollectionWithTargetUUIDBeforeCommit) {
    const NamespaceString originalNss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString targetNss = NamespaceString::createNamespaceString_forTest("a.c");
    const Timestamp createOriginalCollectionTs = Timestamp(10, 10);
    const Timestamp createTargetCollectionTs = Timestamp(15, 15);
    const Timestamp renameCollectionTs = Timestamp(20, 20);

    createCollection(opCtx.get(), originalNss, createOriginalCollectionTs);
    createCollection(opCtx.get(), targetNss, createTargetCollectionTs);

    UUID originalUUID = CollectionCatalog::get(opCtx.get())
                            ->lookupCollectionByNamespace(opCtx.get(), originalNss)
                            ->uuid();
    UUID targetUUID = CollectionCatalog::get(opCtx.get())
                          ->lookupCollectionByNamespace(opCtx.get(), targetNss)
                          ->uuid();
    NamespaceStringOrUUID uuidWithDbName(originalNss.dbName(), targetUUID);

    // When the snapshot is opened right before the rename is committed to the durable catalog, and
    // the openCollection looks for the original UUID, we should find the original collection
    concurrentRenameCollectionAndEstablishConsistentCollection(
        opCtx.get(),
        originalNss,
        targetNss,
        uuidWithDbName,
        renameCollectionTs,
        true,
        true,
        0,
        [&]() {
            // Verify that we can find the original Collection when we search by namespace as rename
            // has not committed yet.
            auto coll = CollectionCatalog::get(opCtx.get())
                            ->lookupCollectionByNamespace(opCtx.get(), originalNss);
            ASSERT(coll);
            ASSERT_EQ(coll->uuid(), originalUUID);

            // Verify that we can find the target Collection when we search by namespace as rename
            // has not committed yet.
            coll = CollectionCatalog::get(opCtx.get())
                       ->lookupCollectionByNamespace(opCtx.get(), targetNss);
            ASSERT(coll);
            ASSERT_EQ(coll->uuid(), targetUUID);
        });
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentRenameCollectionWithDropTargetAndOpenCollectionWithTargetUUIDAfterCommit) {
    const NamespaceString originalNss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString targetNss = NamespaceString::createNamespaceString_forTest("a.c");
    const Timestamp createOriginalCollectionTs = Timestamp(10, 10);
    const Timestamp createTargetCollectionTs = Timestamp(15, 15);
    const Timestamp renameCollectionTs = Timestamp(20, 20);

    createCollection(opCtx.get(), originalNss, createOriginalCollectionTs);
    createCollection(opCtx.get(), targetNss, createTargetCollectionTs);

    // We expect to find the UUID for the original collection
    UUID originalUUID = CollectionCatalog::get(opCtx.get())
                            ->lookupCollectionByNamespace(opCtx.get(), originalNss)
                            ->uuid();
    UUID targetUUID = CollectionCatalog::get(opCtx.get())
                          ->lookupCollectionByNamespace(opCtx.get(), targetNss)
                          ->uuid();
    NamespaceStringOrUUID uuidWithDbName(originalNss.dbName(), targetUUID);

    // When the snapshot is opened right after the rename is committed to the durable catalog, and
    // the openCollection looks for the newNss, no collection instance should be returned.
    concurrentRenameCollectionAndEstablishConsistentCollection(
        opCtx.get(),
        originalNss,
        targetNss,
        uuidWithDbName,
        renameCollectionTs,
        false,
        false,
        0,
        [&]() {
            // Verify that we can find the original Collection UUID when we search by namespace.
            auto coll = CollectionCatalog::get(opCtx.get())
                            ->lookupCollectionByNamespace(opCtx.get(), targetNss);
            ASSERT(coll);
            ASSERT_EQ(coll->uuid(), originalUUID);
        });
}

TEST_F(CollectionCatalogTimestampTest, UUIDLookupWhileCommitPendingRename) {
    const NamespaceString originalNss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString newNss = NamespaceString::createNamespaceString_forTest("a.c");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp renameCollectionTs = Timestamp(20, 20);

    createCollection(opCtx.get(), originalNss, createCollectionTs);
    UUID uuid = CollectionCatalog::get(opCtx.get())
                    ->lookupCollectionByNamespace(opCtx.get(), originalNss)
                    ->uuid();

    concurrentRenameAndRunCatalogOperations(
        opCtx.get(),
        originalNss,
        newNss,
        renameCollectionTs,
        [this, &originalNss, &newNss, &uuid](OperationContext* opCtx) {
            auto catalog = CollectionCatalog::get(opCtx);
            ASSERT_EQ(catalog->resolveNamespaceStringOrUUID(opCtx, {originalNss.dbName(), uuid}),
                      originalNss);
            ASSERT_EQ(catalog->resolveNamespaceStringOrUUIDWithCommitPendingEntries_UNSAFE(
                          opCtx, {originalNss.dbName(), uuid}),
                      newNss);
        });
}

TEST_F(CollectionCatalogTimestampTest, ConcurrentCreateIndexAndOpenCollectionBeforeCommit) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createXIndexTs = Timestamp(20, 20);
    const Timestamp createYIndexTs = Timestamp(30, 30);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createXIndexTs);

    // When the snapshot is opened right before the second index create is committed to the durable
    // catalog, the collection instance should not have the second index.
    concurrentCreateIndexAndEstablishConsistentCollection(opCtx.get(),
                                                          nss,
                                                          nss,
                                                          BSON("v" << 2 << "name"
                                                                   << "y_1"
                                                                   << "key" << BSON("y" << 1)),
                                                          createYIndexTs,
                                                          true,
                                                          true,
                                                          1);
}

TEST_F(CollectionCatalogTimestampTest, ConcurrentCreateIndexAndOpenCollectionAfterCommit) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createXIndexTs = Timestamp(20, 20);
    const Timestamp createYIndexTs = Timestamp(30, 30);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createXIndexTs);

    // When the snapshot is opened right before the second index create is committed to the durable
    // catalog, the collection instance should have both indexes.
    concurrentCreateIndexAndEstablishConsistentCollection(opCtx.get(),
                                                          nss,
                                                          nss,
                                                          BSON("v" << 2 << "name"
                                                                   << "y_1"
                                                                   << "key" << BSON("y" << 1)),
                                                          createYIndexTs,
                                                          false,
                                                          true,
                                                          2);
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentCreateIndexAndOpenCollectionAfterCommitAfterDdlTimestamp) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createXIndexTs = Timestamp(20, 20);
    const Timestamp createYIndexTs = Timestamp(30, 30);
    const Timestamp readTs = Timestamp(30, 31);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createXIndexTs);

    // Must see both indexes post-commit. Must NOT throw SnapshotUnavailable.
    concurrentCreateIndexAndEstablishConsistentCollection(
        opCtx.get(),
        nss,
        nss,
        BSON("v" << 2 << "name"
                 << "y_1"
                 << "key" << BSON("y" << 1)),
        createYIndexTs,
        /*openSnapshotBeforeCommit=*/false,
        /*expectedExistence=*/true,
        /*expectedNumIndexes=*/2,
        /*extraOpHook=*/{},
        /*lookupTimestamp=*/boost::make_optional(readTs));
}

TEST_F(CollectionCatalogTimestampTest, ConcurrentMultikeyIndexBuildAndOpenCollectionBeforeCommit) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp insertDocsTs = Timestamp(20, 20);
    const Timestamp initIndexBuildTs = Timestamp(25, 25);
    const Timestamp commitIndexBuildTs = Timestamp(30, 30);
    const BSONObj indexSpec = BSON("v" << 2 << "name"
                                       << "m_1"
                                       << "key" << BSON("m" << 1));

    createCollection(opCtx.get(), nss, createCollectionTs);
    _concurrentMultikeyIndexBuildAndEstablishConsistentCollection(
        opCtx.get(),
        nss,
        NamespaceStringOrUUID(nss),
        BSON("_id" << 0 << "m" << BSON_ARRAY(1 << 2 << 3)),
        indexSpec,
        insertDocsTs,
        initIndexBuildTs,
        commitIndexBuildTs,
        boost::none,
        /*openSnapshotBeforeCommit=*/true,
        /*expectedExistence=*/true,
        /*expectedNumIndexes=*/1);
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentMultikeyIndexBuildAndOpenCollectionAfterCommitAfterDdlTimestamp) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp insertDocsTs = Timestamp(20, 20);
    const Timestamp initIndexBuildTs = Timestamp(25, 25);
    const Timestamp commitIndexBuildTs = Timestamp(30, 30);
    const Timestamp readTs = Timestamp(30, 31);
    const BSONObj indexSpec = BSON("v" << 2 << "name"
                                       << "m_1"
                                       << "key" << BSON("m" << 1));

    createCollection(opCtx.get(), nss, createCollectionTs);
    _concurrentMultikeyIndexBuildAndEstablishConsistentCollection(
        opCtx.get(),
        nss,
        NamespaceStringOrUUID(nss),
        BSON("_id" << 0 << "m" << BSON_ARRAY(1 << 2 << 3)),
        indexSpec,
        insertDocsTs,
        initIndexBuildTs,
        commitIndexBuildTs,
        boost::make_optional(readTs),
        /*openSnapshotBeforeCommit=*/false,
        /*expectedExistence=*/true,
        /*expectedNumIndexes=*/1);
}

TEST_F(CollectionCatalogTimestampTest, ConcurrentCreateIndexAndOpenCollectionByUUIDBeforeCommit) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createXIndexTs = Timestamp(20, 20);
    const Timestamp createYIndexTs = Timestamp(30, 30);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createXIndexTs);
    UUID uuid =
        CollectionCatalog::get(opCtx.get())->lookupCollectionByNamespace(opCtx.get(), nss)->uuid();
    NamespaceStringOrUUID uuidWithDbName(nss.dbName(), uuid);

    // When the snapshot is opened right before the second index create is committed to the durable
    // catalog, the collection instance should not have the second index.
    concurrentCreateIndexAndEstablishConsistentCollection(opCtx.get(),
                                                          nss,
                                                          uuidWithDbName,
                                                          BSON("v" << 2 << "name"
                                                                   << "y_1"
                                                                   << "key" << BSON("y" << 1)),
                                                          createYIndexTs,
                                                          true,
                                                          true,
                                                          1);
}

TEST_F(CollectionCatalogTimestampTest, ConcurrentCreateIndexAndOpenCollectionByUUIDAfterCommit) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createXIndexTs = Timestamp(20, 20);
    const Timestamp createYIndexTs = Timestamp(30, 30);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createXIndexTs);
    UUID uuid =
        CollectionCatalog::get(opCtx.get())->lookupCollectionByNamespace(opCtx.get(), nss)->uuid();
    NamespaceStringOrUUID uuidWithDbName(nss.dbName(), uuid);

    // When the snapshot is opened right before the second index create is committed to the durable
    // catalog, the collection instance should have both indexes.
    concurrentCreateIndexAndEstablishConsistentCollection(opCtx.get(),
                                                          nss,
                                                          uuidWithDbName,
                                                          BSON("v" << 2 << "name"
                                                                   << "y_1"
                                                                   << "key" << BSON("y" << 1)),
                                                          createYIndexTs,
                                                          false,
                                                          true,
                                                          2);
}

TEST_F(CollectionCatalogTimestampTest, ConcurrentDropIndexAndOpenCollectionBeforeCommit) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createIndexTs = Timestamp(20, 20);
    const Timestamp dropIndexTs = Timestamp(30, 30);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createIndexTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "y_1"
                         << "key" << BSON("y" << 1)),
                createIndexTs);

    // When the snapshot is opened right before the index drop is committed to the durable
    // catalog, the collection instance should not have the second index.
    concurrentDropIndexAndEstablishConsistentCollection(
        opCtx.get(), nss, nss, "y_1", dropIndexTs, true, true, 2);
}

TEST_F(CollectionCatalogTimestampTest, ConcurrentDropIndexAndOpenCollectionAfterCommit) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createIndexTs = Timestamp(20, 20);
    const Timestamp dropIndexTs = Timestamp(30, 30);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createIndexTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "y_1"
                         << "key" << BSON("y" << 1)),
                createIndexTs);

    // When the snapshot is opened right before the index drop is committed to the durable
    // catalog, the collection instance should not have the second index.
    concurrentDropIndexAndEstablishConsistentCollection(
        opCtx.get(), nss, nss, "y_1", dropIndexTs, false, true, 1);
}

TEST_F(CollectionCatalogTimestampTest, ConcurrentDropIndexAndOpenCollectionByUUIDBeforeCommit) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createIndexTs = Timestamp(20, 20);
    const Timestamp dropIndexTs = Timestamp(30, 30);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createIndexTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "y_1"
                         << "key" << BSON("y" << 1)),
                createIndexTs);
    UUID uuid =
        CollectionCatalog::get(opCtx.get())->lookupCollectionByNamespace(opCtx.get(), nss)->uuid();
    NamespaceStringOrUUID uuidWithDbName(nss.dbName(), uuid);

    // When the snapshot is opened right before the index drop is committed to the durable
    // catalog, the collection instance should not have the second index.
    concurrentDropIndexAndEstablishConsistentCollection(
        opCtx.get(), nss, uuidWithDbName, "y_1", dropIndexTs, true, true, 2);
}

TEST_F(CollectionCatalogTimestampTest, ConcurrentDropIndexAndOpenCollectionByUUIDAfterCommit) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createIndexTs = Timestamp(20, 20);
    const Timestamp dropIndexTs = Timestamp(30, 30);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createIndexTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "y_1"
                         << "key" << BSON("y" << 1)),
                createIndexTs);
    UUID uuid =
        CollectionCatalog::get(opCtx.get())->lookupCollectionByNamespace(opCtx.get(), nss)->uuid();
    NamespaceStringOrUUID uuidWithDbName(nss.dbName(), uuid);

    // When the snapshot is opened right before the index drop is committed to the durable
    // catalog, the collection instance should not have the second index.
    concurrentDropIndexAndEstablishConsistentCollection(
        opCtx.get(), nss, uuidWithDbName, "y_1", dropIndexTs, false, true, 1);
}

TEST_F(CollectionCatalogTimestampTest, OpenCollectionBetweenIndexBuildInProgressAndReady) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createIndexTs = Timestamp(20, 20);
    const Timestamp indexReadyTs = Timestamp(30, 30);

    createCollection(opCtx.get(), nss, createCollectionTs);

    auto indexBuildBlock = createIndexWithoutFinishingBuild(opCtx.get(),
                                                            nss,
                                                            BSON("v" << 2 << "name"
                                                                     << "x_1"
                                                                     << "key" << BSON("x" << 1)),
                                                            createIndexTs);

    // Confirm openCollection with timestamp createCollectionTs indicates no indexes.
    {
        OneOffRead oor(opCtx.get(), createCollectionTs);
        Lock::GlobalLock globalLock(opCtx.get(), MODE_IS);

        auto coll = CollectionCatalog::get(opCtx.get())
                        ->establishConsistentCollection(opCtx.get(), nss, createCollectionTs);
        ASSERT(coll);
        ASSERT_EQ(coll->getIndexCatalog()->numIndexesReady(), 0);

        // Lookups from the catalog should return the newly opened collection.
        ASSERT_EQ(CollectionCatalog::get(opCtx.get())
                      ->lookupCollectionByNamespace(opCtx.get(), coll->ns()),
                  coll.get());
        ASSERT_EQ(
            CollectionCatalog::get(opCtx.get())->lookupCollectionByUUID(opCtx.get(), coll->uuid()),
            coll.get());
    }

    finishIndexBuild(opCtx.get(), nss, std::move(indexBuildBlock), indexReadyTs);

    // Confirm openCollection with timestamp createIndexTs returns the same value as before, once
    // the index build has finished (since it can no longer use the latest state).
    {
        OneOffRead oor(opCtx.get(), createIndexTs);
        Lock::GlobalLock globalLock(opCtx.get(), MODE_IS);

        auto coll = CollectionCatalog::get(opCtx.get())
                        ->establishConsistentCollection(opCtx.get(), nss, createIndexTs);
        ASSERT(coll);
        ASSERT_EQ(coll->getIndexCatalog()->numIndexesReady(), 0);

        // Lookups from the catalog should return the newly opened collection.
        ASSERT_EQ(CollectionCatalog::get(opCtx.get())
                      ->lookupCollectionByNamespace(opCtx.get(), coll->ns()),
                  coll.get());
        ASSERT_EQ(
            CollectionCatalog::get(opCtx.get())->lookupCollectionByUUID(opCtx.get(), coll->uuid()),
            coll.get());
    }
}

TEST_F(CollectionCatalogTimestampTest, ResolveNamespaceStringOrUUIDAtLatest) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const UUID uuid = createCollection(opCtx.get(), nss, createCollectionTs);
    const NamespaceStringOrUUID nssOrUUID = NamespaceStringOrUUID(nss.dbName(), uuid);

    NamespaceString resolvedNss =
        CollectionCatalog::get(opCtx.get())->resolveNamespaceStringOrUUID(opCtx.get(), nssOrUUID);
    ASSERT_EQ(resolvedNss, nss);

    const Timestamp dropCollectionTs = Timestamp(20, 20);
    dropCollection(opCtx.get(), nss, dropCollectionTs);

    // Resolving the UUID throws NamespaceNotFound as the collection is no longer in the latest
    // collection catalog.
    ASSERT_THROWS_CODE(
        CollectionCatalog::get(opCtx.get())->resolveNamespaceStringOrUUID(opCtx.get(), nssOrUUID),
        DBException,
        ErrorCodes::NamespaceNotFound);

    {
        OneOffRead oor(opCtx.get(), createCollectionTs);
        Lock::GlobalLock globalLock(opCtx.get(), MODE_IS);

        CollectionCatalog::get(opCtx.get())
            ->establishConsistentCollection(opCtx.get(), nss, createCollectionTs);

        // Resolving the UUID looks in OpenedCollections to try to resolve the UUID.
        resolvedNss = CollectionCatalog::get(opCtx.get())
                          ->resolveNamespaceStringOrUUID(opCtx.get(), nssOrUUID);
        ASSERT_EQ(resolvedNss, nss);
    }
}

TEST_F(CollectionCatalogTimestampTest, IndexCatalogEntryCopying) {
    const auto nss = NamespaceString::createNamespaceString_forTest("test.abc");
    createCollection(opCtx.get(), nss, Timestamp::min());

    {
        // Start but do not finish an index build.
        IndexSpec spec;
        spec.version(1).name("x_1").addKeys(BSON("x" << 1));
        auto desc = IndexDescriptor(IndexNames::BTREE, spec.toBSON());
        auto acq = acquireCollection(opCtx.get(),
                                     CollectionAcquisitionRequest::fromOpCtx(
                                         opCtx.get(), nss, AcquisitionPrerequisites::kWrite),
                                     MODE_X);
        WriteUnitOfWork wuow(opCtx.get());
        CollectionWriter writer{opCtx.get(), &acq};
        auto writableColl = writer.getWritableCollection(opCtx.get());
        ASSERT_OK(
            writableColl->prepareForIndexBuild(opCtx.get(), &desc, "index-ident", boost::none));
        wuow.commit();
    }

    // In a different client, open the latest collection instance and verify the index is not ready.
    auto newClient = opCtx->getServiceContext()->getService()->makeClient("alternativeClient");
    auto newOpCtx = newClient->makeOperationContext();
    auto latestCatalog = CollectionCatalog::latest(newOpCtx.get());
    auto latestColl =
        latestCatalog->establishConsistentCollection(newOpCtx.get(), nss, boost::none);

    ASSERT_EQ(1, latestColl->getIndexCatalog()->numIndexesTotal());
    ASSERT_EQ(0, latestColl->getIndexCatalog()->numIndexesReady());
    ASSERT_EQ(1, latestColl->getIndexCatalog()->numIndexesInProgress());
    const auto entry = latestColl->getIndexCatalog()->findIndexByName(
        newOpCtx.get(), "x_1", IndexCatalog::InclusionPolicy::kUnfinished);
    ASSERT(!entry->isReady());

    {
        // Now finish the index build on the original client.
        auto acq = acquireCollection(opCtx.get(),
                                     CollectionAcquisitionRequest::fromOpCtx(
                                         opCtx.get(), nss, AcquisitionPrerequisites::kWrite),
                                     MODE_X);
        WriteUnitOfWork wuow(opCtx.get());
        CollectionWriter writer{opCtx.get(), &acq};
        auto writableColl = writer.getWritableCollection(opCtx.get());
        auto writableEntry = writableColl->getIndexCatalog()->getWritableEntryByName(
            opCtx.get(), "x_1", IndexCatalog::InclusionPolicy::kUnfinished);
        ASSERT_NOT_EQUALS(entry->descriptor(), writableEntry->descriptor());
        writableColl->getIndexCatalog()->indexBuildSuccess(
            opCtx.get(), writableColl, writableEntry);
        ASSERT(writableEntry->isReady());
        wuow.commit();
    }

    // The index entry in the different client remains untouched.
    ASSERT_EQ(1, latestColl->getIndexCatalog()->numIndexesTotal());
    ASSERT_EQ(0, latestColl->getIndexCatalog()->numIndexesReady());
    ASSERT_EQ(1, latestColl->getIndexCatalog()->numIndexesInProgress());
    ASSERT(!entry->isReady());
}

TEST_F(CollectionCatalogTimestampTest, OpenCollectionAfterDropAndCreateWithSameNsAndUUID) {
    // Simulates a scenario where a collection was dropped and later recreated using the same
    // NS and UUID. This can be the case when moving collections to another replica set / shard and
    // then back to the original owner.
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    auto collUUID = UUID::gen();

    // Create and drop collection.
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp firstCollectionDropTs = Timestamp(20, 20);
    createCollectionWithUUID(opCtx.get(), nss, createCollectionTs, collUUID);

    const auto firstIdent = std::string{CollectionCatalog::get(opCtx.get())
                                            ->lookupCollectionByNamespace(opCtx.get(), nss)
                                            ->getRecordStore()
                                            ->getIdent()};

    dropCollection(opCtx.get(), nss, firstCollectionDropTs);

    // Recreate collection with same NS and UUID, at a later timestamp.
    const Timestamp createCollectionSecondTs = Timestamp(30, 30);
    createCollectionWithUUID(opCtx.get(), nss, createCollectionSecondTs, collUUID);

    auto latestCatalog = CollectionCatalog::get(opCtx.get());
    auto latestCollection = latestCatalog->lookupCollectionByNamespace(opCtx.get(), nss);
    const auto secondIdent = latestCollection->getRecordStore()->getIdent();

    // Open the collection at a point in-time before the drop.
    const Timestamp readTimestamp = Timestamp(15, 15);
    Lock::GlobalLock globalLock(opCtx.get(), MODE_IS);
    OneOffRead oor(opCtx.get(), readTimestamp);
    auto coll = CollectionCatalog::get(opCtx.get())
                    ->establishConsistentCollection(opCtx.get(), nss, readTimestamp);

    // The two collection idents are different, thus the RecordStore pointers must be different.
    ASSERT_NE(firstIdent, secondIdent);
    ASSERT_NE(coll->getRecordStore(), latestCollection->getRecordStore());

    // Open the PIT collection in another client.
    auto newClient = opCtx->getServiceContext()->getService()->makeClient("alternativeClient");
    auto newOpCtx = newClient->makeOperationContext();
    Lock::GlobalLock globalLockAlt(newOpCtx.get(), MODE_IS);
    OneOffRead oorAlt(newOpCtx.get(), readTimestamp);
    auto collAlt = CollectionCatalog::get(newOpCtx.get())
                       ->establishConsistentCollection(newOpCtx.get(), nss, readTimestamp);

    // Both PIT reads at the same timestamp should point to the same ident, but the RecordStore
    // pointer will be different. This is expected, as PIT created collections are local to the
    // operation. This is fine because the RecordStore is only ever used to read (it is not possible
    // to write in the past).
    ASSERT_EQ(coll->getRecordStore()->getIdent(), collAlt->getRecordStore()->getIdent());
    ASSERT_NE(coll->getRecordStore(), collAlt->getRecordStore());
}

TEST_F(CollectionCatalogTimestampTest, MixedModeWrites) {
    // This tests checks the following sequence: untimestamped collection create
    // -> timestamped drop -> untimestamped collection recreate.
    NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");

    // Initialize the oldest timestamp.
    {
        Lock::GlobalLock lk{opCtx.get(), MODE_IX};
        CollectionCatalog::write(opCtx.get(), [](CollectionCatalog& catalog) {
            catalog.catalogIdTracker().cleanup(Timestamp(1, 1));
        });
    }
    // Create and drop the collection. We have a time window where the namespace exists.
    createCollection(opCtx.get(), nss, Timestamp::min(), /*allowMixedModeWrites=*/true);
    dropCollection(opCtx.get(), nss, Timestamp(10, 10));

    // Before performing cleanup, re-create the collection.
    createCollection(opCtx.get(), nss, Timestamp::min(), /*allowMixedModeWrites=*/true);

    // Perform collection catalog cleanup.
    {
        Lock::GlobalLock lk{opCtx.get(), MODE_IX};
        CollectionCatalog::write(opCtx.get(), [](CollectionCatalog& catalog) {
            catalog.catalogIdTracker().cleanup(Timestamp(20, 20));
        });
    }
    // Drop the re-created collection.
    dropCollection(opCtx.get(), nss, Timestamp(30, 30));

    // Cleanup again.
    {
        Lock::GlobalLock lk{opCtx.get(), MODE_IX};
        CollectionCatalog::write(opCtx.get(), [](CollectionCatalog& catalog) {
            catalog.catalogIdTracker().cleanup(Timestamp(40, 40));
        });
    }
}

TEST(GetConfigDebugDumpTest, NonConfigDatabase) {
    // Run against a non-config database. It should always return boost::none.

    const auto resultNonConfig = catalog::getConfigDebugDump(
        kNoVersionContext, NamespaceString::createNamespaceString_forTest("nonConfig", "dummy"));
    ASSERT_FALSE(resultNonConfig);

    const auto resultNonConfigDatabases = catalog::getConfigDebugDump(
        kNoVersionContext,
        NamespaceString::createNamespaceString_forTest("nonConfig", "databases"));
    ASSERT_FALSE(resultNonConfigDatabases);
};

TEST(GetConfigDebugDumpTest, ConfigDatabase) {
    // Run against the config database. It should always return a result, and it should be true or
    // false depending on the collection.

    const auto resultNotListed = catalog::getConfigDebugDump(
        kNoVersionContext, NamespaceString::createNamespaceString_forTest("config", "dummy"));
    ASSERT_TRUE(resultNotListed);
    ASSERT_FALSE(*resultNotListed);

    const auto resultListed = catalog::getConfigDebugDump(
        kNoVersionContext, NamespaceString::createNamespaceString_forTest("config", "databases"));
    ASSERT_TRUE(resultListed);
    ASSERT_TRUE(*resultListed);
};

TEST(GetConfigDebugDumpTest, AuthoritativeShardCatalogCollections) {
    // The authoritative shard-local catalog collections (config.shard.catalog.*) hold authoritative
    // metadata that must be captured in a debug dump.
    for (const auto& coll :
         {"shard.catalog.databases", "shard.catalog.collections", "shard.catalog.chunks"}) {
        const auto result = catalog::getConfigDebugDump(
            kNoVersionContext, NamespaceString::createNamespaceString_forTest("config", coll));
        ASSERT_TRUE(result) << "Unexpected boost::none for config." << coll;
        ASSERT_TRUE(*result) << "Expected config." << coll << " to be included in the debug dump";
    }

    // The non-authoritative shard caches are rebuilt and must never be included in a debug dump.
    for (const auto& coll : {"cache.collections", "cache.databases"}) {
        const auto result = catalog::getConfigDebugDump(
            kNoVersionContext, NamespaceString::createNamespaceString_forTest("config", coll));
        ASSERT_TRUE(result) << "Unexpected boost::none for config." << coll;
        ASSERT_FALSE(*result) << "Expected config." << coll
                              << " to be excluded from the debug dump";
    }

    // config.placementHistory is derived/reconstructable and is deliberately excluded.
    const auto placementHistory = catalog::getConfigDebugDump(
        kNoVersionContext,
        NamespaceString::createNamespaceString_forTest("config", "placementHistory"));
    ASSERT_TRUE(placementHistory);
    ASSERT_FALSE(*placementHistory);
};

// TODO (SERVER-95599): remove once 9.0 becomes last LTS.
TEST(GetConfigDebugDumpTest, FeatureFlagDisabled) {
    // With the feature flag disabled, it should always return boost::none.

    unittest::ServerParameterGuard featureFlagScope("featureFlagConfigDebugDumpSupported", false);

    const auto resultNonConfig = catalog::getConfigDebugDump(
        kNoVersionContext, NamespaceString::createNamespaceString_forTest("nonConfig", "dummy"));
    ASSERT_FALSE(resultNonConfig);

    const auto resultNonConfigDatabases = catalog::getConfigDebugDump(
        kNoVersionContext,
        NamespaceString::createNamespaceString_forTest("nonConfig", "databases"));
    ASSERT_FALSE(resultNonConfigDatabases);

    const auto resultNotListed = catalog::getConfigDebugDump(
        kNoVersionContext, NamespaceString::createNamespaceString_forTest("config", "dummy"));
    ASSERT_FALSE(resultNotListed);

    const auto resultListed = catalog::getConfigDebugDump(
        kNoVersionContext, NamespaceString::createNamespaceString_forTest("config", "databases"));
    ASSERT_FALSE(resultListed);
};

// Tests for PIT reads racing with pending DDL operations (SERVER-96916).
// These verify that establishConsistentCollection returns the correct Collection state when a
// concurrent DDL has committed to the durable catalog but not yet published to the in-memory
// catalog, and the reader uses a specific readTimestamp.

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentCreateCollectionAndOpenCollectionAfterCommitAtDdlTimestamp) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);

    concurrentCreateCollectionAndEstablishConsistentCollection(
        opCtx.get(),
        nss,
        boost::none,
        createCollectionTs,
        false,
        true,
        0,
        boost::make_optional(createCollectionTs));
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentCreateCollectionAndOpenCollectionByUUIDAfterCommitAtDdlTimestamp) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    UUID uuid = UUID::gen();

    concurrentCreateCollectionAndEstablishConsistentCollection(
        opCtx.get(),
        nss,
        uuid,
        createCollectionTs,
        false,
        true,
        0,
        boost::make_optional(createCollectionTs));
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentDropCollectionAndOpenCollectionBeforeCommitBeforeDdlTimestamp) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp dropCollectionTs = Timestamp(20, 20);
    const Timestamp readTs = Timestamp(15, 15);

    createCollection(opCtx.get(), nss, createCollectionTs);

    concurrentDropCollectionAndEstablishConsistentCollection(
        opCtx.get(), nss, nss, dropCollectionTs, true, true, 0, boost::make_optional(readTs));
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentDropCollectionAndOpenCollectionAfterCommitAfterDdlTimestamp) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp dropCollectionTs = Timestamp(20, 20);
    const Timestamp readTs = Timestamp(25, 25);

    createCollection(opCtx.get(), nss, createCollectionTs);

    concurrentDropCollectionAndEstablishConsistentCollection(
        opCtx.get(), nss, nss, dropCollectionTs, false, false, 0, boost::make_optional(readTs));
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentDropCollectionAndOpenCollectionByUUIDAfterCommitBeforeDdlTimestamp) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp dropCollectionTs = Timestamp(20, 20);
    const Timestamp readTs = Timestamp(15, 15);

    createCollection(opCtx.get(), nss, createCollectionTs);
    UUID uuid =
        CollectionCatalog::get(opCtx.get())->lookupCollectionByNamespace(opCtx.get(), nss)->uuid();
    NamespaceStringOrUUID uuidWithDbName(nss.dbName(), uuid);

    concurrentDropCollectionAndEstablishConsistentCollection(opCtx.get(),
                                                             nss,
                                                             uuidWithDbName,
                                                             dropCollectionTs,
                                                             false,
                                                             true,
                                                             0,
                                                             boost::make_optional(readTs));
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentDropCollectionAndOpenCollectionByUUIDAfterCommitAfterDdlTimestamp) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp dropCollectionTs = Timestamp(20, 20);
    const Timestamp readTs = Timestamp(25, 25);

    createCollection(opCtx.get(), nss, createCollectionTs);
    UUID uuid =
        CollectionCatalog::get(opCtx.get())->lookupCollectionByNamespace(opCtx.get(), nss)->uuid();
    NamespaceStringOrUUID uuidWithDbName(nss.dbName(), uuid);

    concurrentDropCollectionAndEstablishConsistentCollection(opCtx.get(),
                                                             nss,
                                                             uuidWithDbName,
                                                             dropCollectionTs,
                                                             false,
                                                             false,
                                                             0,
                                                             boost::make_optional(readTs));
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentRenameCollectionAndOpenCollectionWithOriginalNameAfterCommitAtDdlTimestamp) {
    const NamespaceString originalNss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString newNss = NamespaceString::createNamespaceString_forTest("a.c");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp renameCollectionTs = Timestamp(20, 20);

    createCollection(opCtx.get(), originalNss, createCollectionTs);

    concurrentRenameCollectionAndEstablishConsistentCollection(
        opCtx.get(),
        originalNss,
        newNss,
        originalNss,
        renameCollectionTs,
        false,
        false,
        0,
        {},
        boost::make_optional(renameCollectionTs));
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentRenameCollectionAndOpenCollectionWithOriginalNameBeforeCommitBeforeDdlTimestamp) {
    const NamespaceString originalNss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString newNss = NamespaceString::createNamespaceString_forTest("a.c");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp renameCollectionTs = Timestamp(20, 20);
    const Timestamp readTs = Timestamp(15, 15);

    createCollection(opCtx.get(), originalNss, createCollectionTs);

    concurrentRenameCollectionAndEstablishConsistentCollection(opCtx.get(),
                                                               originalNss,
                                                               newNss,
                                                               originalNss,
                                                               renameCollectionTs,
                                                               true,
                                                               true,
                                                               0,
                                                               {},
                                                               boost::make_optional(readTs));
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentRenameCollectionAndOpenCollectionWithNewNameBeforeCommitBeforeDdlTimestamp) {
    const NamespaceString originalNss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString newNss = NamespaceString::createNamespaceString_forTest("a.c");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp renameCollectionTs = Timestamp(20, 20);
    const Timestamp readTs = Timestamp(15, 15);

    createCollection(opCtx.get(), originalNss, createCollectionTs);

    concurrentRenameCollectionAndEstablishConsistentCollection(opCtx.get(),
                                                               originalNss,
                                                               newNss,
                                                               newNss,
                                                               renameCollectionTs,
                                                               true,
                                                               false,
                                                               0,
                                                               {},
                                                               boost::make_optional(readTs));
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentRenameCollectionAndOpenCollectionWithNewNameAfterCommitAtDdlTimestamp) {
    const NamespaceString originalNss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString newNss = NamespaceString::createNamespaceString_forTest("a.c");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp renameCollectionTs = Timestamp(20, 20);

    createCollection(opCtx.get(), originalNss, createCollectionTs);

    concurrentRenameCollectionAndEstablishConsistentCollection(
        opCtx.get(),
        originalNss,
        newNss,
        newNss,
        renameCollectionTs,
        false,
        true,
        0,
        {},
        boost::make_optional(renameCollectionTs));
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentRenameCollectionAndOpenCollectionWithUUIDAfterCommitAtDdlTimestamp) {
    const NamespaceString originalNss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString newNss = NamespaceString::createNamespaceString_forTest("a.c");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp renameCollectionTs = Timestamp(20, 20);

    createCollection(opCtx.get(), originalNss, createCollectionTs);
    UUID uuid = CollectionCatalog::get(opCtx.get())
                    ->lookupCollectionByNamespace(opCtx.get(), originalNss)
                    ->uuid();
    NamespaceStringOrUUID uuidWithDbName(originalNss.dbName(), uuid);

    concurrentRenameCollectionAndEstablishConsistentCollection(
        opCtx.get(),
        originalNss,
        newNss,
        uuidWithDbName,
        renameCollectionTs,
        false,
        true,
        0,
        {},
        boost::make_optional(renameCollectionTs));
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentRenameCollectionAndOpenCollectionWithUUIDBeforeCommitBeforeDdlTimestamp) {
    const NamespaceString originalNss = NamespaceString::createNamespaceString_forTest("a.b");
    const NamespaceString newNss = NamespaceString::createNamespaceString_forTest("a.c");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp renameCollectionTs = Timestamp(20, 20);
    const Timestamp readTs = Timestamp(15, 15);

    createCollection(opCtx.get(), originalNss, createCollectionTs);
    UUID uuid = CollectionCatalog::get(opCtx.get())
                    ->lookupCollectionByNamespace(opCtx.get(), originalNss)
                    ->uuid();
    NamespaceStringOrUUID uuidWithDbName(originalNss.dbName(), uuid);

    concurrentRenameCollectionAndEstablishConsistentCollection(opCtx.get(),
                                                               originalNss,
                                                               newNss,
                                                               uuidWithDbName,
                                                               renameCollectionTs,
                                                               true,
                                                               true,
                                                               0,
                                                               {},
                                                               boost::make_optional(readTs));
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentCreateIndexAndOpenCollectionAfterCommitBeforeDdlTimestamp) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createXIndexTs = Timestamp(20, 20);
    const Timestamp createYIndexTs = Timestamp(30, 30);
    const Timestamp readTs = Timestamp(25, 25);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createXIndexTs);

    concurrentCreateIndexAndEstablishConsistentCollection(opCtx.get(),
                                                          nss,
                                                          nss,
                                                          BSON("v" << 2 << "name"
                                                                   << "y_1"
                                                                   << "key" << BSON("y" << 1)),
                                                          createYIndexTs,
                                                          false,
                                                          true,
                                                          1,
                                                          {},
                                                          boost::make_optional(readTs));
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentCreateIndexAndOpenCollectionByUUIDAfterCommitBeforeDdlTimestamp) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createXIndexTs = Timestamp(20, 20);
    const Timestamp createYIndexTs = Timestamp(30, 30);
    const Timestamp readTs = Timestamp(25, 25);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createXIndexTs);

    UUID uuid =
        CollectionCatalog::get(opCtx.get())->lookupCollectionByNamespace(opCtx.get(), nss)->uuid();
    NamespaceStringOrUUID uuidWithDbName(nss.dbName(), uuid);

    concurrentCreateIndexAndEstablishConsistentCollection(opCtx.get(),
                                                          nss,
                                                          uuidWithDbName,
                                                          BSON("v" << 2 << "name"
                                                                   << "y_1"
                                                                   << "key" << BSON("y" << 1)),
                                                          createYIndexTs,
                                                          false,
                                                          true,
                                                          1,
                                                          {},
                                                          boost::make_optional(readTs));
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentDropIndexAndOpenCollectionBeforeCommitBeforeDdlTimestamp) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createIndexTs = Timestamp(20, 20);
    const Timestamp dropIndexTs = Timestamp(30, 30);
    const Timestamp readTs = Timestamp(25, 25);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createIndexTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "y_1"
                         << "key" << BSON("y" << 1)),
                createIndexTs);

    concurrentDropIndexAndEstablishConsistentCollection(
        opCtx.get(), nss, nss, "y_1", dropIndexTs, true, true, 2, {}, boost::make_optional(readTs));
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentDropIndexAndOpenCollectionAfterCommitBeforeDdlTimestamp) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createIndexTs = Timestamp(20, 20);
    const Timestamp dropIndexTs = Timestamp(30, 30);
    const Timestamp readTs = Timestamp(25, 25);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createIndexTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "y_1"
                         << "key" << BSON("y" << 1)),
                createIndexTs);

    concurrentDropIndexAndEstablishConsistentCollection(opCtx.get(),
                                                        nss,
                                                        nss,
                                                        "y_1",
                                                        dropIndexTs,
                                                        false,
                                                        true,
                                                        2,
                                                        {},
                                                        boost::make_optional(readTs));
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentDropIndexAndOpenCollectionByUUIDAfterCommitBeforeDdlTimestamp) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp createIndexTs = Timestamp(20, 20);
    const Timestamp dropIndexTs = Timestamp(30, 30);
    const Timestamp readTs = Timestamp(25, 25);

    createCollection(opCtx.get(), nss, createCollectionTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "x_1"
                         << "key" << BSON("x" << 1)),
                createIndexTs);
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name"
                         << "y_1"
                         << "key" << BSON("y" << 1)),
                createIndexTs);

    UUID uuid =
        CollectionCatalog::get(opCtx.get())->lookupCollectionByNamespace(opCtx.get(), nss)->uuid();
    NamespaceStringOrUUID uuidWithDbName(nss.dbName(), uuid);

    concurrentDropIndexAndEstablishConsistentCollection(opCtx.get(),
                                                        nss,
                                                        uuidWithDbName,
                                                        "y_1",
                                                        dropIndexTs,
                                                        false,
                                                        true,
                                                        2,
                                                        {},
                                                        boost::make_optional(readTs));
}

TEST_F(CollectionCatalogTimestampTest,
       ConcurrentDropAndRecreateCollectionAndOpenCollectionAtOldTimestamp) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp dropCollectionTs = Timestamp(20, 20);
    const Timestamp recreateTs = Timestamp(30, 30);
    const Timestamp readTs = Timestamp(15, 15);

    createCollection(opCtx.get(), nss, createCollectionTs);
    dropCollection(opCtx.get(), nss, dropCollectionTs);

    // Concurrently create a new collection with the same namespace (pending, not published) and
    // read at a timestamp when the OLD collection existed. The old collection's ident is still in
    // the drop-pending reaper, so _createPITCollectionFromDropPendingIdent succeeds and the
    // pending collection fallback is not reached. This test verifies the overall flow works.
    concurrentCreateCollectionAndEstablishConsistentCollection(
        opCtx.get(), nss, boost::none, recreateTs, false, true, 0, boost::make_optional(readTs));
}

TEST_F(CollectionCatalogTimestampTest, ConcurrentRecreateWithReapedIdentDoesNotCrash) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const Timestamp createCollectionTs = Timestamp(10, 10);
    const Timestamp dropCollectionTs = Timestamp(20, 20);
    const Timestamp recreateTs = Timestamp(30, 30);
    const Timestamp readTs = Timestamp(15, 15);

    createCollection(opCtx.get(), nss, createCollectionTs);
    dropCollection(opCtx.get(), nss, dropCollectionTs);

    // Simulate the ident having been reaped by the checkpoint thread. With this failpoint active,
    // _createPITCollectionFromDropPendingIdent returns nullptr as if the ident was removed from
    // the drop-pending reaper.
    auto fp = globalFailPointRegistry().find("failToCreatePITCollectionFromDropPendingIdent");
    fp->setMode(FailPoint::alwaysOn);

    // Concurrently create a new collection with the same namespace. The pending collection has
    // different metadata (different UUID) than the old catalog entry at readTs. With the ident
    // "reaped", establishConsistentCollection must throw SnapshotUnavailable.
    {
        ConcurrentDDL ddl(getServiceContext(), recreateTs, [&nss](OperationContext* opCtx) {
            auto acq = acquireCollection(opCtx,
                                         CollectionAcquisitionRequest::fromOpCtx(
                                             opCtx, nss, AcquisitionPrerequisites::kWrite),
                                         MODE_IX);
            DatabaseHolder::get(opCtx)->openDb(opCtx, nss.dbName());

            CollectionOptions options;
            options.uuid.emplace(UUID::gen());

            auto storageEngine = opCtx->getServiceContext()->getStorageEngine();
            const auto ident = storageEngine->generateNewCollectionIdent(nss.dbName());
            auto mdbCatalog = storageEngine->getMDBCatalog();
            const auto catalogId = mdbCatalog->reserveCatalogId(opCtx);
            auto rs = unittest::assertGet(durable_catalog::createCollection(
                opCtx, catalogId, nss, ident, options, mdbCatalog));
            auto catalogEntry =
                durable_catalog::getParsedCatalogEntry(opCtx, catalogId, mdbCatalog);
            auto metadata = catalogEntry->metadata;
            std::shared_ptr<Collection> ownedCollection = Collection::Factory::get(opCtx)->make(
                opCtx, nss, catalogId, metadata, std::move(rs));
            ownedCollection->init(opCtx);
            CollectionCatalog::get(opCtx)->onCreateCollection(opCtx, std::move(ownedCollection));
        });

        ddl.hangAfterCommit();

        {
            OneOffRead oor(opCtx.get(), readTs);
            Lock::GlobalLock globalLock(opCtx.get(), MODE_IS);
            ASSERT_THROWS_CODE(CollectionCatalog::get(opCtx.get())
                                   ->establishConsistentCollection(opCtx.get(), nss, readTs),
                               DBException,
                               ErrorCodes::SnapshotUnavailable);
        }
    }

    fp->setMode(FailPoint::off);
}

// Foreign key tests that create and drop collections through DDL write units of work.
class CollectionCatalogForeignKeyTimestampTest
    : public ForeignKeyFixture<CollectionCatalogTimestampTest> {
protected:
    // Commits a create of 'nss' with foreign keys to 'parents'.
    UUID createCollectionWithParents(const NamespaceString& nss,
                                     Timestamp timestamp,
                                     std::initializer_list<UUID> parents) {
        return createCollection(opCtx.get(),
                                nss,
                                timestamp,
                                /*allowMixedModeWrites=*/false,
                                collectionOptionsWithForeignKeyConstraints(parents));
    }

    // Reads the inbound constraints of 'parent' from the latest catalog under the caller's locks.
    void assertInbound(const UUID& parent, std::initializer_list<UUID> children) {
        const auto* collection =
            CollectionCatalog::latest(opCtx.get())->lookupCollectionByUUID(opCtx.get(), parent);
        ASSERT(collection);
        assertChildren(CollectionCatalog::getInboundForeignKeyConstraints(opCtx.get(), *collection),
                       children);
    }

    // Acquires 'nss' for read in MODE_IS and for write in any other mode.
    CollectionAcquisition acquire(const NamespaceString& nss, LockMode mode) {
        const auto operationType =
            mode == MODE_IS ? AcquisitionPrerequisites::kRead : AcquisitionPrerequisites::kWrite;
        return acquireCollection(
            opCtx.get(),
            CollectionAcquisitionRequest::fromOpCtx(opCtx.get(), nss, operationType),
            mode);
    }
};

TEST_F(CollectionCatalogForeignKeyTimestampTest, CreatePublishesOnlyOnCommit) {
    const auto parentNss = NamespaceString::createNamespaceString_forTest("fk.parent");
    const auto childNss = NamespaceString::createNamespaceString_forTest("fk.child");
    const auto parentUUID = createCollection(opCtx.get(), parentNss, Timestamp(10, 10));
    const auto childUUID = UUID::gen();
    const auto parentAcquisition = acquire(parentNss, MODE_X);
    const auto* parent =
        CollectionCatalog::latest(opCtx.get())->lookupCollectionByUUID(opCtx.get(), parentUUID);

    // Abort a create after catalog pre-commit; its inbound reference must not become visible.
    {
        boost::optional<WriteUnitOfWork> wuow;
        createCollectionWithUUIDAndLeaveUncommitted(
            opCtx.get(),
            childNss,
            Timestamp(20, 20),
            childUUID,
            wuow,
            collectionOptionsWithForeignKeyConstraints({parentUUID}));
        assertInbound(parentUUID, {});
        rollbackAfterCatalogPrecommit(wuow);
    }
    const auto afterAbort = CollectionCatalog::latest(opCtx.get());
    ASSERT_FALSE(afterAbort->lookupCollectionByUUID(opCtx.get(), childUUID));
    assertInbound(parentUUID, {});

    // A committed create publishes the reference.
    createCollectionWithUUID(opCtx.get(),
                             childNss,
                             Timestamp(30, 30),
                             childUUID,
                             collectionOptionsWithForeignKeyConstraints({parentUUID}));
    const auto afterCreate = CollectionCatalog::latest(opCtx.get());
    assertInbound(parentUUID, {childUUID});
    // Only the reverse index changes, so writes to the parent from an older catalog still pass
    // isLatestCollection.
    ASSERT_EQ(afterCreate->lookupCollectionByUUID(opCtx.get(), parentUUID), parent);
    ASSERT(afterCreate->lookupCollectionByUUID(opCtx.get(), childUUID));
}

TEST_F(CollectionCatalogForeignKeyTimestampTest, CreateSelfReferencingCollection) {
    const auto nss = NamespaceString::createNamespaceString_forTest("fk_self.coll");
    const auto uuid = UUID::gen();
    {
        // The collection is its own parent, so the create holds the parent lock on itself.
        const auto acquisition = acquire(nss, MODE_X);
        createCollectionWithUUID(opCtx.get(),
                                 nss,
                                 Timestamp(20, 20),
                                 uuid,
                                 collectionOptionsWithForeignKeyConstraints({uuid}));
    }
    const auto reader = acquire(nss, MODE_IS);
    assertInbound(uuid, {uuid});
}

TEST_F(CollectionCatalogForeignKeyTimestampTest, ConcurrentCreatesPreserveInboundMap) {
    const auto firstParentNss =
        NamespaceString::createNamespaceString_forTest("fk_concurrent.parentA");
    const auto secondParentNss =
        NamespaceString::createNamespaceString_forTest("fk_concurrent.parentB");
    const auto firstChildNss =
        NamespaceString::createNamespaceString_forTest("fk_concurrent.childA");
    const auto secondChildNss =
        NamespaceString::createNamespaceString_forTest("fk_concurrent.childB");
    const auto firstParentUUID = createCollection(opCtx.get(), firstParentNss, Timestamp(10, 10));
    const auto secondParentUUID = createCollection(opCtx.get(), secondParentNss, Timestamp(11, 11));
    const auto firstChildUUID = UUID::gen();

    // Pause the first create after it prepares catalog state but before its durable commit.
    boost::optional<ConcurrentDDL> firstCreate;
    firstCreate.emplace(getServiceContext(), Timestamp(20, 20), [&](OperationContext* writeOpCtx) {
        const auto parentAcquisition =
            acquireCollection(writeOpCtx,
                              CollectionAcquisitionRequest::fromOpCtx(
                                  writeOpCtx, firstParentNss, AcquisitionPrerequisites::kWrite),
                              MODE_X);
        recreateCollectionWithUUIDInCurrentWUOW(
            writeOpCtx,
            firstChildNss,
            firstChildUUID,
            collectionOptionsWithForeignKeyConstraints({firstParentUUID}));
    });
    firstCreate->hangAfterPreCommit();

    // Separate parent MODE_X locks let the second create commit while the first is paused.
    const auto secondParentAcquisition = acquire(secondParentNss, MODE_X);
    const auto secondChildUUID =
        createCollectionWithParents(secondChildNss, Timestamp(30, 30), {secondParentUUID});
    assertInbound(secondParentUUID, {secondChildUUID});

    // Publishing the first create must merge its reference without losing the second create's
    // entry.
    firstCreate.reset();
    const auto firstParentAcquisition = acquire(firstParentNss, MODE_X);
    assertInbound(firstParentUUID, {firstChildUUID});
    assertInbound(secondParentUUID, {secondChildUUID});

    // Drop each child to check that each parent's entry changes on its own.
    dropCollection(opCtx.get(), firstChildNss, Timestamp(40, 40));
    assertInbound(firstParentUUID, {});
    assertInbound(secondParentUUID, {secondChildUUID});

    dropCollection(opCtx.get(), secondChildNss, Timestamp(50, 50));
    assertInbound(firstParentUUID, {});
    assertInbound(secondParentUUID, {});
}

TEST_F(CollectionCatalogForeignKeyTimestampTest, DropPublishesOnlyOnCommit) {
    const auto parentNss = NamespaceString::createNamespaceString_forTest("fk.parent");
    const auto childNss = NamespaceString::createNamespaceString_forTest("fk.child");
    const auto parentUUID = createCollection(opCtx.get(), parentNss, Timestamp(10, 10));
    const auto parentAcquisition = acquire(parentNss, MODE_X);
    const auto childUUID = createCollectionWithParents(childNss, Timestamp(20, 20), {parentUUID});
    assertInbound(parentUUID, {childUUID});

    // Keep the child reference visible until the drop commits.
    {
        boost::optional<WriteUnitOfWork> wuow;
        dropCollectionAndLeaveUncommitted(opCtx.get(), childNss, Timestamp(40, 40), wuow);
        assertInbound(parentUUID, {childUUID});
        wuow->commit();
    }
    const auto afterDrop = CollectionCatalog::latest(opCtx.get());
    ASSERT_FALSE(afterDrop->lookupCollectionByUUID(opCtx.get(), childUUID));
    assertInbound(parentUUID, {});
}

TEST_F(CollectionCatalogForeignKeyTimestampTest, AbortedDropPreservesInboundState) {
    const auto parentNss = NamespaceString::createNamespaceString_forTest("fk.parent");
    const auto childNss = NamespaceString::createNamespaceString_forTest("fk.child");
    const auto parentUUID = createCollection(opCtx.get(), parentNss, Timestamp(10, 10));
    const auto parentAcquisition = acquire(parentNss, MODE_X);
    const auto childUUID = createCollectionWithParents(childNss, Timestamp(20, 20), {parentUUID});
    // A drop rolled back after catalog pre-commit must keep both the child and its parent's inbound
    // reference.
    {
        boost::optional<WriteUnitOfWork> wuow;
        dropCollectionAndLeaveUncommitted(opCtx.get(), childNss, Timestamp(30, 30), wuow);
        assertInbound(parentUUID, {childUUID});
        rollbackAfterCatalogPrecommit(wuow);
    }
    const auto afterAbort = CollectionCatalog::latest(opCtx.get());
    ASSERT(afterAbort->lookupCollectionByUUID(opCtx.get(), childUUID));
    assertInbound(parentUUID, {childUUID});
}

TEST_F(CollectionCatalogForeignKeyTimestampTest, UpdateWithExclusiveParentCollectionLock) {
    const auto parentNss = NamespaceString::createNamespaceString_forTest("fk_lock.parent");
    const auto childNss = NamespaceString::createNamespaceString_forTest("fk_lock.child");
    const auto parentUUID = createCollection(opCtx.get(), parentNss, Timestamp(10, 10));
    // A collection MODE_X lock on the parent is sufficient; no global write lock is required.
    const auto parentAcquisition = acquire(parentNss, MODE_X);
    const auto childUUID = createCollectionWithParents(childNss, Timestamp(20, 20), {parentUUID});
    assertInbound(parentUUID, {childUUID});
    dropCollection(opCtx.get(), childNss, Timestamp(30, 30));
    assertInbound(parentUUID, {});
}

TEST_F(CollectionCatalogForeignKeyTimestampTest, LookupReadsLatestCatalog) {
    const auto parentNss = NamespaceString::createNamespaceString_forTest("fk_latest.parent");
    const auto childNss = NamespaceString::createNamespaceString_forTest("fk_latest.child");
    const auto parentUUID = createCollection(opCtx.get(), parentNss, Timestamp(10, 10));
    const auto beforeCreate = CollectionCatalog::latest(opCtx.get());
    const auto childUUID = [&] {
        const auto parentAcquisition = acquire(parentNss, MODE_X);
        return createCollectionWithParents(childNss, Timestamp(20, 20), {parentUUID});
    }();

    // A transaction stashes its catalog when it starts; the lookup must still read the latest
    // catalog.
    shard_role_details::getRecoveryUnit(opCtx.get())->preallocateSnapshot();
    CollectionCatalog::stash(opCtx.get(), beforeCreate);
    const auto reader = acquire(parentNss, MODE_IS);
    ASSERT_EQ(CollectionCatalog::get(opCtx.get()), beforeCreate);
    assertChildren(CollectionCatalog::getInboundForeignKeyConstraints(
                       opCtx.get(), *reader.getCollectionPtr().get()),
                   {childUUID});
}

TEST_F(CollectionCatalogForeignKeyTimestampTest, InboundForeignKeysRequireCollectionLock) {
    const auto nss = NamespaceString::createNamespaceString_forTest("fk.parent");
    const auto uuid = createCollection(opCtx.get(), nss, Timestamp(10, 10));
    // Direct catalog lookup does not acquire the collection lock required by the inbound getter.
    const auto latest = CollectionCatalog::latest(opCtx.get());
    ASSERT_TASSERT_CODE(CollectionCatalog::getInboundForeignKeyConstraints(
                            opCtx.get(), *latest->lookupCollectionByUUID(opCtx.get(), uuid)),
                        13719200);
}

TEST_F(CollectionCatalogForeignKeyTimestampTest, InboundForeignKeysRequireLatestInstance) {
    const auto nss = NamespaceString::createNamespaceString_forTest("fk_instance.parent");
    createCollection(opCtx.get(), nss, Timestamp(10, 10));
    const auto beforeIndex = CollectionCatalog::latest(opCtx.get());
    const auto* staleParent = beforeIndex->lookupCollectionByNamespace(opCtx.get(), nss);
    // Creating an index publishes a new instance of the collection.
    createIndex(opCtx.get(),
                nss,
                BSON("v" << 2 << "name" << "x_1" << "key" << BSON("x" << 1)),
                Timestamp(20, 20));
    const auto reader = acquire(nss, MODE_IS);
    ASSERT_NE(reader.getCollectionPtr().get(), staleParent);
    ASSERT_TASSERT_CODE(
        CollectionCatalog::getInboundForeignKeyConstraints(opCtx.get(), *staleParent), 13719201);
}

using CollectionCatalogForeignKeyDeathTest = CollectionCatalogForeignKeyTimestampTest;

DEATH_TEST_F(CollectionCatalogForeignKeyDeathTest,
             CreatingForeignKeysRequiresExclusiveParentLock,
             "requires the parent collection MODE_X lock") {
    const auto parentNss = NamespaceString::createNamespaceString_forTest("fk_lock_create.parent");
    const auto childNss = NamespaceString::createNamespaceString_forTest("fk_lock_create.child");
    const auto parentUUID = createCollection(opCtx.get(), parentNss, Timestamp(10, 10));
    const auto parentAcquisition = acquire(parentNss, MODE_IX);
    createCollectionWithParents(childNss, Timestamp(20, 20), {parentUUID});
}

DEATH_TEST_F(CollectionCatalogForeignKeyDeathTest,
             DroppingForeignKeysRequiresExclusiveParentLock,
             "requires the parent collection MODE_X lock") {
    const auto parentNss = NamespaceString::createNamespaceString_forTest("fk_lock_drop.parent");
    const auto childNss = NamespaceString::createNamespaceString_forTest("fk_lock_drop.child");
    const auto parentUUID = createCollection(opCtx.get(), parentNss, Timestamp(10, 10));
    // Create the child with the required parent lock so setup does not trigger the assertion.
    {
        const auto parentAcquisition = acquire(parentNss, MODE_X);
        createCollectionWithParents(childNss, Timestamp(20, 20), {parentUUID});
    }
    const auto parentAcquisition = acquire(parentNss, MODE_IX);
    dropCollection(opCtx.get(), childNss, Timestamp(30, 30));
}

}  // namespace
}  // namespace mongo
