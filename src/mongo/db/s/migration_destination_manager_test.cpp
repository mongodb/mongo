// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/s/migration_destination_manager.h"

#include "mongo/db/index_builds/index_builds_common.h"
#include "mongo/db/op_observer/op_observer_noop.h"
#include "mongo/db/op_observer/op_observer_registry.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/storage/exceptions.h"
#include "mongo/db/shard_role/shard_catalog/collection_catalog.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog.h"


#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/oid.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/cancelable_operation_context.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/global_catalog/type_chunk.h"
#include "mongo/db/index/index_constants.h"
#include "mongo/db/router_role/routing_cache/catalog_cache_test_fixture.h"
#include "mongo/db/service_context.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/db/sharding_environment/shard_server_test_fixture.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/topology/vector_clock/vector_clock_mutable.h"
#include "mongo/executor/network_test_env.h"
#include "mongo/executor/remote_command_request.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/executor_test_util.h"
#include "mongo/util/net/hostandport.h"
#include "mongo/util/str.h"

#include <system_error>

#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional/optional.hpp>
// IWYU pragma: no_include "cxxabi.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest

namespace mongo {
namespace {
using namespace std::literals::string_view_literals;

const ShardId kRecipientShard("recipientShard");
const ShardId kOtherShard("otherShard");

class MigrationDestinationManagerTest : public ShardServerTestFixture {
protected:
    /**
     * Instantiates a BSON object in which both "_id" and "X" are set to value.
     */
    static BSONObj createDocument(int value) {
        return BSON("_id" << value << "X" << value);
    }

    /**
     * Inserts a document into config.shard.catalog.chunks (ChunkType::toConfigBSON layout) for
     * 'collUuid' over the range [min, max), currently owned by 'currentShard', with the given
     * 'history' entries expressed as {validAfter, owningShard} pairs listed newest-first.
     *
     * Shard identity is written as a bare string, exactly as the shard catalog stores a shard name.
     */
    void insertShardCatalogChunk(const UUID& collUuid,
                                 const BSONObj& min,
                                 const BSONObj& max,
                                 const ShardId& currentShard,
                                 const std::vector<std::pair<Timestamp, ShardId>>& history) {
        BSONArrayBuilder historyBuilder;
        for (const auto& [validAfter, shard] : history) {
            BSONObjBuilder entry;
            entry.append(ChunkHistoryBase::kValidAfterFieldName, validAfter);
            entry.append(ChunkHistoryBase::kShardFieldName, shard.toString());
            historyBuilder.append(entry.obj());
        }

        const auto onCurrentShardSince = history.empty() ? Timestamp(1, 1) : history.front().first;
        BSONObjBuilder builder;
        builder.append(ChunkType::name.name(), OID::gen());
        collUuid.appendToBuilder(&builder, ChunkType::collectionUUID.name());
        builder.append(ChunkType::min.name(), min);
        builder.append(ChunkType::max.name(), max);
        builder.append(ChunkType::shard.name(), currentShard.toString());
        builder.append("lastmod", Timestamp(1, 1));
        builder.append(ChunkType::onCurrentShardSince.name(), onCurrentShardSince);
        builder.append(ChunkType::history.name(), historyBuilder.arr());

        DBDirectClient client(operationContext());
        client.insert(NamespaceString::kConfigShardCatalogChunksNamespace, builder.obj());
    }

    /**
     * Forces the storage engine's oldest timestamp, which is the lower bound of point-in-time
     * (PIT) reachability that the check under test compares chunk history against. Self-validates
     * that the value took effect in this fixture.
     */
    void setOldestTimestamp(Timestamp ts) {
        auto* storageEngine = getServiceContext()->getStorageEngine();
        storageEngine->setOldestTimestamp(ts, /*force=*/true);
        ASSERT_EQ(storageEngine->getOldestTimestamp(), ts);
    }

    bool hasConflict(const UUID& collUuid,
                     const ChunkRange& span,
                     const ShardId& recipient = kRecipientShard) {
        return MigrationDestinationManager::migrationWouldDropPITHistory(
            operationContext(), collUuid, recipient, span);
    }

    /**
     * Creates a list of documents to clone.
     */
    static std::vector<BSONObj> createDocumentsToClone() {
        return {createDocument(1), createDocument(2), createDocument(3)};
    }

