// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/global_catalog/ddl/chunk_reaper.h"

#include "mongo/bson/oid.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/global_catalog/type_chunk.h"
#include "mongo/db/global_catalog/type_chunk_range.h"
#include "mongo/db/global_catalog/type_collection.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/db/sharding_environment/shard_server_test_fixture.h"
#include "mongo/db/topology/vector_clock/vector_clock_mutable.h"
#include "mongo/db/versioning_protocol/chunk_version.h"
#include "mongo/logv2/log_component.h"
#include "mongo/logv2/log_severity.h"
#include "mongo/unittest/log_capture.h"
#include "mongo/unittest/log_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"

#include <algorithm>
#include <limits>
#include <string>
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

// Logged by the reaper for each collection it finds with chunks to reap.
constexpr int kFoundCollectionLogId = 14038506;

class ChunkReaperTest : public ShardServerTestFixture {
protected:
    // The reaper finds the collections with chunks to reap through a '$group' aggregation, which
    // may spill to disk.
    ChunkReaperTest() : ShardServerTestFixture(Options{}.enableSpillEngine()) {}

    void setUp() override {
        ShardServerTestFixture::setUp();
        auto opCtx = operationContext();

        createTestCollection(opCtx, NamespaceString::kConfigShardCatalogCollectionsNamespace);
        createTestCollection(opCtx, NamespaceString::kConfigShardCatalogChunksNamespace);

        // Push the cluster time well ahead of the wall clock so that the cut timestamp is stable.
        const auto clusterTimeSecs =
            durationCount<Seconds>(Date_t::now().toDurationSinceEpoch()) + 1'000'000;
        VectorClockMutable::get(opCtx)->tickClusterTimeTo(
            LogicalTime(Timestamp(clusterTimeSecs, 0)));
        _cutTimestamp = Timestamp(clusterTimeSecs - kHistoryWindowSecs, 0);

        _historyWindowFp.emplace("overrideHistoryWindowInSecs",
                                 BSON("seconds" << kHistoryWindowSecs));
    }

    void tearDown() override {
        _historyWindowFp.reset();
        ShardServerTestFixture::tearDown();
    }

    void runReaper() {
        _logs.start();
        ChunkReaper::get(operationContext())->runOnce_forTest(operationContext());
        _logs.stop();
    }

