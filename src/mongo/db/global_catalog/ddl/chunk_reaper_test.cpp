// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/global_catalog/ddl/chunk_reaper.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/oid.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/client.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/global_catalog/chunk_manager.h"
#include "mongo/db/global_catalog/ddl/sharding_coordinator_external_state_for_test.h"
#include "mongo/db/global_catalog/ddl/sharding_coordinator_service.h"
#include "mongo/db/global_catalog/type_chunk.h"
#include "mongo/db/global_catalog/type_chunk_range.h"
#include "mongo/db/global_catalog/type_collection.h"
#include "mongo/db/keypattern.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/read_write_concern_defaults.h"
#include "mongo/db/read_write_concern_defaults_cache_lookup_mock.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/repl/primary_only_service.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/wait_for_majority_service.h"
#include "mongo/db/s/active_migrations_registry.h"
#include "mongo/db/s/transaction_coordinator_service.h"
#include "mongo/db/session/logical_session_cache.h"
#include "mongo/db/session/logical_session_cache_noop.h"
#include "mongo/db/session/session_catalog_mongod.h"
#include "mongo/db/shard_role/shard_catalog/collection_metadata.h"
#include "mongo/db/shard_role/shard_catalog/collection_sharding_runtime.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/db/sharding_environment/shard_server_test_fixture.h"
#include "mongo/db/sharding_environment/sharding_statistics.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/db/topology/vector_clock/vector_clock.h"
#include "mongo/db/topology/vector_clock/vector_clock_mutable.h"
#include "mongo/db/versioning_protocol/chunk_version.h"
#include "mongo/executor/network_interface_mock.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <memory>
#include <vector>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kSharding

namespace mongo {
namespace {

const NamespaceString kNss = NamespaceString::createNamespaceString_forTest("TestDB", "TestColl");
const NamespaceString kOtherNss =
    NamespaceString::createNamespaceString_forTest("TestDB", "OtherColl");
const BSONObj kShardKeyPattern = BSON("_id" << 1);
const ShardId kOtherShard{"otherShard"};
constexpr int kHistoryWindowSecs = 100;

class ChunkReaperTest : public ShardServerTestFixture {
protected:
    // The reaper finds the collections with chunks to reap through a '$group' aggregation, which
    // may spill to disk.
    ChunkReaperTest() : ShardServerTestFixture(Options{}.enableSpillEngine()) {}

    // Needed by the executor of the sharding coordinator service.
    bool shouldSetupTransportLayer() const override {
        return true;
    }

    void setUp() override {
        ShardServerTestFixture::setUp();
        auto opCtx = operationContext();

        // Local transactions need the session machinery.
        DBDirectClient client(opCtx);
        client.createCollection(NamespaceString::kSessionTransactionsTableNamespace);
        client.createIndexes(NamespaceString::kSessionTransactionsTableNamespace,
                             {MongoDSessionCatalog::getConfigTxnPartialIndexSpec()});
        LogicalSessionCache::set(getServiceContext(), std::make_unique<LogicalSessionCacheNoop>());
        ReadWriteConcernDefaults::create(getService(), _lookupMock.getFetchDefaultsFn());
        TransactionCoordinatorService::get(opCtx)->initializeIfNeeded(opCtx, /*term=*/1);

        createTestCollection(opCtx, NamespaceString::kConfigShardCatalogCollectionsNamespace);
        createTestCollection(opCtx, NamespaceString::kConfigShardCatalogChunksNamespace);

        // Push the cluster time well ahead of the wall clock so that the writes done by the reaper
        // only bump the increment, keeping the seconds (and hence the cut timestamp) stable.
        const auto clusterTimeSecs =
            durationCount<Seconds>(Date_t::now().toDurationSinceEpoch()) + 1'000'000;
        VectorClockMutable::get(opCtx)->tickClusterTimeTo(
            LogicalTime(Timestamp(clusterTimeSecs, 0)));
        _cutTimestamp = Timestamp(clusterTimeSecs - kHistoryWindowSecs, 0);

        _historyWindowFp.emplace("overrideHistoryWindowInSecs",
                                 BSON("seconds" << kHistoryWindowSecs));

        // Each reaper round runs as a sharding coordinator.
        WaitForMajorityService::get(getServiceContext()).startup(getServiceContext());
        _registry = repl::PrimaryOnlyServiceRegistry::get(getServiceContext());
        _registry->registerService(std::make_unique<ShardingCoordinatorService>(
            getServiceContext(),
            std::make_unique<ShardingCoordinatorExternalStateFactoryForTest>(
                std::make_shared<ShardingCoordinatorExternalStateForTest>())));
        _registry->onStartup(opCtx);
        stepUp();
    }