    /**
     * Creates a list of documents to clone and converts it to a BSONArray.
     */
    static BSONArray createDocumentsToCloneArray() {
        BSONArrayBuilder arrayBuilder;
        for (auto& doc : createDocumentsToClone()) {
            arrayBuilder.append(doc);
        }
        return arrayBuilder.arr();
    }
};

// Tests that documents will ferry from the fetch logic to the insert logic successfully.
TEST_F(MigrationDestinationManagerTest, CloneDocumentsFromDonorWorksCorrectly) {
    bool ranOnce = false;

    auto fetchBatchFn = [&](OperationContext* opCtx, BSONObj* nextBatch) {
        BSONObjBuilder fetchBatchResultBuilder;

        if (ranOnce) {
            fetchBatchResultBuilder.append("objects", BSONObj());
        } else {
            ranOnce = true;
            fetchBatchResultBuilder.append("objects", createDocumentsToCloneArray());
        }

        *nextBatch = fetchBatchResultBuilder.obj();
        return nextBatch->getField("objects").Obj().isEmpty();
    };

    std::vector<BSONObj> resultDocs;

    auto insertBatchFn = [&](OperationContext* opCtx, BSONObj docs) {
        auto arr = docs["objects"].Obj();
        if (arr.isEmpty())
            return false;
        for (auto&& docToClone : arr) {
            resultDocs.push_back(docToClone.Obj().getOwned());
        }
        return true;
    };

    MigrationDestinationManager::fetchAndApplyBatch(
        operationContext(), insertBatchFn, fetchBatchFn);

    std::vector<BSONObj> originalDocs = createDocumentsToClone();

    ASSERT_EQ(originalDocs.size(), resultDocs.size());

    for (auto originalDocsIt = originalDocs.begin(), resultDocsIt = resultDocs.begin();
         originalDocsIt != originalDocs.end() && resultDocsIt != resultDocs.end();
         ++originalDocsIt, ++resultDocsIt) {
        ASSERT_BSONOBJ_EQ(*originalDocsIt, *resultDocsIt);
    }
}

// Tests that an exception in the fetch logic will successfully throw an exception on the main
// thread.
TEST_F(MigrationDestinationManagerTest, CloneDocumentsThrowsFetchErrors) {
    bool ranOnce = false;

    auto fetchBatchFn = [&](OperationContext* opCtx, BSONObj* nextBatch) {
        BSONObjBuilder fetchBatchResultBuilder;

        if (ranOnce) {
            uasserted(ErrorCodes::NetworkTimeout, "network error");
        }

        ranOnce = true;
        fetchBatchResultBuilder.append("objects", createDocumentsToCloneArray());

        *nextBatch = fetchBatchResultBuilder.obj();
        return nextBatch->getField("objects").Obj().isEmpty();
    };

    auto insertBatchFn = [&](OperationContext* opCtx, BSONObj docs) {
        return true;
    };

    ASSERT_THROWS_CODE_AND_WHAT(MigrationDestinationManager::fetchAndApplyBatch(
                                    operationContext(), insertBatchFn, fetchBatchFn),
                                DBException,
                                ErrorCodes::NetworkTimeout,
                                "network error");
}

// Tests that an exception in the insertion logic will successfully throw an exception on the
// main thread.
TEST_F(MigrationDestinationManagerTest, CloneDocumentsCatchesInsertErrors) {
    auto fetchBatchFn = [&](OperationContext* opCtx, BSONObj* nextBatch) {
        BSONObjBuilder fetchBatchResultBuilder;
        fetchBatchResultBuilder.append("objects", createDocumentsToCloneArray());
        *nextBatch = fetchBatchResultBuilder.obj();
        return nextBatch->getField("objects").Obj().isEmpty();
    };

    auto insertBatchFn = [&](OperationContext* opCtx, BSONObj docs) {
        uasserted(ErrorCodes::FailedToParse, "insertion error");
        return false;
    };

    // Since the error is thrown on another thread, the message becomes "operation was interrupted"
    // on the main thread.

    ASSERT_THROWS_CODE_AND_WHAT(MigrationDestinationManager::fetchAndApplyBatch(
                                    operationContext(), insertBatchFn, fetchBatchFn),
                                DBException,
                                51008,
                                "operation was interrupted");

    ASSERT_EQ(operationContext()->getKillStatus(), 51008);
}

using MigrationDestinationManagerNetworkTest = RouterCatalogCacheTestFixture;

// Verifies MigrationDestinationManager::getCollectionOptions() and
// MigrationDestinationManager::getCollectionIndexes() won't use shard/db versioning without a chunk
// manager and won't include a read concern without afterClusterTime.
TEST_F(MigrationDestinationManagerNetworkTest,
       MigrationDestinationManagerGetIndexesAndCollectionsNoVersionsOrReadConcern) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("db.foo");

    // Shard nss by _id with chunks [minKey, 0), [0, maxKey] on shards "0" and "1" respectively.
    // ShardId("1") is the primary shard for the database.
    auto shards = setupNShards(2);
    auto cm = loadRoutingTableWithTwoChunksAndTwoShardsImpl(
        nss, BSON("_id" << 1), boost::optional<std::string>("1"));

    auto future = launchAsync([&] {
        onCommand([&](const executor::RemoteCommandRequest& request) {
            ASSERT_EQ(request.cmdObj.firstElementFieldName(), "listCollections"sv);
            ASSERT_EQUALS(request.target, HostAndPort("Host0:12345"));
            ASSERT_FALSE(request.cmdObj.hasField("readConcern"));
            ASSERT_FALSE(request.cmdObj.hasField("databaseVersion"));
            ASSERT_BSONOBJ_EQ(request.cmdObj["filter"].Obj(), BSON("name" << nss.coll()));

            const std::vector<BSONObj> colls = {
                BSON("name" << nss.coll() << "options" << BSONObj() << "info"
                            << BSON("readOnly" << false << "uuid" << UUID::gen()) << "idIndex"
                            << BSON("v" << 2 << "key" << BSON("_id" << 1) << "name"
                                        << IndexConstants::kIdIndexName))};

            std::string listCollectionsNs = str::stream()
                << nss.db_forTest() << "$cmd.listCollections";
            return BSON(
                "ok" << 1 << "cursor"
                     << BSON("id" << 0LL << "ns" << listCollectionsNs << "firstBatch" << colls));
        });
    });

