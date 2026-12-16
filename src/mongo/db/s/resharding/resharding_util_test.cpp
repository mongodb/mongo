// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/db/s/resharding/resharding_util.h"

#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/oid.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/admission/execution_control/execution_admission_context.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/exec/agg/pipeline_builder.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/global_catalog/sharding_catalog_client.h"
#include "mongo/db/global_catalog/type_chunk.h"
#include "mongo/db/global_catalog/type_shard.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/aggregation_context_fixture.h"
#include "mongo/db/pipeline/document_source.h"
#include "mongo/db/pipeline/document_source_mock.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/s/resharding/resharding_coordinator_service_util.h"
#include "mongo/db/s/resharding/resharding_noop_o2_field_gen.h"
#include "mongo/db/s/resharding/resharding_runtime_server_parameters_gen.h"
#include "mongo/db/s/resharding/resharding_tunables.h"
#include "mongo/db/s/resharding/resharding_txn_cloner.h"
#include "mongo/db/server_options.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/db/session/logical_session_id.h"
#include "mongo/db/session/logical_session_id_gen.h"
#include "mongo/db/session/session_txn_record_gen.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/shard_catalog/index_catalog.h"
#include "mongo/db/sharding_environment/config_server_test_fixture.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/db/version_context.h"
#include "mongo/otel/telemetry_context_holder.h"
#include "mongo/otel/traces/span/span.h"
#include "mongo/otel/traces/telemetry_context_serialization.h"
#include "mongo/otel/traces/traces_test_util.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/cancellation.h"
#include "mongo/util/concurrency/thread_pool.h"
#include "mongo/util/duration.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/uuid.h"

#include <algorithm>
#include <cstddef>
#include <deque>
#include <functional>
#include <vector>

#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>


#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest


namespace mongo {
namespace resharding {
namespace {
using namespace std::literals::string_view_literals;

class ReshardingUtilTest : public ConfigServerTestFixture {
protected:
    void setUp() override {
        ConfigServerTestFixture::setUp();
        ShardType shard1;
        shard1.setName("a");
        shard1.setHost("a:1234");
        ShardType shard2;
        shard2.setName("b");
        shard2.setHost("b:1234");
        setupShards({shard1, shard2});
    }
    void tearDown() override {
        ConfigServerTestFixture::tearDown();
    }

    std::string shardKey() {
        return _shardKey;
    }

    const KeyPattern& keyPattern() {
        return _shardKeyPattern.getKeyPattern();
    }

    NamespaceString nss() {
        return _nss;
    }

    ReshardingZoneType makeZone(const ChunkRange range, std::string zoneName) {
        return ReshardingZoneType(zoneName, range.getMin(), range.getMax());
    }

    std::string zoneName(std::string zoneNum) {
        return "_zoneName" + zoneNum;
    }

    void validateIndexes(std::vector<BSONObj>& sourceSpecs,
                         std::vector<BSONObj>& recipientSpecs,
                         ErrorCodes::Error code) {
        if (code == ErrorCodes::OK) {
            ASSERT_DOES_NOT_THROW(verifyIndexSpecsMatch(sourceSpecs.cbegin(),
                                                        sourceSpecs.cend(),
                                                        recipientSpecs.cbegin(),
                                                        recipientSpecs.cend()));
        } else {
            ASSERT_THROWS_CODE(verifyIndexSpecsMatch(sourceSpecs.cbegin(),
                                                     sourceSpecs.cend(),
                                                     recipientSpecs.cbegin(),
                                                     recipientSpecs.cend()),
                               DBException,
                               code);
        }
    }

    void validateIndexes(const BSONObj& sourceSpec,
                         const BSONObj& recipientSpec,
                         ErrorCodes::Error code) {
        std::vector<BSONObj> sourceIndexSpecs;
        std::vector<BSONObj> recipientSpecs;

        sourceIndexSpecs.push_back(sourceSpec);
        recipientSpecs.push_back(recipientSpec);
        validateIndexes(sourceIndexSpecs, recipientSpecs, code);
    }

    ShardId primaryShardId() const {
        return ShardId{"a"};
    }

private:
    const NamespaceString _nss = NamespaceString::createNamespaceString_forTest("test.foo");
    const std::string _shardKey = "x";
    const ShardKeyPattern _shardKeyPattern = ShardKeyPattern(BSON("x" << "hashed"));
};

TEST(SimpleReshardingUtilTest, DonorReadPreferenceOverride) {
    const ReadPreferenceSetting defaultReadPref{ReadPreference::Nearest, Seconds(90)};
    const auto notOverridden = getDonorReadPreference(defaultReadPref);
    ASSERT_EQ(ReadPreference::Nearest, notOverridden.pref);
    ASSERT_EQ(Seconds(90), notOverridden.maxStalenessSeconds);

    FailPointEnableBlock fp("reshardingDonorReadPreferenceOverride",
                            BSON("mode" << "secondary"
                                        << "tags" << BSON_ARRAY(BSON("role" << "frozen"))));
    const auto overridden = getDonorReadPreference(defaultReadPref);
    ASSERT_EQ(ReadPreference::SecondaryOnly, overridden.pref);
    ASSERT_BSONOBJ_EQ(BSON_ARRAY(BSON("role" << "frozen")), overridden.tags.getTagBSON());

    // The override replaces the default in full, including maxStalenessSeconds.
    ASSERT_EQ(Seconds(0), overridden.maxStalenessSeconds);
}

// Confirm the highest minFetchTimestamp is properly computed.
TEST(SimpleReshardingUtilTest, HighestMinFetchTimestampSucceeds) {
    std::vector<DonorShardEntry> donorShards{
        makeDonorShard(ShardId("s0"), DonorStateEnum::kDonatingInitialData, Timestamp(10, 2)),
        makeDonorShard(ShardId("s1"), DonorStateEnum::kDonatingInitialData, Timestamp(10, 3)),
        makeDonorShard(ShardId("s2"), DonorStateEnum::kDonatingInitialData, Timestamp(10, 1))};
    auto highestMinFetchTimestamp = getHighestMinFetchTimestamp(donorShards);
    ASSERT_EQ(Timestamp(10, 3), highestMinFetchTimestamp);
}

TEST(SimpleReshardingUtilTest, HighestMinFetchTimestampThrowsWhenDonorMissingTimestamp) {
    std::vector<DonorShardEntry> donorShards{
        makeDonorShard(ShardId("s0"), DonorStateEnum::kDonatingInitialData, Timestamp(10, 3)),
        makeDonorShard(ShardId("s1"), DonorStateEnum::kDonatingInitialData),
        makeDonorShard(ShardId("s2"), DonorStateEnum::kDonatingInitialData, Timestamp(10, 2))};
    ASSERT_THROWS_CODE(getHighestMinFetchTimestamp(donorShards), DBException, 4957300);
}

TEST(SimpleReshardingUtilTest,
     HighestMinFetchTimestampSucceedsWithDonorStateGTkDonatingOplogEntries) {
    std::vector<DonorShardEntry> donorShards{
        makeDonorShard(ShardId("s0"), DonorStateEnum::kBlockingWrites, Timestamp(10, 2)),
        makeDonorShard(ShardId("s1"), DonorStateEnum::kDonatingOplogEntries, Timestamp(10, 3)),
        makeDonorShard(ShardId("s2"), DonorStateEnum::kDonatingOplogEntries, Timestamp(10, 1))};
    auto highestMinFetchTimestamp = getHighestMinFetchTimestamp(donorShards);
    ASSERT_EQ(Timestamp(10, 3), highestMinFetchTimestamp);
}

// Temporary resharding namespace construction tests.

TEST(SimpleReshardingUtilTest, ConstructLegacyTemporaryReshardingNssExcludesSourceName) {
    const auto sourceNss = NamespaceString::createNamespaceString_forTest("test.orders");
    const auto sourceUuid = UUID::gen();

    const auto tempNss = resharding::constructLegacyTemporaryReshardingNss(sourceNss, sourceUuid);

    ASSERT_EQ(tempNss,
              NamespaceString::createNamespaceString_forTest(
                  "test", "system.resharding." + sourceUuid.toString()));
    ASSERT_EQ(tempNss.coll().find("orders"), std::string::npos);
}

TEST(SimpleReshardingUtilTest, ConstructTemporaryReshardingNssIncludesSourceName) {
    const auto sourceNss = NamespaceString::createNamespaceString_forTest("test.foo");
    const auto sourceUuid = UUID::gen();

    const auto tempNss = resharding::constructTemporaryReshardingNss(sourceNss, sourceUuid);

    ASSERT_EQ(tempNss,
              NamespaceString::createNamespaceString_forTest(
                  "test", "system.resharding.foo." + sourceUuid.toString()));
    ASSERT_TRUE(tempNss.isTemporaryReshardingCollection());
}

TEST(SimpleReshardingUtilTest, ConstructTemporaryReshardingNssTruncatesLongSourceName) {
    const auto sourceNss = NamespaceString::createNamespaceString_forTest(
        "test", "orders_2024_q1" + std::string(200, 'x'));
    const auto sourceUuid = UUID::gen();

    const auto tempNss = resharding::constructTemporaryReshardingNss(sourceNss, sourceUuid);

    // The name keeps its leading characters, and the truncated namespace fills the remaining limit
    // exactly.
    ASSERT_EQ(tempNss.size(), NamespaceString::MaxUserNsShardedCollectionLen);
    ASSERT_TRUE(tempNss.coll().starts_with("system.resharding.orders_2024_q1"));
    ASSERT_TRUE(tempNss.coll().ends_with("." + sourceUuid.toString()));
}

TEST(SimpleReshardingUtilTest, ConstructTemporaryReshardingNssTruncatesMultibyteSourceName) {
    // "é" is two bytes in UTF-8, and the 175 byte name budget is not a multiple of that, so the
    // name has to be cut on a character boundary rather than at the budget.
    const auto repeated = [](const char* str, int count) {
        std::string result;
        for (int i = 0; i < count; ++i) {
            result += str;
        }
        return result;
    };

    const auto sourceNss =
        NamespaceString::createNamespaceString_forTest("test", repeated("\xc3\xa9", 100));
    const auto sourceUuid = UUID::gen();

    const auto tempNss = resharding::constructTemporaryReshardingNss(sourceNss, sourceUuid);

    ASSERT_EQ(tempNss.coll(),
              "system.resharding." + repeated("\xc3\xa9", 87) + "." + sourceUuid.toString());
    ASSERT_LE(tempNss.size(), NamespaceString::MaxUserNsShardedCollectionLen);
}

// Validate resharded chunks tests.

TEST_F(ReshardingUtilTest, SuccessfulValidateReshardedChunkCase) {
    std::vector<ReshardedChunk> chunks;
    chunks.emplace_back(ShardId("a"), keyPattern().globalMin(), BSON(shardKey() << 0));
    chunks.emplace_back(ShardId("b"), BSON(shardKey() << 0), keyPattern().globalMax());

    validateReshardedChunks(chunks, operationContext(), keyPattern());
}

TEST_F(ReshardingUtilTest, FailWhenHoleInChunkRange) {
    std::vector<ReshardedChunk> chunks;
    chunks.emplace_back(ShardId("a"), keyPattern().globalMin(), BSON(shardKey() << 0));
    chunks.emplace_back(ShardId("b"), BSON(shardKey() << 20), keyPattern().globalMax());

    ASSERT_THROWS_CODE(validateReshardedChunks(chunks, operationContext(), keyPattern()),
                       DBException,
                       ErrorCodes::BadValue);
}

TEST_F(ReshardingUtilTest, FailWhenOverlapInChunkRange) {
    std::vector<ReshardedChunk> chunks;
    chunks.emplace_back(ShardId("a"), keyPattern().globalMin(), BSON(shardKey() << 10));
    chunks.emplace_back(ShardId("b"), BSON(shardKey() << 5), keyPattern().globalMax());

    ASSERT_THROWS_CODE(validateReshardedChunks(chunks, operationContext(), keyPattern()),
                       DBException,
                       ErrorCodes::BadValue);
}

TEST_F(ReshardingUtilTest, FailWhenChunkRangeDoesNotStartAtGlobalMin) {
    std::vector<ReshardedChunk> chunks;

    chunks.emplace_back(ShardId("a"), BSON(shardKey() << 10), BSON(shardKey() << 20));
    chunks.emplace_back(ShardId("b"), BSON(shardKey() << 20), keyPattern().globalMax());

    ASSERT_THROWS_CODE(validateReshardedChunks(chunks, operationContext(), keyPattern()),
                       DBException,
                       ErrorCodes::BadValue);
}

TEST_F(ReshardingUtilTest, FailWhenChunkRangeDoesNotEndAtGlobalMax) {
    std::vector<ReshardedChunk> chunks;
    chunks.emplace_back(ShardId("a"), keyPattern().globalMin(), BSON(shardKey() << 0));
    chunks.emplace_back(ShardId("b"), BSON(shardKey() << 0), BSON(shardKey() << 10));

    ASSERT_THROWS_CODE(validateReshardedChunks(chunks, operationContext(), keyPattern()),
                       DBException,
                       ErrorCodes::BadValue);
}

// Validate zones tests.

TEST_F(ReshardingUtilTest, SuccessfulValidateZoneCase) {
    const std::vector<ChunkRange> zoneRanges = {
        ChunkRange(keyPattern().globalMin(), BSON(shardKey() << 0)),
        ChunkRange(BSON(shardKey() << 0), BSON(shardKey() << 10)),
    };
    std::vector<mongo::ReshardingZoneType> zones;
    zones.push_back(makeZone(zoneRanges[0], zoneName("1")));
    zones.push_back(makeZone(zoneRanges[1], zoneName("2")));

    checkForOverlappingZones(zones);
}


TEST_F(ReshardingUtilTest, FailWhenOverlappingZones) {
    const std::vector<ChunkRange> overlapZoneRanges = {
        ChunkRange(BSON(shardKey() << 0), BSON(shardKey() << 10)),
        ChunkRange(BSON(shardKey() << 8), keyPattern().globalMax()),
    };

    std::vector<ReshardingZoneType> zones;
    zones.push_back(makeZone(overlapZoneRanges[0], zoneName("0")));
    zones.push_back(makeZone(overlapZoneRanges[1], zoneName("1")));

    ASSERT_THROWS_CODE(checkForOverlappingZones(zones), DBException, ErrorCodes::BadValue);
}

/**
 * Covers selectZonesForParticipantShardsAndChunks, the branch (provenance, requested zones,
 * forceRedistribution) -> zones used when calculating resharding participant shards and chunks.
 */
class ReshardingSelectZonesTest : public ConfigServerTestFixture {
protected:
    void setUp() override {
        ConfigServerTestFixture::setUp();
        ShardType shard;
        shard.setName("a");
        shard.setHost("a:1234");
        shard.setTags({kZoneName});
        setupShards({shard});
    }