    void tearDown() override {
        _historyWindowFp.reset();
        _registry->onStepDown();
        WaitForMajorityService::get(getServiceContext()).shutDown();
        _registry->onShutdown();
        TransactionCoordinatorService::get(operationContext())->interruptForStepDown();
        ShardServerTestFixture::tearDown();
    }

    void stepUp() {
        auto opCtx = operationContext();
        auto replCoord = repl::ReplicationCoordinator::get(getServiceContext());
        ++_term;
        ASSERT_OK(replCoord->setFollowerMode(repl::MemberState::RS_PRIMARY));
        ASSERT_OK(replCoord->updateTerm(opCtx, _term));
        {
            WriteUnitOfWork wuow{opCtx};
            replCoord->setMyLastAppliedOpTimeAndWallTimeForward(repl::OpTimeAndWallTime(
                repl::OpTime(repl::getNextOpTime(opCtx).getTimestamp(), _term), Date_t()));
            wuow.commit();
        }
        _registry->onStepUpComplete(opCtx, _term);
    }

    void runReaper() {
        ChunkReaper::get(operationContext())->runOnce_forTest(operationContext());
    }

    // Runs a reaper round whose transaction fails with an error the transaction API would retry.
    // The transaction API waits before retrying on the fixed executor, which is backed by a mock
    // network whose clock only moves when the test advances it, so keep advancing it until the
    // round finishes.
    Status runReaperAdvancingMockClock() {
        std::atomic<bool> done{false};
        auto future = launchAsync([&] {
            ThreadClient tc("ChunkReaperTest", getServiceContext()->getService());
            auto opCtx = tc->makeOperationContext();
            ON_BLOCK_EXIT([&] { done.store(true); });
            try {
                ChunkReaper::get(opCtx.get())->runOnce_forTest(opCtx.get());
            } catch (const DBException& ex) {
                return ex.toStatus();
            }
            return Status::OK();
        });
        while (!done.load()) {
            executor::NetworkInterfaceMock::InNetworkGuard guard(network());
            network()->advanceTime(network()->now() + Minutes(1));
        }
        return future.default_timed_get();
    }

    // Renames a collection in the shard catalog, keeping its UUID.
    void renameInShardCatalog(const NamespaceString& from, const NamespaceString& to) {
        DBDirectClient client(operationContext());
        const auto fromId = BSON(CollectionType::kNssFieldName << NamespaceStringUtil::serialize(
                                     from, SerializationContext::stateDefault()));
        const auto doc =
            client.findOne(NamespaceString::kConfigShardCatalogCollectionsNamespace, fromId);
        ASSERT_FALSE(doc.isEmpty());
        client.remove(NamespaceString::kConfigShardCatalogCollectionsNamespace, fromId);
        client.insert(
            NamespaceString::kConfigShardCatalogCollectionsNamespace,
            doc.addFields(BSON(CollectionType::kNssFieldName << NamespaceStringUtil::serialize(
                                   to, SerializationContext::stateDefault()))));
        // The rename updates the filtering metadata of both namespaces accordingly.
        const auto coll =
            ShardCatalogCollectionTypeBase::parse(doc, IDLParserContext("ChunkReaperTest"));
        installFilteringMetadata(
            to, coll.getUuid(), *coll.getPre22CompatibleEpoch(), coll.getTimestamp());
        CollectionShardingRuntime::acquireExclusive(operationContext(), from)
            ->setCollectionMetadata(operationContext(),
                                    CollectionMetadata::UNTRACKED(),
                                    CollectionShardingRuntime::NoRoutingTableAs::kUnowned);
    }

    StatusWith<ScopedSplitMergeChunk> registerSplitOrMergeChunk(const NamespaceString& nss = kNss) {
        return ActiveMigrationsRegistry::get(operationContext())
            .registerSplitOrMergeChunk(
                operationContext(), nss, ChunkRange(BSON("_id" << MINKEY), BSON("_id" << MAXKEY)));
    }

    void setAllowChunkOperations(const NamespaceString& nss, bool allowChunkOperations) {
        CollectionShardingRuntime::acquireExclusive(operationContext(), nss)
            ->setAllowChunkOperations(allowChunkOperations);
    }

    UUID insertCollection(const NamespaceString& nss,
                          boost::optional<Timestamp> historyFloor = boost::none) {
        const auto uuid = UUID::gen();
        const auto epoch = OID::gen();
        const Timestamp timestamp(1, 0);
        auto coll = CollectionType{nss, epoch, timestamp, Date_t::now(), uuid, kShardKeyPattern}
                        .asShardCatalogType();
        ShardLocalFields shardLocal;
        shardLocal.setHistoryFloor(historyFloor);
        coll.setShardLocal(std::move(shardLocal));
        DBDirectClient client(operationContext());
        client.insert(NamespaceString::kConfigShardCatalogCollectionsNamespace, coll.toBSON());
        installFilteringMetadata(nss, uuid, epoch, timestamp);
        return uuid;
    }