    MigrationDestinationManager::getCollectionOptions(
        operationContext(), nss, ShardId("0"), boost::none, boost::none);

    future.default_timed_get();

    future = launchAsync([&] {
        onCommand([&](const executor::RemoteCommandRequest& request) {
            ASSERT_EQ(request.cmdObj.firstElementFieldName(), "listIndexes"sv);
            ASSERT_EQUALS(request.target, HostAndPort("Host0:12345"));
            ASSERT_FALSE(request.cmdObj.hasField("readConcern"));
            ASSERT_FALSE(request.cmdObj.hasField("shardVersion"));

            const std::vector<BSONObj> indexes = {BSON(
                "v" << 2 << "key" << BSON("_id" << 1) << "name" << IndexConstants::kIdIndexName)};
            return BSON(
                "ok" << 1 << "cursor"
                     << BSON("id" << 0LL << "ns" << nss.ns_forTest() << "firstBatch" << indexes));
        });
    });

    MigrationDestinationManager::getCollectionIndexes(
        operationContext(), nss, ShardId("0"), boost::none, boost::none);
    future.default_timed_get();
}

// Tests that error message includes missing index names when collection is not empty.
TEST_F(MigrationDestinationManagerTest, ErrorMessageIncludesMissingIndexNames) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.foo");
    boost::optional<UUID> collectionUUID;

    auto opCtx = operationContext();
    DBDirectClient client(opCtx);

    // Create a collection with some data (so it's not empty).
    // Note that index on '_id' is built by default.
    client.insert(nss, BSON("_id" << 1 << "x" << 1));

    // Get the UUID of the created collection directly from the catalog.
    auto catalog = CollectionCatalog::get(opCtx);
    auto uuid = catalog->lookupUUIDByNSS(opCtx, nss);
    ASSERT_TRUE(uuid);
    collectionUUID.emplace(*uuid);

    // Prepare index specs that include indexes not on the local collection.
    // Use the actual UUID of the created collection.
    ASSERT(collectionUUID.has_value());

    CollectionOptionsAndIndexes collectionOptionsAndIndexes{
        *collectionUUID,
        {
            BSON("v" << 2 << "key" << BSON("y" << 1) << "name" << "y_1"),  // Missing index
            BSON("v" << 2 << "key" << BSON("z" << 1) << "name" << "z_1")   // Missing index
        },
        BSON("v" << 2 << "key" << BSON("_id" << 1) << "name" << IndexConstants::kIdIndexName),
        BSONObj()};

    LOGV2(11294300, "The error message should list the missing index names: y_1 and z_1.");
    ASSERT_THROWS_CODE_AND_WHAT(
        MigrationDestinationManager::cloneCollectionIndexesAndOptions(
            operationContext(), nss, collectionOptionsAndIndexes),
        DBException,
        ErrorCodes::CannotCreateCollection,
        "aborting, shard is missing 2 indexes and collection is not empty. Non-trivial index "
        "creation should be scheduled manually. Missing indexes: y_1, z_1");
}


class MigrationIndexConflictObserver : public OpObserverNoop {
public:
    explicit MigrationIndexConflictObserver(NamespaceString nss)
        : _nss(std::move(nss)) {}

    int attempts = 0;
    int conflicts = 0;
    int rollbacks = 0;
    int commits = 0;

    void onCreateIndex(OperationContext* opCtx,
                       const NamespaceString& nss,
                       const UUID& uuid,
                       const IndexBuildInfo& indexBuildInfo,
                       bool fromMigrate,
                       bool isViewlessTimeseries) override {
        if (nss != _nss || !fromMigrate) {
            return;
        }

        ++attempts;

        auto* ru = shard_role_details::getRecoveryUnit(opCtx);

        ru->onRollback([this](OperationContext*) {
            ++rollbacks;
        });

        ru->onCommit([this](OperationContext*, boost::optional<Timestamp>) {
            ++commits;
        });

        if (attempts == 2) {
            ++conflicts;
            throwWriteConflictException(
                "Injected conflict during second migration index creation");
        }
    }

private:
    const NamespaceString _nss;
};