    const std::string kZoneName = "zoneOnShardA";
    const NamespaceString kSourceNss = NamespaceString::createNamespaceString_forTest("test.foo");
    const ChunkRange kFullRange{BSON("x" << MINKEY), BSON("x" << MAXKEY)};
};

TEST_F(ReshardingSelectZonesTest, NoZonesAndNoForceRedistributionReturnsEmpty) {
    auto zones = resharding::selectZonesForParticipantShardsAndChunks(
        operationContext(),
        ReshardingProvenanceEnum::kReshardCollection,
        /*requestedZones=*/boost::none,
        /*forceRedistribution=*/false,
        kSourceNss);

    ASSERT_TRUE(zones.empty());
}

TEST_F(ReshardingSelectZonesTest, RequestedZonesAreReturnedAndValidated) {
    std::vector<ReshardingZoneType> requestedZones{
        ReshardingZoneType(kZoneName, kFullRange.getMin(), kFullRange.getMax())};

    auto zones = resharding::selectZonesForParticipantShardsAndChunks(
        operationContext(),
        ReshardingProvenanceEnum::kReshardCollection,
        requestedZones,
        /*forceRedistribution=*/false,
        kSourceNss);

    ASSERT_EQ(1u, zones.size());
    ASSERT_EQ(kZoneName, zones[0].getZone());
}

TEST_F(ReshardingSelectZonesTest, ThrowsWhenRequestedZoneDoesNotExist) {
    std::vector<ReshardingZoneType> requestedZones{
        ReshardingZoneType("noSuchZone", kFullRange.getMin(), kFullRange.getMax())};

    ASSERT_THROWS_CODE(resharding::selectZonesForParticipantShardsAndChunks(
                           operationContext(),
                           ReshardingProvenanceEnum::kReshardCollection,
                           requestedZones,
                           /*forceRedistribution=*/false,
                           kSourceNss),
                       DBException,
                       ErrorCodes::ZoneNotFound);
}

TEST_F(ReshardingSelectZonesTest, ForceRedistributionWithoutRequestedZonesUsesExistingZones) {
    TagsType existingTag(kSourceNss, kZoneName, kFullRange);
    DBDirectClient client(operationContext());
    client.insert(TagsType::ConfigNS, existingTag.toBSON());

    auto zones = resharding::selectZonesForParticipantShardsAndChunks(
        operationContext(),
        ReshardingProvenanceEnum::kReshardCollection,
        /*requestedZones=*/boost::none,
        /*forceRedistribution=*/true,
        kSourceNss);

    ASSERT_EQ(1u, zones.size());
    ASSERT_EQ(kZoneName, zones[0].getZone());
}

TEST_F(ReshardingSelectZonesTest, UnshardCollectionRejectsRequestedZones) {
    std::vector<ReshardingZoneType> requestedZones{
        ReshardingZoneType(kZoneName, kFullRange.getMin(), kFullRange.getMax())};

    ASSERT_THROWS_CODE(resharding::selectZonesForParticipantShardsAndChunks(
                           operationContext(),
                           ReshardingProvenanceEnum::kUnshardCollection,
                           requestedZones,
                           /*forceRedistribution=*/false,
                           kSourceNss),
                       DBException,
                       ErrorCodes::InvalidOptions);
}

TEST_F(ReshardingSelectZonesTest,
       UnshardCollectionIgnoresForceRedistributionAndReturnsEmptyEvenWithExistingZones) {
    // Regression guard: forceRedistribution must not cause existing collection zones to leak
    // into an unshardCollection operation, whose resulting collection cannot have zones.
    TagsType existingTag(kSourceNss, kZoneName, kFullRange);
    DBDirectClient client(operationContext());
    client.insert(TagsType::ConfigNS, existingTag.toBSON());

    auto zones = resharding::selectZonesForParticipantShardsAndChunks(
        operationContext(),
        ReshardingProvenanceEnum::kUnshardCollection,
        /*requestedZones=*/boost::none,
        /*forceRedistribution=*/true,
        kSourceNss);

    ASSERT_TRUE(zones.empty());
}

TEST(SimpleReshardingUtilTest, AssertDonorOplogIdSerialization) {
    // It's a correctness requirement that `ReshardingDonorOplogId.toBSON` serializes as
    // `{clusterTime: <value>, ts: <value>}`, paying particular attention to the ordering of the
    // fields. The serialization order is defined as the ordering of the fields in the idl file.
    //
    // This is because a document with the same shape as a BSON serialized `ReshardingDonorOplogId`
    // is tacked on as the `_id` to documents in an aggregation pipeline. The pipeline then performs
    // a $gt on the `_id` value with an input `ReshardingDonorOplogId`. If the field ordering were
    // different, the comparison would silently evaluate to the wrong result.
    ReshardingDonorOplogId oplogId(Timestamp::min(), Timestamp::min());
    BSONObj oplogIdObj = oplogId.toBSON();
    BSONObjIterator it(oplogIdObj);
    ASSERT_EQ("clusterTime"sv, it.next().fieldNameStringData()) << oplogIdObj;
    ASSERT_EQ("ts"sv, it.next().fieldNameStringData()) << oplogIdObj;
    ASSERT_FALSE(it.more());
}

TEST_F(ReshardingUtilTest, ValidateIndexSpecsMatch) {
    // 1. Source has index, Recipient has none.
    validateIndexes(BSON("name" << "test"), BSONObj(), (ErrorCodes::Error)9365601);

    // 2. Collation subField difference.
    auto sourceSpec = BSON("key" << BSON("field" << 1) << "name"
                                 << "indexName"
                                 << "v" << 3 << "collation"
                                 << BSON("locale" << "en"
                                                  << "strength" << 2));

    auto recipientSpec = BSON("key" << BSON("field" << 1) << "name"
                                    << "indexName"
                                    << "v" << 3 << "collation"
                                    << BSON("locale" << "en"
                                                     << "strength" << 3));
    validateIndexes(sourceSpec, recipientSpec, (ErrorCodes::Error)9365602);

    // 3. Collation simple vs non-simple.
    sourceSpec = BSON("key" << BSON("field" << 1) << "name"
                            << "indexName"
                            << "v" << 3);

    recipientSpec = BSON("key" << BSON("field" << 1) << "name"
                               << "indexName"
                               << "v" << 3 << "collation"
                               << BSON("locale" << "en"
                                                << "strength" << 2));
    validateIndexes(sourceSpec, recipientSpec, (ErrorCodes::Error)9365602);

    // 4. Different field ordering.
    sourceSpec = BSON("key" << BSON("field" << 1) << "name"
                            << "indexName"
                            << "v" << 3);
    recipientSpec = BSON("key" << BSON("field" << 1) << "v" << 3 << "name"
                               << "indexName");
    validateIndexes(sourceSpec, recipientSpec, ErrorCodes::OK);

    // 5. Equal Indexes.
    std::vector<BSONObj> sourceSpecs{BSON("key" << BSON("field_2" << 1) << "name"
                                                << "indexName_2"
                                                << "v" << 3),
                                     BSON("key" << BSON("field" << 1) << "name"
                                                << "indexName"
                                                << "v" << 3 << "collation"
                                                << BSON("locale" << "en"
                                                                 << "strength" << 2))};
    std::vector<BSONObj> recipientSpecs{BSON("key" << BSON("field_2" << 1) << "name"
                                                   << "indexName_2"
                                                   << "v" << 3),
                                        BSON("key" << BSON("field" << 1) << "name"
                                                   << "indexName"
                                                   << "v" << 3 << "collation"
                                                   << BSON("locale" << "en"
                                                                    << "strength" << 2))};

    validateIndexes(sourceSpecs, recipientSpecs, ErrorCodes::OK);

    // 6. Extra recipient index (e.g. synthesized shard key) passes the content check since all
    // source specs are still present in the recipient.
    std::vector<BSONObj> sourceSpecs2{BSON("key" << BSON("field2" << 1) << "name"
                                                 << "indexName_2"
                                                 << "v" << 3)};
    std::vector<BSONObj> recipientSpecs2{BSON("key" << BSON("field" << 1) << "name"
                                                    << "indexName"
                                                    << "v" << 3 << "collation"
                                                    << BSON("locale" << "en"
                                                                     << "strength" << 2)),
                                         BSON("key" << BSON("field2" << 1) << "name"
                                                    << "indexName_2"
                                                    << "v" << 3)};

    validateIndexes(sourceSpecs2, recipientSpecs2, ErrorCodes::OK);
}

TEST_F(ReshardingUtilTest, SetNumSamplesPerChunkThroughConfigsvrReshardCollectionRequest) {
    unittest::ServerParameterGuard featureFlagController("featureFlagReshardingNumSamplesPerChunk",
                                                         true);

    int numInitialChunks = 1;
    int numSamplesPerChunk = 10;

    const CollectionType collEntry(nss(),
                                   OID::gen(),
                                   Timestamp(static_cast<unsigned int>(std::time(nullptr)), 1),
                                   Date_t::now(),
                                   UUID::gen(),
                                   keyPattern());

    ConfigsvrReshardCollection configsvrReshardCollection(nss(), BSON(shardKey() << 1));
    configsvrReshardCollection.setDbName(nss().dbName());
    configsvrReshardCollection.setUnique(true);
    const auto collationObj = BSON("locale" << "en_US");
    configsvrReshardCollection.setCollation(collationObj);
    configsvrReshardCollection.setNumInitialChunks(numInitialChunks);

    boost::optional<ReshardingProvenanceEnum> provenance(
        ReshardingProvenanceEnum::kReshardCollection);
    configsvrReshardCollection.setProvenance(provenance);
    configsvrReshardCollection.setNumSamplesPerChunk(numSamplesPerChunk);


    ReshardingCoordinatorDocument coordinatorDoc = createReshardingCoordinatorDoc(
        operationContext(), configsvrReshardCollection, collEntry, primaryShardId(), nss(), true);
    auto numSamplesPerChunkOptional = coordinatorDoc.getNumSamplesPerChunk();
    ASSERT_TRUE(numSamplesPerChunkOptional.has_value());
    ASSERT_EQ(*numSamplesPerChunkOptional, numSamplesPerChunk);
}

TEST_F(ReshardingUtilTest, ValidatePerformVerification) {
    VersionContext::ScopedSetDecoration scopedVersionContext(
        operationContext(),
        VersionContext{serverGlobalParams.featureCompatibility.acquireFCVSnapshot()});
    const auto fom = ForwardableOperationMetadata{operationContext()};

    // false is always a no-op.
    {
        unittest::ServerParameterGuard featureFlagController("featureFlagReshardingVerification",
                                                             false);
        unittest::ServerParameterGuard serverParamController("reshardingDocumentVerification",
                                                             false);
        ASSERT_DOES_NOT_THROW(validatePerformVerification(fom, false));
    }

    // true is valid only when both gates are on.
    {
        unittest::ServerParameterGuard featureFlagController("featureFlagReshardingVerification",
                                                             true);
        unittest::ServerParameterGuard serverParamController("reshardingDocumentVerification",
                                                             true);
        ASSERT_DOES_NOT_THROW(validatePerformVerification(fom, true));
    }
    {
        unittest::ServerParameterGuard featureFlagController("featureFlagReshardingVerification",
                                                             false);
        unittest::ServerParameterGuard serverParamController("reshardingDocumentVerification",
                                                             true);
        ASSERT_THROWS_CODE(
            validatePerformVerification(fom, true), DBException, ErrorCodes::InvalidOptions);
    }
    {
        unittest::ServerParameterGuard featureFlagController("featureFlagReshardingVerification",
                                                             true);
        unittest::ServerParameterGuard serverParamController("reshardingDocumentVerification",
                                                             false);
        ASSERT_THROWS_CODE(
            validatePerformVerification(fom, true), DBException, ErrorCodes::InvalidOptions);
    }
}

TEST_F(ReshardingUtilTest, IsTransitionValidationEnabled) {
    VersionContext::ScopedSetDecoration scopedVersionContext(
        operationContext(),
        VersionContext{serverGlobalParams.featureCompatibility.acquireFCVSnapshot()});
    const auto fom = ForwardableOperationMetadata{operationContext()};

    const auto isEnabledWith = [&](bool featureFlag, bool serverParameter) {
        unittest::ServerParameterGuard featureFlagController(
            "featureFlagReshardingPrePostConditionsValidations", featureFlag);
        unittest::ServerParameterGuard serverParamController(
            "reshardingPerformPrePostConditionValidations", serverParameter);
        return isTransitionValidationEnabled(fom);
    };

    ASSERT_TRUE(isEnabledWith(true, true));
    ASSERT_FALSE(isEnabledWith(true, false));
    ASSERT_FALSE(isEnabledWith(false, true));
    ASSERT_FALSE(isEnabledWith(false, false));
}

TEST_F(ReshardingUtilTest, IsTransitionValidationDisabledWithoutPinnedVersionContext) {
    unittest::ServerParameterGuard featureFlagController(
        "featureFlagReshardingPrePostConditionsValidations", true);
    unittest::ServerParameterGuard serverParamController(
        "reshardingPerformPrePostConditionValidations", true);

    ASSERT_FALSE(isTransitionValidationEnabled(boost::none));
    ASSERT_FALSE(isTransitionValidationEnabled(ForwardableOperationMetadata{operationContext()}));
}

class ReshardingUtilTunablesTest : public ReshardingUtilTest {
protected:
    struct RequestTunableInputs {
        boost::optional<ReshardingTunables> options;
        boost::optional<std::int64_t> legacyOplogBatchTaskCount;
        boost::optional<bool> legacyPerformVerification;
        OptionalBool demoMode;
    };