    // Installs the filtering metadata that the shard recovers from its shard catalog for a
    // collection whose chunks are all owned by another shard.
    void installFilteringMetadata(const NamespaceString& nss,
                                  const UUID& uuid,
                                  const OID& epoch,
                                  const Timestamp& timestamp) {
        const ChunkVersion version({epoch, timestamp}, {1, 0});
        ChunkType chunk{
            uuid, ChunkRange(BSON("_id" << MINKEY), BSON("_id" << MAXKEY)), version, kOtherShard};
        chunk.setName(OID::gen());
        auto rt = RoutingTableHistory::makeNewAllowingGaps(nss,
                                                           uuid,
                                                           KeyPattern(kShardKeyPattern),
                                                           false /* unsplittable */,
                                                           nullptr /* defaultCollator */,
                                                           false /* unique */,
                                                           epoch,
                                                           timestamp,
                                                           boost::none /* timeseriesFields */,
                                                           {chunk});
        const auto rtVersion = rt.getVersion();
        const CollectionMetadata metadata(
            CurrentChunkManager(RoutingTableHistoryValueHandle(
                std::make_shared<RoutingTableHistory>(std::move(rt)),
                ComparableChunkVersion::makeComparableChunkVersion(rtVersion))),
            kMyShardName);
        CollectionShardingRuntime::acquireExclusive(operationContext(), nss)
            ->setCollectionMetadata(operationContext(),
                                    metadata,
                                    CollectionShardingRuntime::NoRoutingTableAs::kUntracked);
    }

    // Inserts a chunk [min, min + 1) for the collection with the given 'uuid', owned by 'shard'
    // since 'onCurrentShardSince'. Returns the chunk's id.
    OID insertChunk(const UUID& uuid,
                    int min,
                    const ShardId& shard,
                    boost::optional<Timestamp> onCurrentShardSince) {
        ChunkType chunk{uuid,
                        ChunkRange(BSON("_id" << min), BSON("_id" << min + 1)),
                        ChunkVersion({OID::gen(), Timestamp(1, 0)}, {1, 0}),
                        shard};
        const auto id = OID::gen();
        chunk.setName(id);
        if (onCurrentShardSince) {
            chunk.setOnCurrentShardSince(*onCurrentShardSince);
            chunk.setHistory({ChunkHistory(*onCurrentShardSince, shard)});
        }
        DBDirectClient client(operationContext());
        client.insert(NamespaceString::kConfigShardCatalogChunksNamespace, chunk.toConfigBSON());
        return id;
    }

    bool chunkExists(const OID& id) {
        DBDirectClient client(operationContext());
        return !client
                    .findOne(NamespaceString::kConfigShardCatalogChunksNamespace,
                             BSON(ChunkType::name() << id))
                    .isEmpty();
    }

    long long numChunks() {
        DBDirectClient client(operationContext());
        return client.count(NamespaceString::kConfigShardCatalogChunksNamespace);
    }

    boost::optional<Timestamp> historyFloorOf(const UUID& uuid) {
        DBDirectClient client(operationContext());
        const auto doc = client.findOne(NamespaceString::kConfigShardCatalogCollectionsNamespace,
                                        BSON(CollectionType::kUuidFieldName << uuid));
        ASSERT_FALSE(doc.isEmpty());
        const auto floor = doc[ShardCatalogCollectionTypeBase::kShardLocalFieldName]
                              [ShardLocalFields::kHistoryFloorFieldName];
        if (floor.eoo()) {
            return boost::none;
        }
        return floor.timestamp();
    }

    long long clusterTimeSecs() {
        const auto time = VectorClock::get(operationContext())->getTime();
        return time.clusterTime().asTimestamp().getSecs();
    }

    // Moves the cluster time forward to 'secs'. The cluster time stays ahead of the wall clock, so
    // the writes done by the reaper only bump its increment.
    void advanceClusterTimeTo(long long secs) {
        VectorClockMutable::get(operationContext())
            ->tickClusterTimeTo(LogicalTime(Timestamp(secs, 0)));
        ASSERT_EQ(secs, clusterTimeSecs());
    }

    void setHistoryWindow(int secs) {
        _historyWindowFp.reset();
        _historyWindowFp.emplace("overrideHistoryWindowInSecs", BSON("seconds" << secs));
    }

    Timestamp beforeCut() const {
        return Timestamp(_cutTimestamp.getSecs() - 10, 0);
    }

    Timestamp afterCut() const {
        return Timestamp(_cutTimestamp.getSecs() + 10, 0);
    }