TEST_F(MigrationDestinationManagerTest, ConflictDuringSecondIndexCreation) {
    const auto nss =
        NamespaceString::createNamespaceString_forTest("test.indexRetry");
    auto* opCtx = operationContext();

    createTestCollection(opCtx, nss);

    auto uuid = CollectionCatalog::get(opCtx)->lookupUUIDByNSS(opCtx, nss);
    ASSERT_TRUE(uuid);

    auto observer = std::make_unique<MigrationIndexConflictObserver>(nss);
    auto* observerPtr = observer.get();

    auto* registry =
        dynamic_cast<OpObserverRegistry*>(getServiceContext()->getOpObserver());
    ASSERT_TRUE(registry);
    registry->addObserver(std::move(observer));

    CollectionOptionsAndIndexes options{
        *uuid,
        {
            BSON("v" << 2 << "key" << BSON("a" << 1) << "name" << "a_1"),
            BSON("v" << 2 << "key" << BSON("b" << 1) << "name" << "b_1"),
            BSON("v" << 2 << "key" << BSON("c" << 1) << "name" << "c_1"),
        },
        BSON("v" << 2 << "key" << BSON("_id" << 1) << "name" << "_id_"),
        BSONObj()};

    MigrationDestinationManager::cloneCollectionIndexesAndOptions(
        opCtx, nss, options);

    ASSERT_EQ(observerPtr->conflicts, 1);
    ASSERT_EQ(observerPtr->attempts, 5);
    ASSERT_EQ(observerPtr->rollbacks, 2);
    ASSERT_EQ(observerPtr->commits, 3);

    ASSERT_EQ(*uuid,
              *CollectionCatalog::get(opCtx)->lookupUUIDByNSS(opCtx, nss));

    {
        auto collection = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest::fromOpCtx(
                opCtx, nss, AcquisitionPrerequisites::kRead),
            MODE_IS);

        ASSERT_TRUE(collection.exists());

        auto* catalog = collection.getCollectionPtr()->getIndexCatalog();

        ASSERT_EQ(catalog->numIndexesTotal(), 4);
        ASSERT_EQ(catalog->numIndexesReady(), 4);
        ASSERT_EQ(catalog->numIndexesInProgress(), 0);

        ASSERT_TRUE(catalog->findIndexByName(opCtx, "_id_"));
        ASSERT_TRUE(catalog->findIndexByName(opCtx, "a_1"));
        ASSERT_TRUE(catalog->findIndexByName(opCtx, "b_1"));
        ASSERT_TRUE(catalog->findIndexByName(opCtx, "c_1"));
    }

    // Repeated preparation must not recreate existing indexes.
    MigrationDestinationManager::cloneCollectionIndexesAndOptions(
        opCtx, nss, options);

    ASSERT_EQ(observerPtr->attempts, 5);
    ASSERT_EQ(observerPtr->commits, 3);
}

// Shard key bounds reused across the PIT-reachable unowned chunk tests.
const BSONObj k0 = BSON("a" << 0);
const BSONObj k50 = BSON("a" << 50);
const BSONObj k100 = BSON("a" << 100);
const BSONObj k200 = BSON("a" << 200);
const BSONObj k300 = BSON("a" << 300);

// An empty shard catalog cannot conflict with any span.
TEST_F(MigrationDestinationManagerTest, PITReachableUnownedChunkEmptyCatalog) {
    ASSERT_FALSE(hasConflict(UUID::gen(), ChunkRange(k0, k100)));
}

// A reachable unowned entry that extends beyond the span (here past its max) loses the uncovered
// portion's PIT history when the span is refreshed, so it is a conflict. This is the pre-split
// move-back case: the source chunk is only [0, 50), but the stale entry [0, 100) reaches to 100.
TEST_F(MigrationDestinationManagerTest, PITReachableUnownedChunkExtendsPastSpanMax) {
    const auto collUuid = UUID::gen();
    insertShardCatalogChunk(collUuid,
                            k0,
                            k100,
                            kOtherShard,
                            {{Timestamp(20, 0), kOtherShard}, {Timestamp(10, 0), kRecipientShard}});
    setOldestTimestamp(Timestamp(5, 0));

    ASSERT_TRUE(hasConflict(collUuid, ChunkRange(k0, k50)));
}


TEST_F(MigrationDestinationManagerTest,
       PITReachableUnownedChunkExtendsPastSpanMax_TestEnvironment) {
    unittest::ServerParameterGuard overriddenPitWindowToPreserve(
        "migrationRecipientPITHistoryToPreserveInSecs", 2);
    const auto collUuid = UUID::gen();
    const auto currentOwnershipTimestamp =
        VectorClockMutable::get(operationContext())->tickClusterTime(2).asTimestamp();
    insertShardCatalogChunk(collUuid,
                            k0,
                            k100,
                            kOtherShard,
                            {{currentOwnershipTimestamp, kOtherShard},
                             {currentOwnershipTimestamp - 1, kRecipientShard}});
    setOldestTimestamp(currentOwnershipTimestamp);

    ASSERT_TRUE(hasConflict(collUuid, ChunkRange(k0, k50)));
}

// The override ages out ownership at its one-second cutoff, even if the storage engine retains it;
// without it, this is a conflict.
TEST_F(MigrationDestinationManagerTest, PITReachableUnownedChunkAgedOutByOverride_TestEnvironment) {
    unittest::ServerParameterGuard overriddenPitWindowToPreserve(
        "migrationRecipientPITHistoryToPreserveInSecs", 1);
    const auto collUuid = UUID::gen();
    const auto currentTimestamp =
        VectorClockMutable::get(operationContext())->tickClusterTime(2).asTimestamp();
    const auto ownershipTimestamp = Timestamp(currentTimestamp.getSecs() - 1, 0);
    insertShardCatalogChunk(
        collUuid,
        k0,
        k100,
        kOtherShard,
        {{ownershipTimestamp, kOtherShard}, {ownershipTimestamp - 1, kRecipientShard}});
    setOldestTimestamp(Timestamp(1, 0));

    ASSERT_FALSE(hasConflict(collUuid, ChunkRange(k0, k50)));
}