    UUID insertCollection(const NamespaceString& nss) {
        const auto uuid = UUID::gen();
        CollectionType coll{
            nss, OID::gen(), Timestamp(1, 0), Date_t::now(), uuid, kShardKeyPattern};
        DBDirectClient client(operationContext());
        client.insert(NamespaceString::kConfigShardCatalogCollectionsNamespace,
                      coll.toShardCatalogBSON());
        return uuid;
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

    long long numChunks() {
        DBDirectClient client(operationContext());
        return client.count(NamespaceString::kConfigShardCatalogChunksNamespace);
    }

    // Namespaces of the collections that the last round found with chunks to reap.
    std::vector<std::string> foundCollections() const {
        std::vector<std::string> namespaces;
        for (const auto& line : _logs.getBSON()) {
            if (line["id"].numberInt() == kFoundCollectionLogId) {
                namespaces.push_back(line["attr"]["namespace"].str());
            }
        }
        return namespaces;
    }

    size_t numFoundCollections() const {
        return foundCollections().size();
    }

    bool wasFound(const NamespaceString& nss) const {
        const auto namespaces = foundCollections();
        return std::find(namespaces.begin(), namespaces.end(), nss.toString_forTest()) !=
            namespaces.end();
    }

    Timestamp beforeCut() const {
        return Timestamp(_cutTimestamp.getSecs() - 10, 0);
    }

    Timestamp afterCut() const {
        return Timestamp(_cutTimestamp.getSecs() + 10, 0);
    }

    unittest::ServerParameterGuard _featureFlag{"featureFlagChunkReaper", true};
    unittest::MinimumLoggedSeverityGuard _logSeverity{logv2::LogComponent::kSharding,
                                                      logv2::LogSeverity::Debug(2)};
    unittest::LogCaptureGuard _logs{false};
    boost::optional<FailPointEnableBlock> _historyWindowFp;
    Timestamp _cutTimestamp;
};

TEST_F(ChunkReaperTest, DoesNothingWhenFeatureFlagIsDisabled) {
    unittest::ServerParameterGuard featureFlag{"featureFlagChunkReaper", false};
    const auto uuid = insertCollection(kNss);
    insertChunk(uuid, 0, kOtherShard, beforeCut());

    runReaper();

    ASSERT_EQ(0, numFoundCollections());
}

TEST_F(ChunkReaperTest, DoesNothingWhenClusterTimeIsWithinHistoryWindow) {
    FailPointEnableBlock fp("overrideHistoryWindowInSecs",
                            BSON("seconds" << std::numeric_limits<int>::max()));
    const auto uuid = insertCollection(kNss);
    insertChunk(uuid, 0, kOtherShard, Timestamp(1, 0));

    runReaper();

    ASSERT_EQ(0, numFoundCollections());
}

TEST_F(ChunkReaperTest, DoesNothingWhenThereAreNoChunks) {
    insertCollection(kNss);

    runReaper();

    ASSERT_EQ(0, numFoundCollections());
}

TEST_F(ChunkReaperTest, FindsCollectionWithChunkOwnedByOtherShardBeforeCut) {
    const auto uuid = insertCollection(kNss);
    insertChunk(uuid, 0, kOtherShard, beforeCut());

    runReaper();

    ASSERT_EQ(1, numFoundCollections());
    ASSERT_TRUE(wasFound(kNss));
    // TODO (SERVER-140386): Reaping isn't implemented yet, so the chunk is kept.
    ASSERT_EQ(1, numChunks());
}

TEST_F(ChunkReaperTest, IgnoresChunksOwnedByThisShard) {
    const auto uuid = insertCollection(kNss);
    insertChunk(uuid, 0, kMyShardName, beforeCut());

    runReaper();

    ASSERT_EQ(0, numFoundCollections());
}

TEST_F(ChunkReaperTest, IgnoresChunksStillReachableByPointInTimeQueries) {
    const auto uuid = insertCollection(kNss);
    insertChunk(uuid, 0, kOtherShard, afterCut());

    runReaper();

    ASSERT_EQ(0, numFoundCollections());
}

TEST_F(ChunkReaperTest, FindsCollectionWithChunksLackingOnCurrentShardSince) {
    const auto uuid = insertCollection(kNss);
    insertChunk(uuid, 0, kOtherShard, boost::none);

    runReaper();

    ASSERT_EQ(1, numFoundCollections());
    ASSERT_TRUE(wasFound(kNss));
}

TEST_F(ChunkReaperTest, FindsEachCollectionWithChunksToReapOnce) {
    const auto uuid1 = insertCollection(kNss);
    const auto uuid2 = insertCollection(kOtherNss);
    const auto thirdNss = NamespaceString::createNamespaceString_forTest("TestDB", "ThirdColl");
    const auto uuid3 = insertCollection(thirdNss);
    insertChunk(uuid1, 0, kOtherShard, beforeCut());
    insertChunk(uuid1, 1, kOtherShard, beforeCut());
    insertChunk(uuid2, 0, kOtherShard, beforeCut());
    insertChunk(uuid3, 0, kMyShardName, beforeCut());

    runReaper();

    ASSERT_EQ(2, numFoundCollections());
    ASSERT_TRUE(wasFound(kNss));
    ASSERT_TRUE(wasFound(kOtherNss));
    ASSERT_FALSE(wasFound(thirdNss));
}

TEST_F(ChunkReaperTest, IgnoresChunksOfCollectionsMissingFromTheShardCatalog) {
    const auto uuid = insertCollection(kNss);
    insertChunk(uuid, 0, kOtherShard, beforeCut());
    insertChunk(UUID::gen(), 0, kOtherShard, beforeCut());

    runReaper();

    ASSERT_EQ(1, numFoundCollections());
    ASSERT_TRUE(wasFound(kNss));
}

}  // namespace
}  // namespace mongo