    ConfigsvrReshardCollection makeRequest(const RequestTunableInputs& inputs = {}) {
        ConfigsvrReshardCollection request(nss(), BSON(shardKey() << 1));
        request.setDbName(nss().dbName());
        request.setProvenance(ReshardingProvenanceEnum::kReshardCollection);
        request.setOptions(inputs.options);
        request.setRecipientOplogBatchTaskCount(inputs.legacyOplogBatchTaskCount);
        request.setPerformVerification(inputs.legacyPerformVerification);
        request.setDemoMode(inputs.demoMode);
        return request;
    }

    ReshardingCoordinatorDocument makeCoordinatorDoc(
        const boost::optional<ReshardingTunables>& options,
        boost::optional<std::int64_t> legacyOplogBatchTaskCount = boost::none) {
        const CollectionType collEntry(nss(),
                                       OID::gen(),
                                       Timestamp(static_cast<unsigned int>(std::time(nullptr)), 1),
                                       Date_t::now(),
                                       UUID::gen(),
                                       keyPattern());

        return createReshardingCoordinatorDoc(
            operationContext(),
            makeRequest(
                {.options = options, .legacyOplogBatchTaskCount = legacyOplogBatchTaskCount}),
            collEntry,
            primaryShardId(),
            nss(),
            true);
    }
};

TEST_F(ReshardingUtilTunablesTest, CoordinatorDocHasEveryTunableResolvedWhenEnabled) {
    unittest::ServerParameterGuard flag("featureFlagConcurrentResharding", true);
    unittest::ServerParameterGuard timeout("reshardingCriticalSectionTimeoutMillis", 1234);
    unittest::ServerParameterGuard batchSize("reshardingCollectionClonerBatchSizeCount", 42);

    // A couple of the values are specified by the user.
    ReshardingTunables options;
    options.setCollectionClonerBatchSizeCount(7);
    options.setCoordinatorQuiescePeriodMillis(9);

    auto doc = makeCoordinatorDoc(options);
    ASSERT_TRUE(doc.getTunables());
    const auto& tunables = *doc.getTunables();

    // Specified values win.
    ASSERT_EQ(tunables.getCollectionClonerBatchSizeCount(), 7);
    ASSERT_EQ(tunables.getCoordinatorQuiescePeriodMillis(), 9);
    // Unspecified values come from the server parameters.
    ASSERT_EQ(tunables.getCriticalSectionTimeoutMillis(), 1234);

    // Nothing is left unset.
    ReshardingTunables unset;
    resharding::fillDefaults(unset);
    ASSERT_EQ(tunables.toBSON().nFields(), unset.toBSON().nFields());
}

TEST_F(ReshardingUtilTunablesTest, CoordinatorDocResolvesTunablesWhenNoOptionsWereGiven) {
    unittest::ServerParameterGuard flag("featureFlagConcurrentResharding", true);
    unittest::ServerParameterGuard timeout("reshardingCriticalSectionTimeoutMillis", 1234);

    auto doc = makeCoordinatorDoc(boost::none);
    ASSERT_TRUE(doc.getTunables());
    ASSERT_EQ(doc.getTunables()->getCriticalSectionTimeoutMillis(), 1234);
}

TEST_F(ReshardingUtilTunablesTest,
       CoordinatorDocCarriesLegacyOplogBatchTaskCountIntoTunablesWhenOtherOptionsGiven) {
    unittest::ServerParameterGuard flag("featureFlagConcurrentResharding", true);
    unittest::ServerParameterGuard taskCount("reshardingOplogBatchTaskCount", 2);

    // The oplog batch task count is only given via the legacy top-level field; 'options' carries
    // an unrelated tunable.
    ReshardingTunables options;
    options.setCoordinatorQuiescePeriodMillis(9);

    auto doc = makeCoordinatorDoc(options, 5);
    ASSERT_TRUE(doc.getTunables());
    ASSERT_EQ(doc.getTunables()->getCoordinatorQuiescePeriodMillis(), 9);
    ASSERT_EQ(doc.getTunables()->getOplogBatchTaskCount(), 5);
}

TEST_F(ReshardingUtilTunablesTest, CoordinatorDocHasNoTunablesWhenDisabled) {
    unittest::ServerParameterGuard flag("featureFlagConcurrentResharding", false);

    ASSERT_FALSE(makeCoordinatorDoc(boost::none).getTunables());
}

TEST_F(ReshardingUtilTunablesTest, ResolveReshardingTunables) {
    VersionContext::ScopedSetDecoration scopedVersionContext(
        operationContext(),
        VersionContext{serverGlobalParams.featureCompatibility.acquireFCVSnapshot()});
    const auto fom = ForwardableOperationMetadata{operationContext()};

    ReshardingTunables tunables;
    tunables.setCollectionClonerBatchSizeCount(10);

    // Not specifying options is always valid.
    for (bool flagEnabled : {false, true}) {
        unittest::ServerParameterGuard flag("featureFlagConcurrentResharding", flagEnabled);
        ASSERT_DOES_NOT_THROW(resolveReshardingTunables(fom, makeRequest()));
    }

    // Specifying options requires featureFlagConcurrentResharding.
    {
        unittest::ServerParameterGuard flag("featureFlagConcurrentResharding", true);
        ASSERT_DOES_NOT_THROW(resolveReshardingTunables(fom, makeRequest({.options = tunables})));
    }
    {
        unittest::ServerParameterGuard flag("featureFlagConcurrentResharding", false);
        ASSERT_THROWS_CODE(resolveReshardingTunables(fom, makeRequest({.options = tunables})),
                           DBException,
                           ErrorCodes::InvalidOptions);
    }
}

TEST_F(ReshardingUtilTunablesTest, ResolveReshardingTunablesRejectsConflictingOplogBatchTaskCount) {
    unittest::ServerParameterGuard flag("featureFlagConcurrentResharding", true);
    VersionContext::ScopedSetDecoration scopedVersionContext(
        operationContext(),
        VersionContext{serverGlobalParams.featureCompatibility.acquireFCVSnapshot()});
    const auto fom = ForwardableOperationMetadata{operationContext()};

    ReshardingTunables tunables;
    tunables.setOplogBatchTaskCount(4);

    // The legacy top-level field and the new option may both be given if they agree.
    ASSERT_DOES_NOT_THROW(resolveReshardingTunables(
        fom, makeRequest({.options = tunables, .legacyOplogBatchTaskCount = 4})));
    ASSERT_DOES_NOT_THROW(resolveReshardingTunables(fom, makeRequest({.options = tunables})));

    ASSERT_THROWS_CODE(resolveReshardingTunables(
                           fom, makeRequest({.options = tunables, .legacyOplogBatchTaskCount = 8})),
                       DBException,
                       ErrorCodes::InvalidOptions);

    // The legacy field on its own becomes the oplog batch task count.
    auto resolved = resolveReshardingTunables(fom, makeRequest({.legacyOplogBatchTaskCount = 8}));
    ASSERT_TRUE(resolved);
    ASSERT_EQ(resolved->getOplogBatchTaskCount(), 8);
}

TEST_F(ReshardingUtilTunablesTest,
       ResolveReshardingTunablesRejectsOutOfRangeLegacyOplogBatchTaskCount) {
    unittest::ServerParameterGuard flag("featureFlagConcurrentResharding", true);
    VersionContext::ScopedSetDecoration scopedVersionContext(
        operationContext(),
        VersionContext{serverGlobalParams.featureCompatibility.acquireFCVSnapshot()});
    const auto fom = ForwardableOperationMetadata{operationContext()};

    const std::int64_t beyondIntRangeThatWrapsToValidInt = (std::int64_t{1} << 32) + 8;
    for (std::int64_t invalid : {std::int64_t{0},
                                 std::int64_t{-1},
                                 std::int64_t{257},
                                 beyondIntRangeThatWrapsToValidInt}) {
        ASSERT_THROWS(
            resolveReshardingTunables(fom, makeRequest({.legacyOplogBatchTaskCount = invalid})),
            DBException)
            << invalid;
    }
}

TEST_F(ReshardingUtilTunablesTest, ResolveReshardingTunablesRejectsConflictingPerformVerification) {
    unittest::ServerParameterGuard flag("featureFlagConcurrentResharding", true);
    VersionContext::ScopedSetDecoration scopedVersionContext(
        operationContext(),
        VersionContext{serverGlobalParams.featureCompatibility.acquireFCVSnapshot()});
    const auto fom = ForwardableOperationMetadata{operationContext()};

    ReshardingTunables tunables;
    tunables.setDocumentVerification(true);

    // The legacy top-level field and the new option may both be given if they agree.
    ASSERT_DOES_NOT_THROW(resolveReshardingTunables(
        fom, makeRequest({.options = tunables, .legacyPerformVerification = true})));

    ASSERT_THROWS_CODE(
        resolveReshardingTunables(
            fom, makeRequest({.options = tunables, .legacyPerformVerification = false})),
        DBException,
        ErrorCodes::InvalidOptions);
}

TEST_F(ReshardingUtilTunablesTest,
       ResolveReshardingTunablesLegacyPerformVerificationOverridesDefault) {
    unittest::ServerParameterGuard flag("featureFlagConcurrentResharding", true);
    VersionContext::ScopedSetDecoration scopedVersionContext(
        operationContext(),
        VersionContext{serverGlobalParams.featureCompatibility.acquireFCVSnapshot()});
    const auto fom = ForwardableOperationMetadata{operationContext()};

    for (bool serverParameterValue : {false, true}) {
        unittest::ServerParameterGuard serverParameter("reshardingDocumentVerification",
                                                       serverParameterValue);

        ASSERT_EQ(resolveReshardingTunables(fom, makeRequest())->getDocumentVerification(),
                  serverParameterValue);

        for (bool legacyValue : {false, true}) {
            auto resolved = resolveReshardingTunables(
                fom, makeRequest({.legacyPerformVerification = legacyValue}));
            ASSERT_EQ(resolved->getDocumentVerification(), legacyValue)
                << "serverParameterValue=" << serverParameterValue;
        }
    }
}

TEST_F(ReshardingUtilTunablesTest, ResolveReshardingTunablesDemoModeSetsDurationsToZero) {
    unittest::ServerParameterGuard flag("featureFlagConcurrentResharding", true);
    unittest::ServerParameterGuard minDuration("reshardingMinimumOperationDurationMillis", 100);
    unittest::ServerParameterGuard delay("reshardingDelayBeforeRemainingOperationTimeQueryMillis",
                                         200);
    VersionContext::ScopedSetDecoration scopedVersionContext(
        operationContext(),
        VersionContext{serverGlobalParams.featureCompatibility.acquireFCVSnapshot()});
    const auto fom = ForwardableOperationMetadata{operationContext()};

    auto withoutDemoMode = resolveReshardingTunables(fom, makeRequest());
    ASSERT_EQ(withoutDemoMode->getMinimumOperationDurationMillis(), 100);
    ASSERT_EQ(withoutDemoMode->getDelayBeforeRemainingOperationTimeQueryMillis(), 200);

    auto withDemoMode =
        resolveReshardingTunables(fom, makeRequest({.demoMode = OptionalBool{true}}));
    ASSERT_EQ(withDemoMode->getMinimumOperationDurationMillis(), 0);
    ASSERT_EQ(withDemoMode->getDelayBeforeRemainingOperationTimeQueryMillis(), 0);

    auto demoModeFalse =
        resolveReshardingTunables(fom, makeRequest({.demoMode = OptionalBool{false}}));
    ASSERT_EQ(demoModeFalse->getMinimumOperationDurationMillis(), 100);
}

TEST_F(ReshardingUtilTunablesTest, ResolveReshardingTunablesDemoModeAllowsExplicitZero) {
    unittest::ServerParameterGuard flag("featureFlagConcurrentResharding", true);
    VersionContext::ScopedSetDecoration scopedVersionContext(
        operationContext(),
        VersionContext{serverGlobalParams.featureCompatibility.acquireFCVSnapshot()});
    const auto fom = ForwardableOperationMetadata{operationContext()};

    ReshardingTunables options;
    options.setMinimumOperationDurationMillis(0);
    options.setDelayBeforeRemainingOperationTimeQueryMillis(0);

    auto resolved = resolveReshardingTunables(
        fom, makeRequest({.options = options, .demoMode = OptionalBool{true}}));
    ASSERT_EQ(resolved->getMinimumOperationDurationMillis(), 0);
    ASSERT_EQ(resolved->getDelayBeforeRemainingOperationTimeQueryMillis(), 0);
}

TEST_F(ReshardingUtilTunablesTest, ResolveReshardingTunablesDemoModeRejectsNonZeroDurations) {
    unittest::ServerParameterGuard flag("featureFlagConcurrentResharding", true);
    VersionContext::ScopedSetDecoration scopedVersionContext(
        operationContext(),
        VersionContext{serverGlobalParams.featureCompatibility.acquireFCVSnapshot()});
    const auto fom = ForwardableOperationMetadata{operationContext()};

    ReshardingTunables minDurationOptions;
    minDurationOptions.setMinimumOperationDurationMillis(5);
    ASSERT_THROWS_CODE(
        resolveReshardingTunables(
            fom, makeRequest({.options = minDurationOptions, .demoMode = OptionalBool{true}})),
        DBException,
        ErrorCodes::InvalidOptions);

    ReshardingTunables delayOptions;
    delayOptions.setDelayBeforeRemainingOperationTimeQueryMillis(5);
    ASSERT_THROWS_CODE(
        resolveReshardingTunables(
            fom, makeRequest({.options = delayOptions, .demoMode = OptionalBool{true}})),
        DBException,
        ErrorCodes::InvalidOptions);

    // The same values are fine when demoMode is not requested.
    ASSERT_DOES_NOT_THROW(resolveReshardingTunables(
        fom, makeRequest({.options = minDurationOptions, .demoMode = OptionalBool{false}})));
}

class ReshardingUtilPerformVerificationTest : public ReshardingUtilTest {
protected:
    CollectionType setupTestCollection() {
        ChunkVersion version{{OID::gen(), Timestamp(1, 0)}, {1, 0}};
        ChunkType chunk;
        chunk.setCollectionUUID(UUID::gen());
        chunk.setShard(ShardId("a"));
        chunk.setVersion(version);
        chunk.setRange({BSON("x" << MINKEY), BSON("x" << MAXKEY)});
        chunk.setOnCurrentShardSince(Timestamp(1, 0));
        chunk.setHistory({ChunkHistory(Timestamp(1, 0), ShardId("a"))});

        return setupCollection(nss(), keyPattern(), {chunk});
    }