TEST_F(
    MigrationDestinationManagerTest,
    PITReachableUnownedChunkShouldNotConflictIfMigrationRecipientPITHistoryToPreserveInSecsIsZero) {
    unittest::ServerParameterGuard overriddenPitWindowToPreserve(
        "migrationRecipientPITHistoryToPreserveInSecs", 0);
    const auto currentTimestamp =
        VectorClockMutable::get(operationContext())->tickClusterTime(2).asTimestamp();
    const auto collUuid = UUID::gen();
    insertShardCatalogChunk(collUuid,
                            k0,
                            k100,
                            kOtherShard,
                            {{Timestamp(currentTimestamp.getSecs(), 1), kOtherShard},
                             {Timestamp(currentTimestamp.getSecs(), 0), kRecipientShard}});
    setOldestTimestamp(Timestamp(1, 0));

    ASSERT_FALSE(hasConflict(collUuid, ChunkRange(k0, k50)));
}

// A reachable unowned entry extending below the span's min is likewise a conflict.
TEST_F(MigrationDestinationManagerTest, PITReachableUnownedChunkExtendsBelowSpanMin) {
    const auto collUuid = UUID::gen();
    insertShardCatalogChunk(collUuid,
                            k0,
                            k100,
                            kOtherShard,
                            {{Timestamp(20, 0), kOtherShard}, {Timestamp(10, 0), kRecipientShard}});
    setOldestTimestamp(Timestamp(5, 0));

    ASSERT_TRUE(hasConflict(collUuid, ChunkRange(k50, k100)));
}

TEST_F(MigrationDestinationManagerTest,
       PITReachableUnownedChunkExtendsBelowSpanMin_TestEnvironment) {
    unittest::ServerParameterGuard overriddenPitWindowToPreserve(
        "migrationRecipientPITHistoryToPreserveInSecs", 2);

    const auto collUuid = UUID::gen();
    const auto currentOwnershipTimestamp =
        VectorClockMutable::get(operationContext())->tickClusterTime(2).asTimestamp();
    insertShardCatalogChunk(collUuid,
                            k0,
                            k100,
                            kOtherShard,
                            {{currentOwnershipTimestamp, kOtherShard},
                             {currentOwnershipTimestamp - 1, kRecipientShard}});

    setOldestTimestamp(currentOwnershipTimestamp);

    ASSERT_TRUE(hasConflict(collUuid, ChunkRange(k50, k100)));
}

// A reachable unowned entry exactly equal to the span is fully re-inserted, so its PIT history is
// preserved and it is not a conflict. This is the move-back case where the source chunk covers the
// whole stale entry.
TEST_F(MigrationDestinationManagerTest, PITReachableUnownedChunkEqualToSpan) {
    const auto collUuid = UUID::gen();
    insertShardCatalogChunk(collUuid,
                            k0,
                            k100,
                            kOtherShard,
                            {{Timestamp(20, 0), kOtherShard}, {Timestamp(10, 0), kRecipientShard}});
    setOldestTimestamp(Timestamp(5, 0));

    ASSERT_FALSE(hasConflict(collUuid, ChunkRange(k0, k100)));
}

// The merged-back case: the source chunk [0, 100) covers two narrower stale sub-range entries that
// each fall within it, so both are fully refreshed and neither is a conflict.
TEST_F(MigrationDestinationManagerTest, PITReachableUnownedChunkMergedSpanCoversSubRanges) {
    const auto collUuid = UUID::gen();
    insertShardCatalogChunk(collUuid,
                            k0,
                            k50,
                            kOtherShard,
                            {{Timestamp(20, 0), kOtherShard}, {Timestamp(10, 0), kRecipientShard}});
    insertShardCatalogChunk(collUuid,
                            k50,
                            k100,
                            kOtherShard,
                            {{Timestamp(20, 0), kOtherShard}, {Timestamp(10, 0), kRecipientShard}});
    setOldestTimestamp(Timestamp(5, 0));

    ASSERT_FALSE(hasConflict(collUuid, ChunkRange(k0, k100)));
}

// Several entries start within the span and only the last one extends past its max. The lookup only
// reads the entry with the greatest min within the span, which is exactly that one, so the conflict
// is still detected.
TEST_F(MigrationDestinationManagerTest, PITReachableUnownedChunkLastSubRangeExtendsPastSpanMax) {
    const auto collUuid = UUID::gen();
    const std::vector<std::pair<Timestamp, ShardId>> history{{Timestamp(20, 0), kOtherShard},
                                                             {Timestamp(10, 0), kRecipientShard}};
    insertShardCatalogChunk(collUuid, k0, k50, kOtherShard, history);
    insertShardCatalogChunk(collUuid, k50, k100, kOtherShard, history);
    insertShardCatalogChunk(collUuid, k100, k300, kOtherShard, history);
    setOldestTimestamp(Timestamp(5, 0));

    ASSERT_TRUE(hasConflict(collUuid, ChunkRange(k0, k200)));
}