    struct CoordinatorCounts {
        long long started;
        long long committed;
        long long aborted;
    };

    CoordinatorCounts coordinatorCounts() {
        BSONObjBuilder builder;
        ShardingStatistics::get(operationContext()).chunkOperationsStatistics.report(builder);
        const auto stats = builder.obj();
        return {stats["countChunkReaperStarted"].numberLong(),
                stats["countChunkReaperCommitted"].numberLong(),
                stats["countChunkReaperAborted"].numberLong()};
    }

    long long numCoordinatorDocuments() {
        DBDirectClient client(operationContext());
        return client.count(NamespaceString::kShardingDDLCoordinatorsNamespace);
    }

    void assertCoordinatorCounts(long long started, long long committed, long long aborted) {
        const auto counts = coordinatorCounts();
        ASSERT_EQ(started, counts.started);
        ASSERT_EQ(committed, counts.committed);
        ASSERT_EQ(aborted, counts.aborted);
    }

    unittest::ServerParameterGuard _featureFlag{"featureFlagChunkReaper", true};
    // The default batch size is 1. Use a large one so that every test except the one about batching
    // can reap all the eligible chunks in a single round.
    unittest::ServerParameterGuard _batchSize{"chunkReaperBatchSize", 1000};
    ReadWriteConcernDefaultsLookupMock _lookupMock;
    repl::PrimaryOnlyServiceRegistry* _registry = nullptr;
    long long _term = 0;
    boost::optional<FailPointEnableBlock> _historyWindowFp;
    Timestamp _cutTimestamp;
};

TEST_F(ChunkReaperTest, DoesNothingWhenFeatureFlagIsDisabled) {
    unittest::ServerParameterGuard featureFlag{"featureFlagChunkReaper", false};
    const auto uuid = insertCollection(kNss);
    const auto chunk = insertChunk(uuid, 0, kOtherShard, beforeCut());

    runReaper();

    ASSERT_TRUE(chunkExists(chunk));
    ASSERT_EQ(boost::none, historyFloorOf(uuid));
    // No coordinator is spawned.
    assertCoordinatorCounts(0, 0, 0);
}

TEST_F(ChunkReaperTest, RunsACoordinatorPerCollection) {
    const auto uuid1 = insertCollection(kNss);
    const auto uuid2 = insertCollection(kOtherNss);
    insertChunk(uuid1, 0, kOtherShard, beforeCut());
    insertChunk(uuid2, 0, kOtherShard, beforeCut());

    runReaper();
    assertCoordinatorCounts(2, 2, 0);
    ASSERT_EQ(0, numCoordinatorDocuments());

    // No coordinator is spawned when there is nothing to reap.
    runReaper();
    assertCoordinatorCounts(2, 2, 0);
}

TEST_F(ChunkReaperTest, DoesNotSpawnCoordinatorsForCollectionsWithoutChunksToReap) {
    const auto uuid = insertCollection(kNss);
    insertChunk(uuid, 0, kOtherShard, afterCut());
    insertChunk(uuid, 1, kMyShardName, beforeCut());

    runReaper();

    assertCoordinatorCounts(0, 0, 0);
}

TEST_F(ChunkReaperTest, DoesNothingWhenClusterTimeIsWithinHistoryWindow) {
    FailPointEnableBlock fp("overrideHistoryWindowInSecs",
                            BSON("seconds" << std::numeric_limits<int>::max()));
    const auto uuid = insertCollection(kNss);
    const auto chunk = insertChunk(uuid, 0, kOtherShard, Timestamp(1, 0));

    runReaper();

    ASSERT_TRUE(chunkExists(chunk));
    ASSERT_EQ(boost::none, historyFloorOf(uuid));
    assertCoordinatorCounts(0, 0, 0);
}

TEST_F(ChunkReaperTest, DoesNothingWhenThereAreNoChunks) {
    const auto uuid = insertCollection(kNss);

    runReaper();

    ASSERT_EQ(0, numChunks());
    ASSERT_EQ(boost::none, historyFloorOf(uuid));
}

TEST_F(ChunkReaperTest, ReapsChunkOwnedByOtherShardBeforeCut) {
    const auto uuid = insertCollection(kNss);
    const auto chunk = insertChunk(uuid, 0, kOtherShard, beforeCut());

    runReaper();

    ASSERT_FALSE(chunkExists(chunk));
    ASSERT_EQ(_cutTimestamp, historyFloorOf(uuid));
}

TEST_F(ChunkReaperTest, KeepsChunksOwnedByThisShard) {
    const auto uuid = insertCollection(kNss);
    const auto chunk = insertChunk(uuid, 0, kMyShardName, beforeCut());

    runReaper();

    ASSERT_TRUE(chunkExists(chunk));
    ASSERT_EQ(boost::none, historyFloorOf(uuid));
}

TEST_F(ChunkReaperTest, KeepsChunksStillReachableByPointInTimeQueries) {
    const auto uuid = insertCollection(kNss);
    const auto afterCutChunk = insertChunk(uuid, 0, kOtherShard, afterCut());
    // The filter is strict: a chunk moved exactly at the cut timestamp must be kept.
    const auto atCutChunk = insertChunk(uuid, 1, kOtherShard, _cutTimestamp);

    runReaper();

    ASSERT_TRUE(chunkExists(afterCutChunk));
    ASSERT_TRUE(chunkExists(atCutChunk));
    ASSERT_EQ(boost::none, historyFloorOf(uuid));
}


TEST_F(ChunkReaperTest, CoordinatorIsAbortedOnNonRetryableError) {
    const auto uuid = insertCollection(kNss);
    insertChunk(uuid, 0, kOtherShard, beforeCut());
    setAllowChunkOperations(kNss, false);

    ASSERT_THROWS_CODE(runReaper(), DBException, ErrorCodes::ConflictingOperationInProgress);

    assertCoordinatorCounts(1, 0, 1);
    ASSERT_EQ(0, numCoordinatorDocuments());
    // The registry lock is released.
    ASSERT_OK(registerSplitOrMergeChunk().getStatus());
}

TEST_F(ChunkReaperTest, ReleasesRegistryLockAfterRound) {
    const auto uuid = insertCollection(kNss);
    insertChunk(uuid, 0, kOtherShard, beforeCut());

    runReaper();

    ASSERT_OK(registerSplitOrMergeChunk().getStatus());
}

TEST_F(ChunkReaperTest, ChunkOperationsWaitForOngoingCoordinatorOfTheirCollection) {
    const auto uuid = insertCollection(kNss);
    insertCollection(kOtherNss);
    insertChunk(uuid, 0, kOtherShard, beforeCut());

    // Hang the coordinator right before it releases its locks.
    auto* fp = globalFailPointRegistry().find("hangBeforeRemovingCoordinatorDocument");
    const auto timesEntered = fp->setMode(FailPoint::alwaysOn);
    auto reaperFuture = launchAsync([&] {
        ThreadClient tc("ChunkReaperTest", getServiceContext()->getService());
        auto opCtx = tc->makeOperationContext();
        ChunkReaper::get(opCtx.get())->runOnce_forTest(opCtx.get());
    });
    fp->waitForTimesEntered(timesEntered + 1);

    // The coordinator has done all its work without persisting its state document.
    ASSERT_EQ(0, numCoordinatorDocuments());

    // Chunk operations on other collections can proceed.
    ASSERT_OK(registerSplitOrMergeChunk(kOtherNss).getStatus());

    // Chunk operations on the same collection wait for the coordinator.
    std::atomic<bool> registered{false};
    auto chunkOperationFuture = launchAsync([&] {
        ThreadClient tc("ChunkReaperTest", getServiceContext()->getService());
        auto opCtx = tc->makeOperationContext();
        ASSERT_OK(
            ActiveMigrationsRegistry::get(opCtx.get())
                .registerSplitOrMergeChunk(
                    opCtx.get(), kNss, ChunkRange(BSON("_id" << MINKEY), BSON("_id" << MAXKEY)))
                .getStatus());
        registered.store(true);
    });
    sleepmillis(100);
    ASSERT_FALSE(registered.load());

    fp->setMode(FailPoint::off);
    reaperFuture.default_timed_get();
    chunkOperationFuture.default_timed_get();
    ASSERT_TRUE(registered.load());
}

TEST_F(ChunkReaperTest, RoundWaitsForOngoingChunkOperations) {
    const auto uuid = insertCollection(kNss);
    const auto chunk = insertChunk(uuid, 0, kOtherShard, beforeCut());

    auto scopedSplitMerge = uassertStatusOK(registerSplitOrMergeChunk());
    std::atomic<bool> done{false};
    auto future = launchAsync([&] {
        ThreadClient tc("ChunkReaperTest", getServiceContext()->getService());
        auto opCtx = tc->makeOperationContext();
        ChunkReaper::get(opCtx.get())->runOnce_forTest(opCtx.get());
        done.store(true);
    });

    // The round can't reap anything while the chunk operation is in progress.
    sleepmillis(100);
    ASSERT_FALSE(done.load());
    ASSERT_TRUE(chunkExists(chunk));

    {
        auto released = std::move(scopedSplitMerge);
    }
    future.default_timed_get();
    ASSERT_FALSE(chunkExists(chunk));
}

TEST_F(ChunkReaperTest, ReapsOnlyEligibleChunksFromMixedSet) {
    const auto uuid = insertCollection(kNss);
    const auto reapable1 = insertChunk(uuid, 0, kOtherShard, beforeCut());
    const auto reapable2 = insertChunk(uuid, 1, kOtherShard, Timestamp(1, 0));
    const auto owned = insertChunk(uuid, 2, kMyShardName, beforeCut());
    const auto recent = insertChunk(uuid, 3, kOtherShard, afterCut());

    runReaper();

    ASSERT_FALSE(chunkExists(reapable1));
    ASSERT_FALSE(chunkExists(reapable2));
    ASSERT_TRUE(chunkExists(owned));
    ASSERT_TRUE(chunkExists(recent));
    ASSERT_EQ(2, numChunks());
    ASSERT_EQ(_cutTimestamp, historyFloorOf(uuid));
}

TEST_F(ChunkReaperTest, RaisesHistoryFloorOnlyOfCollectionsWithReapedChunks) {
    const auto reapedUuid = insertCollection(kNss);
    const auto untouchedUuid = insertCollection(kOtherNss);
    insertChunk(reapedUuid, 0, kOtherShard, beforeCut());
    const auto keptChunk = insertChunk(untouchedUuid, 0, kOtherShard, afterCut());

    runReaper();

    ASSERT_EQ(_cutTimestamp, historyFloorOf(reapedUuid));
    ASSERT_EQ(boost::none, historyFloorOf(untouchedUuid));
    ASSERT_TRUE(chunkExists(keptChunk));
}

TEST_F(ChunkReaperTest, RaisesHistoryFloorOfEveryCollectionWithReapedChunks) {
    const auto uuid1 = insertCollection(kNss);
    const auto uuid2 = insertCollection(kOtherNss);
    insertChunk(uuid1, 0, kOtherShard, beforeCut());
    insertChunk(uuid1, 1, kOtherShard, beforeCut());
    insertChunk(uuid2, 0, kOtherShard, beforeCut());

    runReaper();

    ASSERT_EQ(0, numChunks());
    ASSERT_EQ(_cutTimestamp, historyFloorOf(uuid1));
    ASSERT_EQ(_cutTimestamp, historyFloorOf(uuid2));
}

TEST_F(ChunkReaperTest, RaisesLowerPersistedHistoryFloor) {
    const auto uuid = insertCollection(kNss, Timestamp(1, 0));
    insertChunk(uuid, 0, kOtherShard, beforeCut());

    runReaper();

    ASSERT_EQ(_cutTimestamp, historyFloorOf(uuid));
}

TEST_F(ChunkReaperTest, NeverLowersHigherPersistedHistoryFloor) {
    const auto higherFloor = afterCut();
    const auto uuid = insertCollection(kNss, higherFloor);
    const auto chunk = insertChunk(uuid, 0, kOtherShard, beforeCut());

    runReaper();

    ASSERT_FALSE(chunkExists(chunk));
    ASSERT_EQ(higherFloor, historyFloorOf(uuid));
}

TEST_F(ChunkReaperTest, IgnoresChunksOfCollectionsWithoutDocument) {
    const auto orphanedChunk = insertChunk(UUID::gen(), 0, kOtherShard, beforeCut());

    ASSERT_DOES_NOT_THROW(runReaper());

    ASSERT_TRUE(chunkExists(orphanedChunk));
    assertCoordinatorCounts(0, 0, 0);
}

TEST_F(ChunkReaperTest, SkipsCollectionsWithChunkOperationsDisallowed) {
    const auto disallowedUuid = insertCollection(kNss);
    const auto allowedUuid = insertCollection(kOtherNss);
    const auto disallowedChunk = insertChunk(disallowedUuid, 0, kOtherShard, beforeCut());
    const auto allowedChunk = insertChunk(allowedUuid, 0, kOtherShard, beforeCut());
    setAllowChunkOperations(kNss, false);

    // The round reaps the other collections, and then reports the error.
    ASSERT_THROWS_CODE(runReaper(), DBException, ErrorCodes::ConflictingOperationInProgress);

    ASSERT_TRUE(chunkExists(disallowedChunk));
    ASSERT_EQ(boost::none, historyFloorOf(disallowedUuid));
    ASSERT_FALSE(chunkExists(allowedChunk));
    ASSERT_EQ(_cutTimestamp, historyFloorOf(allowedUuid));
    assertCoordinatorCounts(2, 1, 1);

    setAllowChunkOperations(kNss, true);
    runReaper();
    ASSERT_FALSE(chunkExists(disallowedChunk));
}

TEST_F(ChunkReaperTest, DoesNotReapChunksOfCollectionRenamedAfterBeingFound) {
    const auto uuid = insertCollection(kNss);
    const auto chunk = insertChunk(uuid, 0, kOtherShard, beforeCut());

    // Rename the collection, keeping its UUID, after the round found it under its old namespace
    // but before the coordinator started.
    auto* fp = globalFailPointRegistry().find("hangChunkReaperBeforeStartingCoordinator");
    const auto timesEntered = fp->setMode(FailPoint::alwaysOn);
    auto reaperFuture = launchAsync([&] {
        ThreadClient tc("ChunkReaperTest", getServiceContext()->getService());
        auto opCtx = tc->makeOperationContext();
        ASSERT_THROWS_CODE(ChunkReaper::get(opCtx.get())->runOnce_forTest(opCtx.get()),
                           DBException,
                           ErrorCodes::ConflictingOperationInProgress);
    });
    fp->waitForTimesEntered(timesEntered + 1);
    renameInShardCatalog(kNss, kOtherNss);
    fp->setMode(FailPoint::off);
    reaperFuture.default_timed_get();

    ASSERT_TRUE(chunkExists(chunk));
    ASSERT_EQ(boost::none, historyFloorOf(uuid));
    assertCoordinatorCounts(1, 0, 1);

    // The next round finds the collection under its new namespace.
    runReaper();
    ASSERT_FALSE(chunkExists(chunk));
    ASSERT_EQ(_cutTimestamp, historyFloorOf(uuid));
}

// The reaper needs several rounds to reap the chunks of a collection, and the history window
// shrinks and then grows back in between. A round must only reap chunks below the history floor
// it persists, and the floor must never go back, so that PIT reads at or above the floor never
// interpret a reaped chunk as a gap in the ownership of this shard.
TEST_F(ChunkReaperTest, HistoryFloorCoversReapedChunksWhileHistoryWindowChanges) {
    constexpr int kBatchSize = 10;
    unittest::ServerParameterGuard batchSize{"chunkReaperBatchSize", kBatchSize};
    const auto uuid = insertCollection(kNss);

    // 100 chunks that moved to another shard every 4 seconds during the last 400 seconds.
    struct ReapableChunk {
        OID id;
        Timestamp onCurrentShardSince;
        bool exists = true;
    };
    const auto startSecs = clusterTimeSecs();
    std::vector<ReapableChunk> chunks;
    for (int i = 0; i < 100; ++i) {
        const Timestamp onCurrentShardSince(startSecs - 400 + 4 * i, 0);
        chunks.push_back(
            {insertChunk(uuid, i, kOtherShard, onCurrentShardSince), onCurrentShardSince});
    }

    // Time moves forward by 10 seconds between rounds. The window shrinks from 300 to 30 seconds
    // for two rounds, which raises the floor well above the cut of the rounds before and after.
    const std::vector<int> historyWindowPerRound{300, 300, 300, 30, 30, 300, 300, 300};
    boost::optional<Timestamp> previousFloor;
    for (size_t round = 0; round < historyWindowPerRound.size(); ++round) {
        const auto nowSecs = startSecs + 10 * static_cast<long long>(round);
        advanceClusterTimeTo(nowSecs);
        setHistoryWindow(historyWindowPerRound[round]);
        const Timestamp cut(nowSecs - historyWindowPerRound[round], 0);
        const auto numReapable = std::count_if(chunks.begin(), chunks.end(), [&](const auto& c) {
            return c.exists && c.onCurrentShardSince < cut;
        });

        runReaper();

        const auto floor = historyFloorOf(uuid);
        int numReaped = 0;
        for (auto& chunk : chunks) {
            if (!chunk.exists || chunkExists(chunk.id)) {
                continue;
            }
            chunk.exists = false;
            ++numReaped;
            ASSERT_LT(chunk.onCurrentShardSince, cut) << "round " << round;
            ASSERT_TRUE(floor) << "round " << round;
            ASSERT_LT(chunk.onCurrentShardSince, *floor) << "round " << round;
        }
        ASSERT_EQ(std::min<long>(kBatchSize, numReapable), numReaped) << "round " << round;

        if (numReaped > 0) {
            // The floor is raised to the cut of the round, but never lowered.
            ASSERT_EQ(std::max(previousFloor.value_or(Timestamp()), cut), floor)
                << "round " << round;
        } else {
            ASSERT_EQ(previousFloor, floor) << "round " << round;
        }
        previousFloor = floor;
    }

    // The floor is still the cut of the last round with the 30 seconds window.
    ASSERT_EQ(Timestamp(startSecs + 40 - 30, 0), previousFloor);
}

// The cut timestamp of a round is fixed when the round starts, so a history window change while
// the round is in progress doesn't affect the chunks it reaps nor the floor it persists.
TEST_F(ChunkReaperTest, HistoryWindowChangeDuringRoundDoesNotAffectIt) {
    const auto uuid = insertCollection(kNss);
    const auto reapableChunk = insertChunk(uuid, 0, kOtherShard, beforeCut());
    const auto recentChunk = insertChunk(uuid, 1, kOtherShard, afterCut());

    auto* fp = globalFailPointRegistry().find("hangChunkReaperBeforeStartingCoordinator");
    const auto timesEntered = fp->setMode(FailPoint::alwaysOn);
    auto reaperFuture = launchAsync([&] {
        ThreadClient tc("ChunkReaperTest", getServiceContext()->getService());
        auto opCtx = tc->makeOperationContext();
        ChunkReaper::get(opCtx.get())->runOnce_forTest(opCtx.get());
    });
    fp->waitForTimesEntered(timesEntered + 1);
    // With this window, the recent chunk would be reapable too.
    setHistoryWindow(1);
    fp->setMode(FailPoint::off);
    reaperFuture.default_timed_get();

    ASSERT_FALSE(chunkExists(reapableChunk));
    ASSERT_TRUE(chunkExists(recentChunk));
    ASSERT_EQ(_cutTimestamp, historyFloorOf(uuid));
}

TEST_F(ChunkReaperTest, ReapsAtMostBatchSizeChunksPerRound) {
    unittest::ServerParameterGuard batchSize{"chunkReaperBatchSize", 2};
    const auto uuid = insertCollection(kNss);
    for (int i = 0; i < 5; ++i) {
        insertChunk(uuid, i, kOtherShard, beforeCut());
    }

    runReaper();
    ASSERT_EQ(3, numChunks());
    ASSERT_EQ(_cutTimestamp, historyFloorOf(uuid));

    runReaper();
    ASSERT_EQ(1, numChunks());

    runReaper();
    ASSERT_EQ(0, numChunks());

    // A further round with nothing left to reap is a no-op.
    runReaper();
    ASSERT_EQ(0, numChunks());
    ASSERT_EQ(_cutTimestamp, historyFloorOf(uuid));
}

TEST_F(ChunkReaperTest, BatchSizeIsSharedByAllTheCollectionsOfARound) {
    unittest::ServerParameterGuard batchSize{"chunkReaperBatchSize", 3};
    const auto uuid1 = insertCollection(kNss);
    const auto uuid2 = insertCollection(kOtherNss);
    for (int i = 0; i < 2; ++i) {
        insertChunk(uuid1, i, kOtherShard, beforeCut());
        insertChunk(uuid2, i, kOtherShard, beforeCut());
    }

    runReaper();
    ASSERT_EQ(1, numChunks());
    assertCoordinatorCounts(2, 2, 0);
}

TEST_F(ChunkReaperTest, StopsSpawningCoordinatorsOnceBatchSizeIsReached) {
    unittest::ServerParameterGuard batchSize{"chunkReaperBatchSize", 2};
    const auto uuid1 = insertCollection(kNss);
    const auto uuid2 = insertCollection(kOtherNss);
    for (int i = 0; i < 2; ++i) {
        insertChunk(uuid1, i, kOtherShard, beforeCut());
        insertChunk(uuid2, i, kOtherShard, beforeCut());
    }

    runReaper();
    ASSERT_EQ(2, numChunks());
    assertCoordinatorCounts(1, 1, 0);
}

TEST_F(ChunkReaperTest, AbortsRoundInsteadOfRetryingTransaction) {
    unittest::ServerParameterGuard batchSize{"chunkReaperBatchSize", 4};
    const auto uuid = insertCollection(kNss);
    for (int i = 0; i < 10; ++i) {
        insertChunk(uuid, i, kOtherShard, beforeCut());
    }

    {
        FailPointEnableBlock fp("chunkReaperFailBeforeDeletingChunks",
                                FailPoint::ModeOptions{FailPoint::nTimes, 1, {}});
        // Have the error code in a constant to prevent the linter from flagging it as duplicate.
        static constexpr int kReapTransactionFailedCode = 14038603;
        ASSERT_EQ(ErrorCodes::Error(kReapTransactionFailedCode), runReaperAdvancingMockClock());
    }

    ASSERT_EQ(10, numChunks());
    ASSERT_EQ(boost::none, historyFloorOf(uuid));
    assertCoordinatorCounts(1, 0, 1);
    ASSERT_EQ(0, numCoordinatorDocuments());

    // The next round tries again with the configured batch size.
    runReaper();
    ASSERT_EQ(6, numChunks());
    ASSERT_EQ(_cutTimestamp, historyFloorOf(uuid));
    assertCoordinatorCounts(2, 1, 1);
}

}  // namespace
}  // namespace mongo