    ConfigsvrReshardCollection makeReshardCollectionRequest(
        boost::optional<bool> performVerification = boost::none) {
        ConfigsvrReshardCollection req(nss(), BSON(shardKey() << 1));
        req.setDbName(nss().dbName());
        if (performVerification.has_value()) {
            req.setPerformVerification(*performVerification);
        }
        return req;
    }

    CollSizeEstimator makeEstimator(boost::optional<long long> size) {
        return [size](OperationContext*, const NamespaceString&) {
            return size;
        };
    }
};

TEST_F(ReshardingUtilPerformVerificationTest, VerificationFalseWhenExplicitlyDisabled) {
    auto collEntry = setupTestCollection();
    for (bool ffOn : {true, false}) {
        for (bool spOn : {true, false}) {
            unittest::ServerParameterGuard ff("featureFlagReshardingVerification", ffOn);
            unittest::ServerParameterGuard sp("reshardingDocumentVerification", spOn);
            auto req = makeReshardCollectionRequest(false);

            auto doc = createReshardingCoordinatorDoc(
                operationContext(), req, collEntry, primaryShardId(), nss(), true);
            ASSERT_TRUE(doc.getPerformVerification().has_value());
            ASSERT_FALSE(doc.getPerformVerification());
        }
    }
}

TEST_F(ReshardingUtilPerformVerificationTest, VerificationUnsetWhenFeatureFlagDisabled) {
    unittest::ServerParameterGuard ff("featureFlagReshardingVerification", false);
    auto collEntry = setupTestCollection();
    auto req = makeReshardCollectionRequest();

    auto doc = createReshardingCoordinatorDoc(
        operationContext(), req, collEntry, primaryShardId(), nss(), true);
    ASSERT_FALSE(doc.getPerformVerification().has_value());
}

TEST_F(ReshardingUtilPerformVerificationTest, VerificationUnsetWhenServerParamDisabled) {
    unittest::ServerParameterGuard sp("reshardingDocumentVerification", false);
    auto collEntry = setupTestCollection();
    auto req = makeReshardCollectionRequest();

    auto doc = createReshardingCoordinatorDoc(
        operationContext(), req, collEntry, primaryShardId(), nss(), true);
    ASSERT_FALSE(doc.getPerformVerification().has_value());
}

TEST_F(ReshardingUtilPerformVerificationTest, VerificationDefaultsToTrueWhenGatesEnabled) {
    unittest::ServerParameterGuard ff("featureFlagReshardingVerification", true);
    unittest::ServerParameterGuard sp("reshardingDocumentVerification", true);

    auto collEntry = setupTestCollection();
    auto req = makeReshardCollectionRequest();

    auto doc = createReshardingCoordinatorDoc(
        operationContext(), req, collEntry, primaryShardId(), nss(), true, makeEstimator(1000LL));
    ASSERT_TRUE(doc.getPerformVerification());
}

TEST_F(ReshardingUtilPerformVerificationTest, VerificationStaysEnabledWhenSizeBelowThreshold) {
    unittest::ServerParameterGuard thresholdController(
        "reshardingDocumentValidationMaxCollectionSizeBytes", 2000LL);

    auto collEntry = setupTestCollection();
    auto req = makeReshardCollectionRequest(true);

    auto doc = createReshardingCoordinatorDoc(
        operationContext(), req, collEntry, primaryShardId(), nss(), true, makeEstimator(1000LL));
    ASSERT_TRUE(doc.getPerformVerification());
}

TEST_F(ReshardingUtilPerformVerificationTest, VerificationDisabledWhenSizeExceedsThreshold) {
    unittest::ServerParameterGuard thresholdController(
        "reshardingDocumentValidationMaxCollectionSizeBytes", 500LL);

    auto collEntry = setupTestCollection();
    auto req = makeReshardCollectionRequest(true);

    auto doc = createReshardingCoordinatorDoc(
        operationContext(), req, collEntry, primaryShardId(), nss(), true, makeEstimator(1000LL));
    ASSERT_TRUE(doc.getPerformVerification().has_value());
    ASSERT_FALSE(doc.getPerformVerification());
}

TEST_F(ReshardingUtilPerformVerificationTest, ThresholdNotCheckedWhenVerificationDisabled) {
    unittest::ServerParameterGuard thresholdController(
        "reshardingDocumentValidationMaxCollectionSizeBytes", 0LL);

    auto collEntry = setupTestCollection();
    auto req = makeReshardCollectionRequest(false);

    auto doc = createReshardingCoordinatorDoc(
        operationContext(), req, collEntry, primaryShardId(), nss(), true);
    ASSERT_TRUE(doc.getPerformVerification().has_value());
    ASSERT_FALSE(doc.getPerformVerification());
}

TEST_F(ReshardingUtilPerformVerificationTest, VerificationDisabledWhenCollStatsFails) {
    unittest::ServerParameterGuard thresholdController(
        "reshardingDocumentValidationMaxCollectionSizeBytes", 0LL);

    auto collEntry = setupTestCollection();
    auto req = makeReshardCollectionRequest(true);

    // boost::none simulates a failed/unavailable collStats — verification should be skipped.
    auto doc = createReshardingCoordinatorDoc(operationContext(),
                                              req,
                                              collEntry,
                                              primaryShardId(),
                                              nss(),
                                              true,
                                              makeEstimator(boost::none));
    ASSERT_TRUE(doc.getPerformVerification().has_value());
    ASSERT_FALSE(doc.getPerformVerification());
}

TEST_F(ReshardingUtilTest, CreateCoordinatorDocStoresForwardableOpMetadata) {
    const CollectionType collEntry(nss(),
                                   OID::gen(),
                                   Timestamp(static_cast<unsigned int>(std::time(nullptr)), 1),
                                   Date_t::now(),
                                   UUID::gen(),
                                   keyPattern());

    ConfigsvrReshardCollection configsvrReshardCollection(nss(), BSON(shardKey() << 1));
    configsvrReshardCollection.setDbName(nss().dbName());

    // The test opCtx has no inherited OFCV, so createReshardingCoordinatorDoc falls back to
    // snapshotting the global FCV.
    ASSERT_FALSE(VersionContext::getDecoration(operationContext()).hasOperationFCV());

    ReshardingCoordinatorDocument coordinatorDoc = createReshardingCoordinatorDoc(
        operationContext(), configsvrReshardCollection, collEntry, primaryShardId(), nss(), true);

    ASSERT_TRUE(coordinatorDoc.getForwardableOpMetadata().has_value());
    ASSERT_TRUE(coordinatorDoc.getForwardableOpMetadata()->getVersionContext().has_value());
    ASSERT_TRUE(coordinatorDoc.getForwardableOpMetadata()->getVersionContext()->hasOperationFCV());
}

TEST_F(ReshardingUtilTest, CreateCoordinatorDocStoresStartingFCV) {
    // (Generic FCV reference): used for testing, should exist across LTS binary versions.
    using GenericFCV = multiversion::GenericFCV;

    auto originalFCV = serverGlobalParams.featureCompatibility.acquireFCVSnapshot().getVersion();
    ScopeGuard restoreFCV([&] { serverGlobalParams.mutableFCV.setVersion(originalFCV); });

    const CollectionType collEntry(nss(),
                                   OID::gen(),
                                   Timestamp(static_cast<unsigned int>(std::time(nullptr)), 1),
                                   Date_t::now(),
                                   UUID::gen(),
                                   keyPattern());

    ConfigsvrReshardCollection configsvrReshardCollection(nss(), BSON(shardKey() << 1));
    configsvrReshardCollection.setDbName(nss().dbName());

    // (Generic FCV reference): for testing.
    for (auto fcv : {GenericFCV::kLatest, GenericFCV::kLastLTS, GenericFCV::kLastContinuous}) {
        serverGlobalParams.mutableFCV.setVersion(fcv);

        ReshardingCoordinatorDocument coordinatorDoc =
            createReshardingCoordinatorDoc(operationContext(),
                                           configsvrReshardCollection,
                                           collEntry,
                                           primaryShardId(),
                                           nss(),
                                           true);

        auto startingFCV = coordinatorDoc.getCommonReshardingMetadata().getStartingFCV();
        ASSERT_TRUE(startingFCV.has_value());
        ASSERT_EQ(*startingFCV, fcv);
        // The snapshotted FCV must be the one isFCVTheSame() later compares against.
        ASSERT_TRUE(isFCVTheSame(coordinatorDoc.getCommonReshardingMetadata(), fcv));
    }
}

TEST_F(ReshardingUtilTest, GetMajorityReplicationLag_Basic) {
    auto replCoord = repl::ReplicationCoordinator::get(operationContext());

    auto expectedReplicationLag = Milliseconds(1500);
    auto lastCommittedOpTimeAndWallTime =
        repl::OpTimeAndWallTime{repl::OpTime(Timestamp(100, 1), 1), Date_t::now()};
    auto lastAppliedOpTimeAndWallTime =
        repl::OpTimeAndWallTime{repl::OpTime(Timestamp(120, 1), 2),
                                lastCommittedOpTimeAndWallTime.wallTime + expectedReplicationLag};
    replCoord->setMyLastAppliedOpTimeAndWallTimeForward(lastAppliedOpTimeAndWallTime);
    replCoord->advanceCommitPoint(lastCommittedOpTimeAndWallTime, /*fromSyncSource=*/false);

    auto actualReplicationLag = getMajorityReplicationLag(operationContext());
    ASSERT_EQ(actualReplicationLag, expectedReplicationLag);
}

TEST_F(ReshardingUtilTest, GetMajorityReplicationLag_LastAppliedEqualToLastCommitted) {
    auto replCoord = repl::ReplicationCoordinator::get(operationContext());

    auto lastCommittedOpTimeAndWallTime =
        repl::OpTimeAndWallTime{repl::OpTime(Timestamp(100, 1), 1), Date_t::now()};
    auto lastAppliedOpTimeAndWallTime = lastCommittedOpTimeAndWallTime;
    replCoord->setMyLastAppliedOpTimeAndWallTimeForward(lastAppliedOpTimeAndWallTime);
    replCoord->advanceCommitPoint(lastCommittedOpTimeAndWallTime, /*fromSyncSource=*/false);

    auto actualReplicationLag = getMajorityReplicationLag(operationContext());
    ASSERT_EQ(actualReplicationLag, Milliseconds(0));
}

TEST_F(ReshardingUtilTest, ReshardingCoordinatorDocContainsTelemetryContextFromOpCtx) {
    otel::traces::OtelTracesCapturer capturer;
    if (!capturer.canReadSpans())
        GTEST_SKIP() << "OTel not configured";

    auto span = otel::traces::Span::start(operationContext(), otel::traces::span_names::kTest1);

    const CollectionType collEntry(nss(),
                                   OID::gen(),
                                   Timestamp(static_cast<unsigned int>(std::time(nullptr)), 1),
                                   Date_t::now(),
                                   UUID::gen(),
                                   keyPattern());

    ConfigsvrReshardCollection configsvrReshardCollection(nss(), BSON(shardKey() << 1));
    configsvrReshardCollection.setDbName(nss().dbName());

    auto& telemetryCtx =
        otel::TelemetryContextHolder::getDecoration(operationContext()).getTelemetryContext();

    ReshardingCoordinatorDocument coordinatorDoc = createReshardingCoordinatorDoc(
        operationContext(), configsvrReshardCollection, collEntry, primaryShardId(), nss(), true);
    ASSERT_TRUE(coordinatorDoc.getTelemetryContext().has_value());
    ASSERT_BSONOBJ_EQ(coordinatorDoc.getTelemetryContext().value(),
                      otel::traces::TelemetryContextSerializer::toBSON(telemetryCtx));
}

TEST_F(ReshardingUtilTest,
       ReshardingCoordinatorDocDoesNotContainTelemetryContextWhenNoTraceActive) {
    if (!otel::traces::OtelTracesCapturer::canReadSpans())
        GTEST_SKIP() << "OTel not configured";

    const CollectionType collEntry(nss(),
                                   OID::gen(),
                                   Timestamp(static_cast<unsigned int>(std::time(nullptr)), 1),
                                   Date_t::now(),
                                   UUID::gen(),
                                   keyPattern());

    ConfigsvrReshardCollection configsvrReshardCollection(nss(), BSON(shardKey() << 1));
    configsvrReshardCollection.setDbName(nss().dbName());

    ReshardingCoordinatorDocument coordinatorDoc = createReshardingCoordinatorDoc(
        operationContext(), configsvrReshardCollection, collEntry, primaryShardId(), nss(), true);
    ASSERT_FALSE(coordinatorDoc.getTelemetryContext().has_value());
}

TEST_F(ReshardingUtilTest, GetMajorityReplicationLag_LastAppliedLessThanLastCommitted) {
    auto replCoord = repl::ReplicationCoordinator::get(operationContext());

    auto lastCommittedOpTimeAndWallTime =
        repl::OpTimeAndWallTime{repl::OpTime(Timestamp(100, 1), 1), Date_t::now()};
    auto lastAppliedOpTimeAndWallTime =
        repl::OpTimeAndWallTime{repl::OpTime(Timestamp(80, 1), 1),
                                lastCommittedOpTimeAndWallTime.wallTime - Milliseconds(5)};
    replCoord->setMyLastAppliedOpTimeAndWallTimeForward(lastAppliedOpTimeAndWallTime);
    replCoord->advanceCommitPoint(lastCommittedOpTimeAndWallTime, /*fromSyncSource=*/false);

    auto actualReplicationLag = getMajorityReplicationLag(operationContext());
    ASSERT_EQ(actualReplicationLag, Milliseconds(0));
}

TEST_F(ReshardingUtilTest, SetDemoModeThroughConfigsvrReshardCollectionRequest) {
    const CollectionType collEntry(nss(),
                                   OID::gen(),
                                   Timestamp(static_cast<unsigned int>(std::time(nullptr)), 1),
                                   Date_t::now(),
                                   UUID::gen(),
                                   keyPattern());

    ConfigsvrReshardCollection configsvrReshardCollection(nss(), BSON(shardKey() << 1));
    configsvrReshardCollection.setDbName(nss().dbName());
    configsvrReshardCollection.setUnique(true);
    const auto collationObj = BSON("locale" << "en_US");
    configsvrReshardCollection.setCollation(collationObj);
    configsvrReshardCollection.setDemoMode(true);

    boost::optional<ReshardingProvenanceEnum> provenance(
        ReshardingProvenanceEnum::kReshardCollection);
    configsvrReshardCollection.setProvenance(provenance);

    ReshardingCoordinatorDocument coordinatorDoc = createReshardingCoordinatorDoc(
        operationContext(), configsvrReshardCollection, collEntry, primaryShardId(), nss(), true);
    auto demoModeOpt = coordinatorDoc.getDemoMode();
    ASSERT_TRUE(demoModeOpt.has_value() && demoModeOpt);

    // When demoMode is set to true, reshardingMinimumOperationDurationMillis value is overridden
    // to 0 for the reshardCollection operation.
    auto recipientFields = constructRecipientFields(coordinatorDoc);
    ASSERT_EQ(recipientFields.getMinimumOperationDurationMillis(), 0);
}

TEST_F(ReshardingUtilTest, EmptyDemoModeReshardCollectionRequest) {
    const CollectionType collEntry(nss(),
                                   OID::gen(),
                                   Timestamp(static_cast<unsigned int>(std::time(nullptr)), 1),
                                   Date_t::now(),
                                   UUID::gen(),
                                   keyPattern());

    ConfigsvrReshardCollection configsvrReshardCollection(nss(), BSON(shardKey() << 1));
    configsvrReshardCollection.setDbName(nss().dbName());
    configsvrReshardCollection.setUnique(true);
    const auto collationObj = BSON("locale" << "en_US");
    configsvrReshardCollection.setCollation(collationObj);

    boost::optional<ReshardingProvenanceEnum> provenance(
        ReshardingProvenanceEnum::kReshardCollection);
    configsvrReshardCollection.setProvenance(provenance);

    ReshardingCoordinatorDocument coordinatorDoc = createReshardingCoordinatorDoc(
        operationContext(), configsvrReshardCollection, collEntry, primaryShardId(), nss(), true);
    auto demoModeOpt = coordinatorDoc.getDemoMode();
    ASSERT_FALSE(demoModeOpt.has_value());

    // If demoMode is not specified or is set to False, then
    // reshardingMinimumOperationDurationMillis will default to the server's predefined parameter
    // value.
    auto recipientFields = constructRecipientFields(coordinatorDoc);
    ASSERT_EQ(recipientFields.getMinimumOperationDurationMillis(),
              gReshardingMinimumOperationDurationMillis.load());
}

TEST_F(ReshardingUtilTest, IsProgressMarkOplogCreatedAfterOplogApplicationStarted) {
    repl::MutableOplogEntry oplog;
    oplog.setNss(nss());
    oplog.setOpType(repl::OpTypeEnum::kNoop);
    oplog.setUuid(UUID::gen());
    oplog.set_id({});
    oplog.setObject({});
    oplog.setObject2(
        BSON(ReshardProgressMarkO2Field::kTypeFieldName
             << resharding::kReshardProgressMarkOpLogType
             << ReshardProgressMarkO2Field::kCreatedAfterOplogApplicationStartedFieldName << true));
    oplog.setOpTime(OplogSlot());
    oplog.setWallClockTime(getServiceContext()->getFastClockSource()->now());
    ASSERT(isProgressMarkOplogAfterOplogApplicationStarted({oplog.toBSON()}));
}

TEST_F(ReshardingUtilTest, IsNotProgressMarkOplogCreatedAfterOplogApplicationStarted_NotNoop) {
    repl::MutableOplogEntry oplog;
    oplog.setNss(nss());
    oplog.setOpType(repl::OpTypeEnum::kInsert);
    oplog.setUuid(UUID::gen());
    oplog.set_id({});
    oplog.setObject({});
    oplog.setObject2(
        BSON(ReshardProgressMarkO2Field::kTypeFieldName
             << resharding::kReshardProgressMarkOpLogType
             << ReshardProgressMarkO2Field::kCreatedAfterOplogApplicationStartedFieldName << true));
    oplog.setOpTime(OplogSlot());
    oplog.setWallClockTime(getServiceContext()->getFastClockSource()->now());
    ASSERT_FALSE(isProgressMarkOplogAfterOplogApplicationStarted({oplog.toBSON()}));
}

TEST_F(ReshardingUtilTest, IsNotProgressMarkOplogCreatedAfterOplogApplicationStarted_NoObject2) {
    repl::MutableOplogEntry oplog;
    oplog.setNss(nss());
    oplog.setOpType(repl::OpTypeEnum::kNoop);
    oplog.setUuid(UUID::gen());
    oplog.set_id({});
    oplog.setObject({});
    oplog.setOpTime(OplogSlot());
    oplog.setWallClockTime(getServiceContext()->getFastClockSource()->now());
    ASSERT_FALSE(isProgressMarkOplogAfterOplogApplicationStarted({oplog.toBSON()}));
}

TEST_F(ReshardingUtilTest,
       IsNotProgressMarkOplogCreatedAfterOplogApplicationStarted_NotProgressMarkType) {
    repl::MutableOplogEntry oplog;
    oplog.setNss(nss());
    oplog.setOpType(repl::OpTypeEnum::kNoop);
    oplog.setUuid(UUID::gen());
    oplog.set_id({});
    oplog.setObject({});
    oplog.setObject2(
        BSON(ReshardProgressMarkO2Field::kTypeFieldName
             << resharding::kReshardFinalOpLogType
             << ReshardProgressMarkO2Field::kCreatedAfterOplogApplicationStartedFieldName << true));
    oplog.setOpTime(OplogSlot());
    oplog.setWallClockTime(getServiceContext()->getFastClockSource()->now());
    ASSERT_FALSE(isProgressMarkOplogAfterOplogApplicationStarted({oplog.toBSON()}));
}

TEST_F(ReshardingUtilTest, IsNotProgressMarkOplogCreatedAfterOplogApplicationStarted_InvalidType) {
    repl::MutableOplogEntry oplog;
    oplog.setNss(nss());
    oplog.setOpType(repl::OpTypeEnum::kNoop);
    oplog.setUuid(UUID::gen());
    oplog.set_id({});
    oplog.setObject({});
    oplog.setObject2(BSON(
        ReshardProgressMarkO2Field::kTypeFieldName
        << 2 << ReshardProgressMarkO2Field::kCreatedAfterOplogApplicationStartedFieldName << true));
    oplog.setOpTime(OplogSlot());
    oplog.setWallClockTime(getServiceContext()->getFastClockSource()->now());
    ASSERT_FALSE(isProgressMarkOplogAfterOplogApplicationStarted({oplog.toBSON()}));
}

TEST_F(ReshardingUtilTest,
       IsNotProgressMarkOplogCreatedAfterOplogApplicationStarted_CreatedAfterNull) {
    repl::MutableOplogEntry oplog;
    oplog.setNss(nss());
    oplog.setOpType(repl::OpTypeEnum::kNoop);
    oplog.setUuid(UUID::gen());
    oplog.set_id({});
    oplog.setObject({});
    oplog.setObject2(BSON(ReshardProgressMarkO2Field::kTypeFieldName
                          << resharding::kReshardProgressMarkOpLogType));
    oplog.setOpTime(OplogSlot());
    oplog.setWallClockTime(getServiceContext()->getFastClockSource()->now());
    ASSERT_FALSE(isProgressMarkOplogAfterOplogApplicationStarted({oplog.toBSON()}));
}

TEST_F(ReshardingUtilTest,
       IsNotProgressMarkOplogCreatedAfterOplogApplicationStarted_CreatedAfterFalse) {
    repl::MutableOplogEntry oplog;
    oplog.setNss(nss());
    oplog.setOpType(repl::OpTypeEnum::kNoop);
    oplog.setUuid(UUID::gen());
    oplog.set_id({});
    oplog.setObject({});
    oplog.setObject2(BSON(
        ReshardProgressMarkO2Field::kTypeFieldName
        << resharding::kReshardProgressMarkOpLogType
        << ReshardProgressMarkO2Field::kCreatedAfterOplogApplicationStartedFieldName << false));
    oplog.setOpTime(OplogSlot());
    oplog.setWallClockTime(getServiceContext()->getFastClockSource()->now());
    ASSERT_FALSE(isProgressMarkOplogAfterOplogApplicationStarted({oplog.toBSON()}));
}

TEST_F(ReshardingUtilTest,
       IsNotProgressMarkOplogCreatedAfterOplogApplicationStarted_CreatedAfterNotBoolean) {
    repl::MutableOplogEntry oplog;
    oplog.setNss(nss());
    oplog.setOpType(repl::OpTypeEnum::kNoop);
    oplog.setUuid(UUID::gen());
    oplog.set_id({});
    oplog.setObject({});
    oplog.setObject2(
        BSON(ReshardProgressMarkO2Field::kTypeFieldName
             << resharding::kReshardProgressMarkOpLogType
             << ReshardProgressMarkO2Field::kCreatedAfterOplogApplicationStartedFieldName << 2));
    oplog.setOpTime(OplogSlot());
    oplog.setWallClockTime(getServiceContext()->getFastClockSource()->now());
    ASSERT_FALSE(isProgressMarkOplogAfterOplogApplicationStarted({oplog.toBSON()}));
}

TEST_F(ReshardingUtilTest, CalculateExponentialMovingAverageSmoothingFactorLessThanZero) {
    ASSERT_THROWS_CODE(
        calculateExponentialMovingAverage(0, 1, -0.1), DBException, ErrorCodes::InvalidOptions);
}

TEST_F(ReshardingUtilTest, CalculateExponentialMovingAverageSmoothingFactorEqualToZero) {
    ASSERT_THROWS_CODE(
        calculateExponentialMovingAverage(0, 1, 0), DBException, ErrorCodes::InvalidOptions);
}

TEST_F(ReshardingUtilTest, CalculateExponentialMovingAverageSmoothingFactorEqualToOne) {
    ASSERT_THROWS_CODE(
        calculateExponentialMovingAverage(0, 1, 1), DBException, ErrorCodes::InvalidOptions);
}

TEST_F(ReshardingUtilTest, CalculateExponentialMovingAverageSmoothingFactorEqualGreaterThanOne) {
    ASSERT_THROWS_CODE(
        calculateExponentialMovingAverage(0, 1, 1.1), DBException, ErrorCodes::InvalidOptions);
}

TEST_F(ReshardingUtilTest, CalculateExponentialMovingAverageBasic) {
    auto smoothFactor = 0.75;

    auto val0 = 1;
    auto avg0 = calculateExponentialMovingAverage(0, val0, smoothFactor);
    ASSERT_EQ(avg0, 0.75);

    auto val1 = 10.5;
    auto avg1 = calculateExponentialMovingAverage(avg0, val1, smoothFactor);
    ASSERT_EQ(avg1, (1 - smoothFactor) * avg0 + smoothFactor * val1);

    auto val2 = -0.2;
    auto avg2 = calculateExponentialMovingAverage(avg1, val2, smoothFactor);
    ASSERT_EQ(avg2, (1 - smoothFactor) * avg1 + smoothFactor * val2);

    auto val3 = 0;
    auto avg3 = calculateExponentialMovingAverage(avg2, val3, smoothFactor);
    ASSERT_EQ(avg3, (1 - smoothFactor) * avg2 + smoothFactor * val3);
}

TEST_F(ReshardingUtilTest, CoordinatorDocTempNssIncludesSourceNameWhenFlagEnabledAtPinnedVersion) {
    // (Generic FCV reference): used for testing.
    VersionContext::ScopedSetDecoration scopedVersionContext(
        operationContext(), VersionContext{multiversion::GenericFCV::kLatest});

    const CollectionType collEntry(nss(),
                                   OID::gen(),
                                   Timestamp(static_cast<unsigned int>(std::time(nullptr)), 1),
                                   Date_t::now(),
                                   UUID::gen(),
                                   keyPattern());
    ConfigsvrReshardCollection request(nss(), BSON(shardKey() << 1));
    request.setDbName(nss().dbName());

    auto doc = createReshardingCoordinatorDoc(
        operationContext(), request, collEntry, primaryShardId(), nss(), true);

    ASSERT_EQ(doc.getTempReshardingNss(),
              constructTemporaryReshardingNss(nss(), collEntry.getUuid()));
}

TEST_F(ReshardingUtilTest, CoordinatorDocTempNssExcludesSourceNameWhenFlagDisabledAtPinnedVersion) {
    // featureFlagReshardingTempNssContainsSourceName is enabled from FCV 9.1, so an operation
    // pinned to 9.0 uses the legacy name.
    VersionContext::ScopedSetDecoration scopedVersionContext(
        operationContext(),
        VersionContext{multiversion::FeatureCompatibilityVersion::kVersion_9_0});

    const CollectionType collEntry(nss(),
                                   OID::gen(),
                                   Timestamp(static_cast<unsigned int>(std::time(nullptr)), 1),
                                   Date_t::now(),
                                   UUID::gen(),
                                   keyPattern());
    ConfigsvrReshardCollection request(nss(), BSON(shardKey() << 1));
    request.setDbName(nss().dbName());

    auto doc = createReshardingCoordinatorDoc(
        operationContext(), request, collEntry, primaryShardId(), nss(), true);

    ASSERT_EQ(doc.getTempReshardingNss(),
              constructLegacyTemporaryReshardingNss(nss(), collEntry.getUuid()));
}

TEST_F(ReshardingUtilTest, SourceCollectionHasZonesIsFalseWithoutTags) {
    ASSERT_FALSE(resharding::sourceCollectionHasZones(operationContext(), nss()));
}

TEST_F(ReshardingUtilTest, SourceCollectionHasZonesIsTrueWithTags) {
    TagsType existingTag(
        nss(), "zoneA", ChunkRange(BSON(shardKey() << MINKEY), BSON(shardKey() << MAXKEY)));
    DBDirectClient client(operationContext());
    client.insert(TagsType::ConfigNS, existingTag.toBSON());

    ASSERT_TRUE(resharding::sourceCollectionHasZones(operationContext(), nss()));
}

class ReshardingTxnCloningPipelineTest : public AggregationContextFixture {

protected:
    std::pair<std::deque<DocumentSource::GetNextResult>, std::deque<SessionTxnRecord>>
    makeTransactions(size_t numRetryableWrites,
                     size_t numMultiDocTxns,
                     std::function<Timestamp(size_t)> getTimestamp) {
        std::deque<DocumentSource::GetNextResult> mockResults;
        std::deque<SessionTxnRecord>
            expectedTransactions;  // this will hold the expected result for this test
        for (size_t i = 0; i < numRetryableWrites; i++) {
            auto transaction = SessionTxnRecord(
                makeLogicalSessionIdForTest(), 0, repl::OpTime(getTimestamp(i), 0), Date_t());
            mockResults.emplace_back(Document(transaction.toBSON()));
            expectedTransactions.emplace_back(transaction);
        }
        for (size_t i = 0; i < numMultiDocTxns; i++) {
            auto transaction = SessionTxnRecord(makeLogicalSessionIdForTest(),
                                                0,
                                                repl::OpTime(getTimestamp(numMultiDocTxns), 0),
                                                Date_t());
            transaction.setState(DurableTxnStateEnum::kInProgress);
            mockResults.emplace_back(Document(transaction.toBSON()));
            expectedTransactions.emplace_back(transaction);
        }
        std::sort(expectedTransactions.begin(),
                  expectedTransactions.end(),
                  [](SessionTxnRecord a, SessionTxnRecord b) {
                      return a.getSessionId().toBSON().woCompare(b.getSessionId().toBSON()) < 0;
                  });
        return std::pair(mockResults, expectedTransactions);
    }