// A reachable unowned entry strictly contained within the span is fully refreshed, so it is not a
// conflict.
TEST_F(MigrationDestinationManagerTest, PITReachableUnownedChunkContainedInSpan) {
    const auto collUuid = UUID::gen();
    insertShardCatalogChunk(collUuid,
                            k50,
                            k100,
                            kOtherShard,
                            {{Timestamp(20, 0), kOtherShard}, {Timestamp(10, 0), kRecipientShard}});
    setOldestTimestamp(Timestamp(5, 0));

    ASSERT_FALSE(hasConflict(collUuid, ChunkRange(k0, k200)));
}

// An entry extending beyond the span, but whose stale ownership has aged past the oldest timestamp,
// is no longer reachable by PIT reads and so is not a conflict.
TEST_F(MigrationDestinationManagerTest, PITReachableUnownedChunkAgedOut) {
    const auto collUuid = UUID::gen();
    insertShardCatalogChunk(collUuid,
                            k0,
                            k100,
                            kOtherShard,
                            {{Timestamp(20, 0), kOtherShard}, {Timestamp(10, 0), kRecipientShard}});
    setOldestTimestamp(Timestamp(25, 0));

    ASSERT_FALSE(hasConflict(collUuid, ChunkRange(k0, k50)));
}

// An entry currently owned by the recipient is not a conflict; the recipient re-owning a range it
// already owns does not create an inconsistent timeline, even when it extends beyond the span.
TEST_F(MigrationDestinationManagerTest, PITReachableUnownedChunkCurrentlyOwnedByRecipient) {
    const auto collUuid = UUID::gen();
    insertShardCatalogChunk(
        collUuid, k0, k100, kRecipientShard, {{Timestamp(20, 0), kRecipientShard}});
    setOldestTimestamp(Timestamp(5, 0));

    ASSERT_FALSE(hasConflict(collUuid, ChunkRange(k0, k50)));
}

// A reachable unowned entry that does not overlap the span is not a conflict.
TEST_F(MigrationDestinationManagerTest, PITReachableUnownedChunkNonOverlapping) {
    const auto collUuid = UUID::gen();
    insertShardCatalogChunk(collUuid,
                            k200,
                            k300,
                            kOtherShard,
                            {{Timestamp(20, 0), kOtherShard}, {Timestamp(10, 0), kRecipientShard}});
    setOldestTimestamp(Timestamp(5, 0));

    ASSERT_FALSE(hasConflict(collUuid, ChunkRange(k0, k100)));
}

// By default, ensurePITHistoryPreserved() aborts a migration that would drop PIT-reachable
// ownership history, and its error message points operators at the escape-hatch parameter.
TEST_F(MigrationDestinationManagerTest, EnsurePITHistoryPreservedAbortsByDefault) {
    const auto collUuid = UUID::gen();
    insertShardCatalogChunk(collUuid,
                            k0,
                            k100,
                            kOtherShard,
                            {{Timestamp(20, 0), kOtherShard}, {Timestamp(10, 0), kRecipientShard}});
    setOldestTimestamp(Timestamp(5, 0));

    const auto nss = NamespaceString::createNamespaceString_forTest("test.foo");
    ASSERT_THROWS_CODE_AND_WHAT(
        MigrationDestinationManager::ensurePITHistoryPreserved(
            operationContext(), collUuid, kRecipientShard, ChunkRange(k0, k50), nss, UUID::gen()),
        DBException,
        ErrorCodes::ConflictingOperationInProgress,
        "Migration aborted: committing it would drop point-in-time reachable ownership history "
        "for a chunk only partially covered by source chunk [{ a: 0 }, { a: 50 }). Set the "
        "allowMigrationsToDropRecipientPITHistory server parameter to bypass this check.");
}

TEST_F(MigrationDestinationManagerTest, EnsurePITHistoryPreservedAbortsByDefault_TestEnvironment) {
    unittest::ServerParameterGuard overriddenPitWindowToPreserve(
        "migrationRecipientPITHistoryToPreserveInSecs", 2);

    const auto collUuid = UUID::gen();
    const auto currentOwnershipTimestamp =
        VectorClockMutable::get(operationContext())->tickClusterTime(2).asTimestamp();
    insertShardCatalogChunk(collUuid,
                            k0,
                            k100,
                            kOtherShard,
                            {{currentOwnershipTimestamp, kOtherShard},
                             {currentOwnershipTimestamp - 1, kRecipientShard}});
    setOldestTimestamp(currentOwnershipTimestamp);

    const auto nss = NamespaceString::createNamespaceString_forTest("test.foo");
    ASSERT_THROWS_CODE_AND_WHAT(
        MigrationDestinationManager::ensurePITHistoryPreserved(
            operationContext(), collUuid, kRecipientShard, ChunkRange(k0, k50), nss, UUID::gen()),
        DBException,
        ErrorCodes::ConflictingOperationInProgress,
        "Migration aborted: committing it would drop point-in-time reachable ownership history "
        "for a chunk only partially covered by source chunk [{ a: 0 }, { a: 50 }). Set the "
        "allowMigrationsToDropRecipientPITHistory server parameter to bypass this check.");
}