    std::unique_ptr<Pipeline> constructPipeline(
        std::deque<DocumentSource::GetNextResult> mockResults,
        Timestamp fetchTimestamp,
        boost::optional<LogicalSessionId> startAfter) {
        // create expression context
        static const NamespaceString _transactionsNss =
            NamespaceString::createNamespaceString_forTest("config.transactions");
        boost::intrusive_ptr<ExpressionContextForTest> expCtx(
            new ExpressionContextForTest(getOpCtx(), _transactionsNss));
        expCtx->setResolvedNamespace(_transactionsNss, {_transactionsNss, {}});

        auto pipeline =
            createConfigTxnCloningPipelineForResharding(expCtx, fetchTimestamp, startAfter);
        auto mockSource = DocumentSourceMock::createForTest(mockResults, expCtx);
        pipeline->addInitialSource(mockSource);
        return pipeline;
    }

    bool pipelineMatchesDeque(const std::unique_ptr<exec::agg::Pipeline>& execPipeline,
                              const std::deque<SessionTxnRecord>& transactions) {
        auto expected = transactions.begin();
        boost::optional<Document> next;
        for (size_t i = 0; i < transactions.size(); i++) {
            next = execPipeline->getNext();
            if (expected == transactions.end() || !next ||
                !expected->toBSON().binaryEqual(next->toBson())) {
                return false;
            }
            expected++;
        }
        return !execPipeline->getNext() && expected == transactions.end();
    }
};

TEST_F(ReshardingTxnCloningPipelineTest, TxnPipelineSorted) {
    auto [mockResults, expectedTransactions] =
        makeTransactions(10, 10, [](size_t) { return Timestamp::min(); });

    auto pipeline = constructPipeline(mockResults, Timestamp::max(), boost::none);
    auto execPipeline = exec::agg::buildPipeline(pipeline->freeze());

    ASSERT(pipelineMatchesDeque(execPipeline, expectedTransactions));
}

TEST_F(ReshardingTxnCloningPipelineTest, TxnPipelineAfterID) {
    size_t numTransactions = 10;
    auto [mockResults, expectedTransactions] = makeTransactions(
        numTransactions, numTransactions, [](size_t i) { return Timestamp(i + 1, 0); });
    auto middleTransaction = expectedTransactions.begin() + (numTransactions / 2);
    auto middleTransactionSessionId = middleTransaction->getSessionId();
    expectedTransactions.erase(expectedTransactions.begin(), middleTransaction + 1);

    auto pipeline = constructPipeline(mockResults, Timestamp::max(), middleTransactionSessionId);
    auto execPipeline = exec::agg::buildPipeline(pipeline->freeze());

    ASSERT(pipelineMatchesDeque(execPipeline, expectedTransactions));
}

class MakeReshardingOperationContextTest : public ServiceContextTest {
protected:
    void setUp() override {
        ServiceContextTest::setUp();
        _executor = std::make_shared<ThreadPool>([] {
            ThreadPool::Options options;
            options.poolName = "TestMakeReshardingOpCtxPool";
            options.minThreads = 1;
            options.maxThreads = 1;
            return options;
        }());
        _factory = std::make_unique<HierarchicalCancelableOperationContextFactory>(
            CancellationToken::uncancelable(), _executor);
    }