// With the escape-hatch parameter enabled, ensurePITHistoryPreserved() lets the same migration
// proceed instead of aborting.
TEST_F(MigrationDestinationManagerTest, EnsurePITHistoryPreservedProceedsWithEscapeHatchEnabled) {
    unittest::ServerParameterGuard allowDrop{"allowMigrationsToDropRecipientPITHistory", true};

    const auto collUuid = UUID::gen();
    insertShardCatalogChunk(collUuid,
                            k0,
                            k100,
                            kOtherShard,
                            {{Timestamp(20, 0), kOtherShard}, {Timestamp(10, 0), kRecipientShard}});
    setOldestTimestamp(Timestamp(5, 0));

    const auto nss = NamespaceString::createNamespaceString_forTest("test.foo");
    MigrationDestinationManager::ensurePITHistoryPreserved(
        operationContext(), collUuid, kRecipientShard, ChunkRange(k0, k50), nss, UUID::gen());
}

class FakeRetryStrategy : public RetryStrategy {
public:
    explicit FakeRetryStrategy(Milliseconds delay, int maxRetries = 100)
        : _delay(delay), _maxRetries(maxRetries) {}

    bool recordFailureAndEvaluateShouldRetry(Status s,
                                             const boost::optional<HostAndPort>&,
                                             std::span<const std::string>,
                                             boost::optional<Milliseconds>) override {
        failures.push_back(std::move(s));
        return static_cast<int>(failures.size()) <= _maxRetries;
    }

    void recordSuccess(const boost::optional<HostAndPort>&) override {
        ++successes;
    }

    Milliseconds getNextRetryDelay() const override {
        return _delay;
    }

    const TargetingMetadata& getTargetingMetadata() const override {
        return _targetingMetadata;
    }

    void recordBackoff(Milliseconds backoff) override {
        backoffs.push_back(backoff);
    }

    std::vector<Status> failures;
    std::vector<Milliseconds> backoffs;
    int successes = 0;

private:
    Milliseconds _delay;
    int _maxRetries;
    TargetingMetadata _targetingMetadata;
};

class MigrateThreadAttemptsWithBackoffTest : public ServiceContextTest {
protected:
    std::unique_ptr<CancelableOperationContext> makeOpCtx() {
        return std::make_unique<CancelableOperationContext>(
            makeOperationContext(), CancellationToken::uncancelable(), _executor);
    }

    // Runs the attempts with this fixture's OperationContexts.
    void run(const CancellationToken& cancellationToken,
             RetryStrategy& retryStrategy,
             const std::function<void(OperationContext*, Milliseconds)>& sleep,
             const std::function<void(OperationContext*, bool isRetry)>& attempt,
             const std::function<void(const Status&)>& onError) {
        runMigrateThreadAttemptsWithBackoff(
            cancellationToken,
            retryStrategy,
            [this] { return makeOpCtx(); },
            sleep,
            attempt,
            onError);
    }

private:
    ExecutorPtr _executor = InlineRecursiveCountingExecutor::make();
};

TEST_F(MigrateThreadAttemptsWithBackoffTest, FirstAttemptSucceedsWithoutSleeping) {
    FakeRetryStrategy retryStrategy(Milliseconds(100));
    std::vector<Milliseconds> sleeps;
    std::vector<bool> attempts;
    std::vector<Status> errors;

    run(
        CancellationToken::uncancelable(),
        retryStrategy,
        [&](OperationContext*, Milliseconds delay) { sleeps.push_back(delay); },
        [&](OperationContext*, bool isRetry) { attempts.push_back(isRetry); },
        [&](const Status& status) { errors.push_back(status); });

    ASSERT_EQ(std::vector<bool>{false}, attempts);
    ASSERT_TRUE(sleeps.empty());
    ASSERT_TRUE(errors.empty());
    ASSERT_TRUE(retryStrategy.failures.empty());
    ASSERT_EQ(1, retryStrategy.successes);
}

TEST_F(MigrateThreadAttemptsWithBackoffTest, BacksOffBeforeEachRetry) {
    FakeRetryStrategy retryStrategy(Milliseconds(100));
    std::vector<Milliseconds> sleeps;
    std::vector<bool> attempts;
    std::vector<Status> errors;

    run(
        CancellationToken::uncancelable(),
        retryStrategy,
        [&](OperationContext*, Milliseconds delay) {
            // The backoff is recorded only after sleeping.
            ASSERT_EQ(sleeps.size(), retryStrategy.backoffs.size());
            sleeps.push_back(delay);
        },
        [&](OperationContext*, bool isRetry) {
            attempts.push_back(isRetry);
            if (attempts.size() < 3) {
                uasserted(ErrorCodes::NotWritablePrimary, "not primary");
            }
        },
        [&](const Status& status) { errors.push_back(status); });

    ASSERT_EQ((std::vector<bool>{false, true, true}), attempts);
    ASSERT_EQ((std::vector<Milliseconds>{Milliseconds(100), Milliseconds(100)}), sleeps);
    ASSERT_EQ(sleeps, retryStrategy.backoffs);
    ASSERT_EQ(2U, errors.size());
    for (const auto& error : errors) {
        ASSERT_EQ(ErrorCodes::NotWritablePrimary, error);
    }
    ASSERT_EQ(errors, retryStrategy.failures);
    ASSERT_EQ(1, retryStrategy.successes);
}