    HierarchicalCancelableOperationContextFactory& factory() {
        return *_factory;
    }

private:
    std::shared_ptr<ThreadPool> _executor;
    std::unique_ptr<HierarchicalCancelableOperationContextFactory> _factory;
};

TEST_F(MakeReshardingOperationContextTest, NonDeprioritizableTrue) {
    auto cancelableOpCtx = makeReshardingOperationContext(factory(), true);
    auto& admCtx = ExecutionAdmissionContext::get(cancelableOpCtx.get());
    ASSERT_EQ(admCtx.getTaskType(), ExecutionAdmissionContext::TaskType::NonDeprioritizable);
}

TEST_F(MakeReshardingOperationContextTest, NonDeprioritizableFalse) {
    auto cancelableOpCtx = makeReshardingOperationContext(factory(), false);
    auto& admCtx = ExecutionAdmissionContext::get(cancelableOpCtx.get());
    ASSERT_EQ(admCtx.getTaskType(), ExecutionAdmissionContext::TaskType::Default);
}

TEST_F(MakeReshardingOperationContextTest, NoMetadataLeavesDecorationUnset) {
    auto cancelableOpCtx = makeReshardingOperationContext(factory(), false, boost::none);
    ASSERT_FALSE(VersionContext::getDecoration(cancelableOpCtx.get()).hasOperationFCV());
    ASSERT_FALSE(VersionContext::getDecoration(cancelableOpCtx.get()).canPropagateAcrossShards());
}

TEST_F(MakeReshardingOperationContextTest, ForwardableOpMetadataSetsVersionContext) {
    const auto fcv = serverGlobalParams.featureCompatibility.acquireFCVSnapshot();
    ForwardableOperationMetadata fom;
    fom.setVersionContext(VersionContext{fcv});

    auto cancelableOpCtx = makeReshardingOperationContext(factory(), false, fom);
    ASSERT_TRUE(VersionContext::getDecoration(cancelableOpCtx.get()).hasOperationFCV());
}

TEST_F(MakeReshardingOperationContextTest, PropagationIsPreservedByFactory) {
    const auto fcv = serverGlobalParams.featureCompatibility.acquireFCVSnapshot();
    ForwardableOperationMetadata fom;
    fom.setVersionContext(VersionContext{fcv});

    auto cancelableOpCtx = makeReshardingOperationContext(
        factory(), false, fom.withVersionContextPropagation_UNSAFE());
    ASSERT_TRUE(VersionContext::getDecoration(cancelableOpCtx.get()).canPropagateAcrossShards());
}

class IsFCVTheSameTest : public unittest::Test {
protected:
    CommonReshardingMetadata makeMetadata(
        boost::optional<multiversion::FeatureCompatibilityVersion> startingFCV) {
        const NamespaceString sourceNss =
            NamespaceString::createNamespaceString_forTest("test.foo");
        const auto sourceUUID = UUID::gen();

        CommonReshardingMetadata metadata{
            UUID::gen(),
            sourceNss,
            sourceUUID,
            resharding::constructTemporaryReshardingNss(sourceNss, sourceUUID),
            BSON("newKey" << 1)};

        if (startingFCV) {
            metadata.setStartingFCV(*startingFCV);
        }

        return metadata;
    }
};

TEST_F(IsFCVTheSameTest, GetStartingFCVString) {
    // (Generic FCV reference): used for testing.
    using GenericFCV = multiversion::GenericFCV;

    ASSERT_EQ(getStartingFCVString(makeMetadata(boost::none)), "uninitialized");
    for (auto fcv : {GenericFCV::kLatest, GenericFCV::kLastLTS, GenericFCV::kLastContinuous}) {
        ASSERT_EQ(getStartingFCVString(makeMetadata(fcv)), multiversion::toString(fcv));
    }
}

TEST_F(IsFCVTheSameTest, MatchesWhenStartingFCVIsSetAndEqual) {
    // (Generic FCV reference): for testing.
    using GenericFCV = multiversion::GenericFCV;

    ASSERT_TRUE(isFCVTheSame(makeMetadata(GenericFCV::kLatest), GenericFCV::kLatest));
    ASSERT_TRUE(isFCVTheSame(makeMetadata(GenericFCV::kLastLTS), GenericFCV::kLastLTS));
    ASSERT_TRUE(
        isFCVTheSame(makeMetadata(GenericFCV::kLastContinuous), GenericFCV::kLastContinuous));
}

TEST_F(IsFCVTheSameTest, DoesNotMatchWhenStartingFCVIsSetAndDifferent) {
    // (Generic FCV reference): for testing.
    using GenericFCV = multiversion::GenericFCV;

    ASSERT_FALSE(isFCVTheSame(makeMetadata(GenericFCV::kLastLTS), GenericFCV::kLatest));
    ASSERT_FALSE(isFCVTheSame(makeMetadata(GenericFCV::kLatest), GenericFCV::kLastLTS));
    ASSERT_FALSE(isFCVTheSame(makeMetadata(GenericFCV::kLatest), GenericFCV::kLastContinuous));
    ASSERT_FALSE(isFCVTheSame(makeMetadata(GenericFCV::kLastLTS),
                              GenericFCV::kUpgradingFromLastLTSToLatest));
}

// TODO SERVER-132341: should assert on boost::none as it should be present post v9.0.
TEST_F(IsFCVTheSameTest, UnsetStartingFCVMatchesLastLTSAndLastContinuous) {
    // (Generic FCV reference): for testing.
    // A coordinator doc without startingFCV was written by an older binary, so the only FCVs
    // consistent with it are the pre-upgrade ones.
    using GenericFCV = multiversion::GenericFCV;

    ASSERT_TRUE(isFCVTheSame(makeMetadata(boost::none), GenericFCV::kLastLTS));
    ASSERT_TRUE(isFCVTheSame(makeMetadata(boost::none), GenericFCV::kLastContinuous));
}

TEST_F(IsFCVTheSameTest, UnsetStartingFCVDoesNotMatchLatestOrUpgrading) {
    // (Generic FCV reference): for testing.
    using GenericFCV = multiversion::GenericFCV;

    ASSERT_FALSE(isFCVTheSame(makeMetadata(boost::none), GenericFCV::kLatest));
    ASSERT_FALSE(
        isFCVTheSame(makeMetadata(boost::none), GenericFCV::kUpgradingFromLastLTSToLatest));
    ASSERT_FALSE(
        isFCVTheSame(makeMetadata(boost::none), GenericFCV::kUpgradingFromLastContinuousToLatest));
    ASSERT_FALSE(
        isFCVTheSame(makeMetadata(boost::none), GenericFCV::kDowngradingFromLatestToLastLTS));
}

class ReshardingDonorCloneCountUtilTest : public CatalogTestFixture {
public:
    void createIndex(const BSONObj& spec) {
        WriteUnitOfWork wuow(opCtx());
        CollectionWriter writer{opCtx(), *_coll};

        auto* indexCatalog = writer.getWritableCollection(opCtx())->getIndexCatalog();
        uassertStatusOK(indexCatalog->createIndexOnEmptyCollection(
            opCtx(), writer.getWritableCollection(opCtx()), spec));
        wuow.commit();
    }