TEST_F(MigrateThreadAttemptsWithBackoffTest, SleepsOnTheOperationContextOfTheNextAttempt) {
    FakeRetryStrategy retryStrategy(Milliseconds(100));
    std::vector<OperationContext*> sleepOpCtxs;
    std::vector<OperationContext*> attemptOpCtxs;

    run(
        CancellationToken::uncancelable(),
        retryStrategy,
        [&](OperationContext* opCtx, Milliseconds) { sleepOpCtxs.push_back(opCtx); },
        [&](OperationContext* opCtx, bool) {
            ASSERT(opCtx);
            attemptOpCtxs.push_back(opCtx);
            if (attemptOpCtxs.size() < 2) {
                uasserted(ErrorCodes::NotWritablePrimary, "not primary");
            }
        },
        [&](const Status&) {});

    ASSERT_EQ(2U, attemptOpCtxs.size());
    ASSERT_EQ(std::vector<OperationContext*>{attemptOpCtxs.back()}, sleepOpCtxs);
}

TEST_F(MigrateThreadAttemptsWithBackoffTest, DoesNotSleepWhenDelayIsZero) {
    FakeRetryStrategy retryStrategy(Milliseconds(0));
    int sleeps = 0;
    int attempts = 0;

    run(
        CancellationToken::uncancelable(),
        retryStrategy,
        [&](OperationContext*, Milliseconds) { ++sleeps; },
        [&](OperationContext*, bool) {
            if (++attempts < 2) {
                uasserted(ErrorCodes::NotWritablePrimary, "not primary");
            }
        },
        [&](const Status&) {});

    ASSERT_EQ(2, attempts);
    ASSERT_EQ(0, sleeps);
    ASSERT_TRUE(retryStrategy.backoffs.empty());
}

TEST_F(MigrateThreadAttemptsWithBackoffTest, StopsWhenCanceled) {
    FakeRetryStrategy retryStrategy(Milliseconds(100));
    CancellationSource cancellationSource;
    int sleeps = 0;
    int attempts = 0;
    std::vector<Status> errors;

    run(
        cancellationSource.token(),
        retryStrategy,
        [&](OperationContext*, Milliseconds) { ++sleeps; },
        [&](OperationContext*, bool) {
            ++attempts;
            cancellationSource.cancel();
            uasserted(ErrorCodes::InterruptedDueToReplStateChange, "stepped down");
        },
        [&](const Status& status) { errors.push_back(status); });

    ASSERT_EQ(1, attempts);
    ASSERT_EQ(0, sleeps);
    ASSERT_EQ(1U, errors.size());
    ASSERT_EQ(ErrorCodes::InterruptedDueToReplStateChange, errors.front());
    ASSERT_TRUE(retryStrategy.failures.empty());
}

TEST_F(MigrateThreadAttemptsWithBackoffTest, StopsWhenSleepIsInterrupted) {
    FakeRetryStrategy retryStrategy(Milliseconds(100));
    CancellationSource cancellationSource;
    int attempts = 0;
    std::vector<Status> errors;

    run(
        cancellationSource.token(),
        retryStrategy,
        [&](OperationContext*, Milliseconds) {
            cancellationSource.cancel();
            uasserted(ErrorCodes::CallbackCanceled, "canceled");
        },
        [&](OperationContext*, bool) {
            ++attempts;
            uasserted(ErrorCodes::NotWritablePrimary, "not primary");
        },
        [&](const Status& status) { errors.push_back(status); });

    ASSERT_EQ(1, attempts);
    ASSERT_EQ(2U, errors.size());
    ASSERT_EQ(ErrorCodes::CallbackCanceled, errors.back());
    ASSERT_TRUE(retryStrategy.backoffs.empty());
}

TEST_F(MigrateThreadAttemptsWithBackoffTest, StopsWhenRetryStrategyGivesUp) {
    FakeRetryStrategy retryStrategy(Milliseconds(100), /*maxRetries=*/2);
    int sleeps = 0;
    int attempts = 0;

    run(
        CancellationToken::uncancelable(),
        retryStrategy,
        [&](OperationContext*, Milliseconds) { ++sleeps; },
        [&](OperationContext*, bool) {
            ++attempts;
            uasserted(ErrorCodes::NotWritablePrimary, "not primary");
        },
        [&](const Status&) {});

    ASSERT_EQ(3, attempts);
    ASSERT_EQ(2, sleeps);
    ASSERT_EQ(3U, retryStrategy.failures.size());
    ASSERT_EQ(0, retryStrategy.successes);
}

}  // namespace
}  // namespace mongo