    const NamespaceString& nss() const {
        return _nss;
    }

    const CollectionPtr& coll() const {
        return *_coll.get();
    }

    OperationContext* opCtx() {
        return operationContext();
    }

protected:
    const int kIndexVersion = 2;

    void setUp() override {
        CatalogTestFixture::setUp();
        _coll.emplace(opCtx(), _nss, MODE_X);
        ASSERT_OK(storageInterface()->createCollection(opCtx(), _nss, {}));
    }

    void tearDown() override {
        _coll.reset();
        CatalogTestFixture::tearDown();
    }

private:
    const NamespaceString _nss = NamespaceString::createNamespaceString_forTest("test.user");
    boost::optional<AutoGetCollection> _coll;
};

TEST_F(ReshardingDonorCloneCountUtilTest, UnshardedSourceHintsId) {
    auto hint = determineCloneCountHint(opCtx(), coll(), /*shardKeyPattern=*/boost::none);

    ASSERT_TRUE(hint);
    ASSERT_BSONOBJ_EQ(*hint, BSON("_id" << 1));
}

TEST_F(ReshardingDonorCloneCountUtilTest, ShardedRangedKeyWithCompatibleIndexHintsThatIndex) {
    createIndex(BSON("key" << BSON("x" << 1) << "name" << "x" << "v" << kIndexVersion));

    auto hint = determineCloneCountHint(opCtx(), coll(), BSON("x" << 1));

    ASSERT_TRUE(hint);
    ASSERT_BSONOBJ_EQ(*hint, BSON("x" << 1));
}

TEST_F(ReshardingDonorCloneCountUtilTest, ShardedCompoundShardKeyPrefixedByCompoundIndex) {
    createIndex(
        BSON("key" << BSON("x" << 1 << "y" << 1) << "name" << "xy" << "v" << kIndexVersion));

    auto hint = determineCloneCountHint(opCtx(), coll(), BSON("x" << 1 << "y" << 1));

    ASSERT_TRUE(hint);
    ASSERT_BSONOBJ_EQ(*hint, BSON("x" << 1 << "y" << 1));
}

TEST_F(ReshardingDonorCloneCountUtilTest, ShardedKeyPrefixOfCompoundIndexHintsThatIndex) {
    // The shard key '{x: 1}' is a strict prefix of the compound index '{x: 1, y: 1}'. The index
    // still contains the full shard key, so it covers the shard-filtered count and is chosen.
    createIndex(
        BSON("key" << BSON("x" << 1 << "y" << 1) << "name" << "xy" << "v" << kIndexVersion));

    auto hint = determineCloneCountHint(opCtx(), coll(), BSON("x" << 1));

    ASSERT_TRUE(hint);
    ASSERT_BSONOBJ_EQ(*hint, BSON("x" << 1 << "y" << 1));
}

TEST_F(ReshardingDonorCloneCountUtilTest, ShardedMultiKeyOnlyCandidateReturnsNoHint) {
    // Shard key '{x: 1}' is a prefix of '{x: 1, y: 1}', so that compound index would normally cover
    // the count. But 'y' is not a shard-key field, so an array value for 'y' is a legal write that
    // makes the index multikey. A multikey index emits multiple keys per document and would
    // over-count, so it is rejected and no hint is returned. (The shard-key fields themselves can
    // never be arrays, so the shard-key prefix is always single-key.)
    createIndex(
        BSON("key" << BSON("x" << 1 << "y" << 1) << "name" << "xy" << "v" << kIndexVersion));

    DBDirectClient client(opCtx());
    client.insert(nss(), BSON("x" << 1 << "y" << BSON_ARRAY(1 << 2)));

    auto hint = determineCloneCountHint(opCtx(), coll(), BSON("x" << 1));

    ASSERT_FALSE(hint);
}

TEST_F(ReshardingDonorCloneCountUtilTest, ShardedHashedKeyWithHashedIndexHintsHashedIndex) {
    createIndex(BSON("key" << BSON("x" << 1) << "name" << "x" << "v" << kIndexVersion));
    createIndex(
        BSON("key" << BSON("x" << "hashed") << "name" << "xhashed" << "v" << kIndexVersion));

    auto hint = determineCloneCountHint(opCtx(), coll(), BSON("x" << "hashed"));

    ASSERT_TRUE(hint);
    ASSERT_BSONOBJ_EQ(*hint, BSON("x" << "hashed"));
}

TEST_F(ReshardingDonorCloneCountUtilTest, ShardedHashedKeyWithoutHashedIndexReturnsNoHint) {
    // The hashed shard-key index was dropped; only a ranged '{x: 1}' index remains. Because the
    // shard-key prefix test compares values, '{x: 1}' does not match a '{x: "hashed"}' shard key,
    // so there is no covering index and no hint is returned.
    createIndex(BSON("key" << BSON("x" << 1) << "name" << "x" << "v" << kIndexVersion));

    auto hint = determineCloneCountHint(opCtx(), coll(), BSON("x" << "hashed"));

    ASSERT_FALSE(hint);
}

}  // namespace

}  // namespace resharding

}  // namespace mongo
