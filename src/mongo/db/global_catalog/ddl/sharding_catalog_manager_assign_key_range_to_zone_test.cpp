// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/error_codes.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bson_field.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/bson/oid.h"
#include "mongo/bson/timestamp.h"
#include "mongo/client/read_preference.h"
#include "mongo/db/global_catalog/ddl/sharding_catalog_manager.h"
#include "mongo/db/global_catalog/sharding_catalog_client.h"
#include "mongo/db/global_catalog/type_chunk.h"
#include "mongo/db/global_catalog/type_collection.h"
#include "mongo/db/global_catalog/type_collection_common_types_gen.h"
#include "mongo/db/global_catalog/type_shard.h"
#include "mongo/db/global_catalog/type_tags.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/repl/read_concern_level.h"
#include "mongo/db/sharding_environment/client/shard.h"
#include "mongo/db/sharding_environment/config_server_test_fixture.h"
#include "mongo/db/sharding_environment/grid.h"
#include "mongo/db/timeseries/timeseries_constants.h"
#include "mongo/db/timeseries/timeseries_gen.h"
#include "mongo/db/write_concern_options.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/duration.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"

#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <boost/move/utility_core.hpp>

namespace mongo {
namespace {
using namespace std::literals::string_view_literals;

ReadPreferenceSetting kReadPref(ReadPreference::PrimaryOnly);

/**
 * Basic fixture with a one shard with zone, and a sharded collection.
 */
class AssignKeyRangeToZoneTestFixture : public ConfigServerTestFixture {
public:
    void setUp() override {
        ConfigServerTestFixture::setUp();

        ShardType shard;
        shard.setName("a");
        shard.setHost("a:1234");
        shard.setTags({zoneName()});

        setupShards({shard});

        CollectionType shardedCollection(
            shardedNS(), OID::gen(), Timestamp(1, 1), Date_t::now(), UUID::gen(), BSON("x" << 1));

        ASSERT_OK(insertToConfigCollection(operationContext(),
                                           NamespaceString::kConfigsvrCollectionsNamespace,
                                           shardedCollection.toBSON()));

        CollectionType unsplittableCollection(unshardedNS(),
                                              OID::gen(),
                                              Timestamp(1, 2),
                                              Date_t::now(),
                                              UUID::gen(),
                                              BSON("_id" << 1));
        unsplittableCollection.setUnsplittable(true);
        ASSERT_OK(insertToConfigCollection(operationContext(),
                                           NamespaceString::kConfigsvrCollectionsNamespace,
                                           unsplittableCollection.toBSON()));
    }

    /**
     * Asserts that the config.tags collection is empty.
     */
    void assertNoZoneDoc() {
        auto findStatus =
            findOneOnConfigCollection(operationContext(), TagsType::ConfigNS, BSONObj());
        ASSERT_EQ(ErrorCodes::NoMatchingDocument, findStatus);
    }

    /**
     * Asserts that the config.tags collection does not contain any tag document with
     * the given namespace.
     */
    void assertNoZoneDocWithNamespace(NamespaceString ns) {
        auto findStatus = findOneOnConfigCollection(
            operationContext(), TagsType::ConfigNS, BSON("ns" << ns.toString_forTest()));
        ASSERT_EQ(ErrorCodes::NoMatchingDocument, findStatus);
    }

    /**
     * Asserts that this is the only tag that exists in config.tags.
     */
    void assertOnlyZone(const NamespaceString& ns,
                        const ChunkRange& range,
                        const std::string& zoneName) {
        auto findStatus = getConfigShard()->exhaustiveFindOnConfig(operationContext(),
                                                                   kReadPref,
                                                                   repl::ReadConcernArgs::kMajority,
                                                                   TagsType::ConfigNS,
                                                                   BSONObj(),
                                                                   BSONObj(),
                                                                   1);
        ASSERT_OK(findStatus.getStatus());

        auto findResult = findStatus.getValue();
        ASSERT_EQ(1U, findResult.docs.size());

        auto tagDocStatus = TagsType::fromBSON(findResult.docs.front());
        ASSERT_OK(tagDocStatus.getStatus());

        auto tagDoc = tagDocStatus.getValue();
        ASSERT_EQ(ns, tagDoc.getNS());
        ASSERT_BSONOBJ_EQ(range.getMin(), tagDoc.getMinKey());
        ASSERT_BSONOBJ_EQ(range.getMax(), tagDoc.getMaxKey());
        ASSERT_EQ(zoneName, tagDoc.getTag());
    }

    NamespaceString shardedNS() const {
        return NamespaceString::createNamespaceString_forTest("test.foo");
    }

    NamespaceString unshardedNS() const {
        return NamespaceString::createNamespaceString_forTest("unsharded.coll");
    }

    std::string zoneName() const {
        return "z";
    }
};

TEST_F(AssignKeyRangeToZoneTestFixture, BasicAssignKeyRange) {
    const ChunkRange newRange(BSON("x" << 0), BSON("x" << 10));
    ShardingCatalogManager::get(operationContext())
        ->assignKeyRangeToZone(operationContext(), shardedNS(), newRange, zoneName());

    assertOnlyZone(shardedNS(), newRange, zoneName());
}

TEST_F(AssignKeyRangeToZoneTestFixture, BasicAssignKeyRangeOnUnshardedColl) {
    const ChunkRange newRange(BSON("x" << 0), BSON("x" << 10));
    ShardingCatalogManager::get(operationContext())
        ->assignKeyRangeToZone(operationContext(), unshardedNS(), newRange, zoneName());

    assertOnlyZone(unshardedNS(), newRange, zoneName());
}

TEST_F(AssignKeyRangeToZoneTestFixture, AssignKeyRangeNonExistingZoneShouldFail) {
    ASSERT_THROWS_CODE(ShardingCatalogManager::get(operationContext())
                           ->assignKeyRangeToZone(operationContext(),
                                                  shardedNS(),
                                                  ChunkRange(BSON("x" << 0), BSON("x" << 10)),
                                                  zoneName() + "y"),
                       DBException,
                       ErrorCodes::ZoneNotFound);
    assertNoZoneDoc();
}

TEST_F(AssignKeyRangeToZoneTestFixture, MinWithInvalidShardKeyShouldFail) {
    ASSERT_THROWS_CODE(ShardingCatalogManager::get(operationContext())
                           ->assignKeyRangeToZone(operationContext(),
                                                  shardedNS(),
                                                  ChunkRange(BSON("a" << 0), BSON("x" << 10)),
                                                  zoneName()),
                       DBException,
                       ErrorCodes::ShardKeyNotFound);
    assertNoZoneDoc();
}

TEST_F(AssignKeyRangeToZoneTestFixture, MaxWithInvalidShardKeyShouldFail) {
    ASSERT_THROWS_CODE(ShardingCatalogManager::get(operationContext())
                           ->assignKeyRangeToZone(operationContext(),
                                                  shardedNS(),
                                                  ChunkRange(BSON("x" << 0), BSON("y" << 10)),
                                                  zoneName()),
                       DBException,
                       ErrorCodes::ShardKeyNotFound);
    assertNoZoneDoc();
}

TEST_F(AssignKeyRangeToZoneTestFixture, AssignZoneWithDollarPrefixedShardKeysShouldFail) {
    ASSERT_THROWS(ShardingCatalogManager::get(operationContext())
                      ->assignKeyRangeToZone(
                          operationContext(),
                          shardedNS(),
                          ChunkRange(BSON("x" << BSON("$A" << 1)), BSON("x" << BSON("$B" << 1))),
                          zoneName()),
                  DBException);
    assertNoZoneDoc();

    ASSERT_THROWS(
        ShardingCatalogManager::get(operationContext())
            ->assignKeyRangeToZone(operationContext(),
                                   shardedNS(),
                                   ChunkRange(BSON("x" << 0), BSON("x" << BSON("$maxKey" << 1))),
                                   zoneName()),
        DBException);
    assertNoZoneDoc();
}

TEST_F(AssignKeyRangeToZoneTestFixture,
       AssignZoneWithDollarPrefixedShardKeysOnUnshardedCollShouldFail) {
    ASSERT_THROWS(ShardingCatalogManager::get(operationContext())
                      ->assignKeyRangeToZone(
                          operationContext(),
                          unshardedNS(),
                          ChunkRange(BSON("x" << BSON("$A" << 1)), BSON("x" << BSON("$B" << 1))),
                          zoneName()),
                  DBException);
    assertNoZoneDoc();

    ASSERT_THROWS(
        ShardingCatalogManager::get(operationContext())
            ->assignKeyRangeToZone(operationContext(),
                                   unshardedNS(),
                                   ChunkRange(BSON("x" << 0), BSON("x" << BSON("$maxKey" << 1))),
                                   zoneName()),
        DBException);
    assertNoZoneDoc();
}


TEST_F(AssignKeyRangeToZoneTestFixture, RemoveZoneWithDollarPrefixedShardKeysShouldFail) {
    ChunkRange zoneWithDollarKeys(BSON("x" << BSON("$A" << 1)), BSON("x" << BSON("$B" << 1)));

    // Manually insert a zone with illegal keys in order to bypass the checks performed by
    // assignKeyRangeToZone
    BSONObj updateQuery(BSON("_id" << BSON(TagsType::ns(shardedNS().toString_forTest())
                                           << TagsType::min(zoneWithDollarKeys.getMin()))));

    BSONObjBuilder updateBuilder;
    updateBuilder.append("_id",
                         BSON(TagsType::ns(shardedNS().toString_forTest())
                              << TagsType::min(zoneWithDollarKeys.getMin())));
    updateBuilder.append(TagsType::ns(), shardedNS().ns_forTest());
    updateBuilder.append(TagsType::min(), zoneWithDollarKeys.getMin());
    updateBuilder.append(TagsType::max(), zoneWithDollarKeys.getMax());
    updateBuilder.append(TagsType::tag(), "TestZone");

    auto opCtx = operationContext();
    {
        // Using UnreplicatedWritesBlock to disable opCtx validation so that we can create a
        // situation, which resembles an upgrade from an old version with a corrupted zone
        // information
        repl::UnreplicatedWritesBlock uwb(opCtx);
        ASSERT_OK(Grid::get(opCtx)->catalogClient()->updateConfigDocument(
            opCtx,
            TagsType::ConfigNS,
            updateQuery,
            updateBuilder.obj(),
            true,
            WriteConcernOptions(1, WriteConcernOptions::SyncMode::UNSET, Seconds(0))));
    }
    assertOnlyZone(shardedNS(), zoneWithDollarKeys, "TestZone");

    ShardingCatalogManager::get(opCtx)->removeKeyRangeFromZone(
        opCtx, shardedNS(), zoneWithDollarKeys);
    assertNoZoneDoc();
}

TEST_F(AssignKeyRangeToZoneTestFixture, MinThatIsAShardKeyPrefixShouldConvertToFullShardKey) {
    NamespaceString ns = NamespaceString::createNamespaceString_forTest("compound.shard");
    CollectionType shardedCollection(
        ns, OID::gen(), Timestamp(1, 1), Date_t::now(), UUID::gen(), BSON("x" << 1 << "y" << 1));

    ASSERT_OK(insertToConfigCollection(operationContext(),
                                       NamespaceString::kConfigsvrCollectionsNamespace,
                                       shardedCollection.toBSON()));

    const ChunkRange newRange(BSON("x" << 0), BSON("x" << 10 << "y" << 10));
    ShardingCatalogManager::get(operationContext())
        ->assignKeyRangeToZone(operationContext(), ns, newRange, zoneName());

    const ChunkRange fullRange(fromjson("{ x: 0, y: { $minKey: 1 }}"),
                               BSON("x" << 10 << "y" << 10));
    assertOnlyZone(ns, fullRange, zoneName());
}

TEST_F(AssignKeyRangeToZoneTestFixture, MaxThatIsAShardKeyPrefixShouldConvertToFullShardKey) {
    NamespaceString ns = NamespaceString::createNamespaceString_forTest("compound.shard");
    CollectionType shardedCollection(
        ns, OID::gen(), Timestamp(1, 1), Date_t::now(), UUID::gen(), BSON("x" << 1 << "y" << 1));

    ASSERT_OK(insertToConfigCollection(operationContext(),
                                       NamespaceString::kConfigsvrCollectionsNamespace,
                                       shardedCollection.toBSON()));

    const ChunkRange newRange(BSON("x" << 0 << "y" << 0), BSON("x" << 10));
    ShardingCatalogManager::get(operationContext())
        ->assignKeyRangeToZone(operationContext(), ns, newRange, zoneName());

    const ChunkRange fullRange(BSON("x" << 0 << "y" << 0), fromjson("{ x: 10, y: { $minKey: 1 }}"));
    assertOnlyZone(ns, fullRange, zoneName());
}

TEST_F(AssignKeyRangeToZoneTestFixture, MaxPrefixWithMaxKeyShouldExtendWithMaxKey) {
    NamespaceString ns = NamespaceString::createNamespaceString_forTest("compound.shard");
    CollectionType shardedCollection(
        ns, OID::gen(), Timestamp(1, 1), Date_t::now(), UUID::gen(), BSON("x" << 1 << "y" << 1));

    ASSERT_OK(insertToConfigCollection(operationContext(),
                                       NamespaceString::kConfigsvrCollectionsNamespace,
                                       shardedCollection.toBSON()));

    const ChunkRange newRange(BSON("x" << 0), BSONObjBuilder().appendMaxKey("x").obj());
    ShardingCatalogManager::get(operationContext())
        ->assignKeyRangeToZone(operationContext(), ns, newRange, zoneName());

    const ChunkRange expectedRange(fromjson("{ x: 0, y: { $minKey: 1 }}"),
                                   BSON("x" << MAXKEY << "y" << MAXKEY));
    assertOnlyZone(ns, expectedRange, zoneName());
}

TEST_F(AssignKeyRangeToZoneTestFixture, MinMaxPrefixWithMaxKeyShouldExtendCorrectly) {
    NamespaceString ns = NamespaceString::createNamespaceString_forTest("compound.shard");
    CollectionType shardedCollection(
        ns, OID::gen(), Timestamp(1, 1), Date_t::now(), UUID::gen(), BSON("x" << 1 << "y" << 1));

    ASSERT_OK(insertToConfigCollection(operationContext(),
                                       NamespaceString::kConfigsvrCollectionsNamespace,
                                       shardedCollection.toBSON()));

    const ChunkRange newRange(BSONObjBuilder().appendMinKey("x").obj(),
                              BSONObjBuilder().appendMaxKey("x").obj());
    ShardingCatalogManager::get(operationContext())
        ->assignKeyRangeToZone(operationContext(), ns, newRange, zoneName());

    const ChunkRange expectedRange(BSON("x" << MINKEY << "y" << MINKEY),
                                   BSON("x" << MAXKEY << "y" << MAXKEY));
    assertOnlyZone(ns, expectedRange, zoneName());
}

TEST_F(AssignKeyRangeToZoneTestFixture, MaxPrefixWithNonMaxKeyShouldExtendWithMinKey) {
    NamespaceString ns = NamespaceString::createNamespaceString_forTest("compound.shard");
    CollectionType shardedCollection(
        ns, OID::gen(), Timestamp(1, 1), Date_t::now(), UUID::gen(), BSON("x" << 1 << "y" << 1));

    ASSERT_OK(insertToConfigCollection(operationContext(),
                                       NamespaceString::kConfigsvrCollectionsNamespace,
                                       shardedCollection.toBSON()));

    const ChunkRange newRange(BSON("x" << 0 << "y" << 0), BSON("x" << 10));
    ShardingCatalogManager::get(operationContext())
        ->assignKeyRangeToZone(operationContext(), ns, newRange, zoneName());

    const ChunkRange expectedRange(BSON("x" << 0 << "y" << 0),
                                   fromjson("{ x: 10, y: { $minKey: 1 }}"));
    assertOnlyZone(ns, expectedRange, zoneName());
}

TEST_F(AssignKeyRangeToZoneTestFixture, MinThatIsNotAShardKeyPrefixShouldFail) {
    ASSERT_THROWS_CODE(
        ShardingCatalogManager::get(operationContext())
            ->assignKeyRangeToZone(operationContext(),
                                   shardedNS(),
                                   ChunkRange(BSON("x" << 0 << "y" << 0), BSON("x" << 10)),
                                   zoneName()),
        DBException,
        ErrorCodes::ShardKeyNotFound);
    assertNoZoneDoc();
}

TEST_F(AssignKeyRangeToZoneTestFixture, MaxThatIsNotAShardKeyPrefixShouldFail) {
    ASSERT_THROWS_CODE(
        ShardingCatalogManager::get(operationContext())
            ->assignKeyRangeToZone(operationContext(),
                                   shardedNS(),
                                   ChunkRange(BSON("x" << 0), BSON("x" << 10 << "y" << 10)),
                                   zoneName()),
        DBException,
        ErrorCodes::ShardKeyNotFound);
    assertNoZoneDoc();
}

TEST_F(AssignKeyRangeToZoneTestFixture, MinMaxThatIsNotAShardKeyPrefixShouldFail) {
    ASSERT_THROWS_CODE(ShardingCatalogManager::get(operationContext())
                           ->assignKeyRangeToZone(
                               operationContext(),
                               shardedNS(),
                               ChunkRange(BSON("x" << 0 << "y" << 0), BSON("x" << 10 << "y" << 10)),
                               zoneName()),
                       DBException,
                       ErrorCodes::ShardKeyNotFound);
    assertNoZoneDoc();
}

TEST_F(AssignKeyRangeToZoneTestFixture, MinMaxThatIsAShardKeyPrefixShouldSucceed) {
    NamespaceString ns = NamespaceString::createNamespaceString_forTest("compound.shard");
    CollectionType shardedCollection(
        ns, OID::gen(), Timestamp(1, 1), Date_t::now(), UUID::gen(), BSON("x" << 1 << "y" << 1));

    ASSERT_OK(insertToConfigCollection(operationContext(),
                                       NamespaceString::kConfigsvrCollectionsNamespace,
                                       shardedCollection.toBSON()));

    const ChunkRange newRange(BSON("x" << 0 << "y" << 0), BSON("x" << 10 << "y" << 10));
    ShardingCatalogManager::get(operationContext())
        ->assignKeyRangeToZone(operationContext(), ns, newRange, zoneName());

    assertOnlyZone(ns, newRange, zoneName());
}

TEST_F(AssignKeyRangeToZoneTestFixture, MinMaxOnUnshardedCollMustHaveTheSameShardKeys) {
    ASSERT_THROWS_CODE(ShardingCatalogManager::get(operationContext())
                           ->assignKeyRangeToZone(operationContext(),
                                                  unshardedNS(),
                                                  ChunkRange(BSON("x" << 0), BSON("y" << 10)),
                                                  zoneName()),
                       DBException,
                       ErrorCodes::ShardKeyNotFound);
    assertNoZoneDoc();
}

TEST_F(AssignKeyRangeToZoneTestFixture, PrefixIsNotAllowedOnUnshardedColl) {
    ASSERT_THROWS_CODE(
        ShardingCatalogManager::get(operationContext())
            ->assignKeyRangeToZone(operationContext(),
                                   unshardedNS(),
                                   ChunkRange(BSON("x" << 0), BSON("x" << 10 << "y" << 1)),
                                   zoneName()),
        DBException,
        ErrorCodes::ShardKeyNotFound);
    assertNoZoneDoc();
}

TEST_F(AssignKeyRangeToZoneTestFixture, TimeseriesCollMustHaveTimeKeyRangeMinKey) {
    const NamespaceString ns =
        NamespaceString::createNamespaceString_forTest("test.system.buckets.timeseries");
    const std::string_view metaField = "meta"sv;
    const std::string_view timeField = "time"sv;
    const std::string controlTimeField =
        std::string{timeseries::kControlMinFieldNamePrefix} + std::string(timeField);
    const TimeseriesOptions timeseriesOptions(std::string{timeField});
    CollectionType shardedCollection(ns,
                                     OID::gen(),
                                     Timestamp(1, 1),
                                     Date_t::now(),
                                     UUID::gen(),
                                     BSON(metaField << 1 << controlTimeField << 1));
    TypeCollectionTimeseriesFields timeseriesFields;
    timeseriesFields.setTimeseriesOptions(timeseriesOptions);
    shardedCollection.setTimeseriesFields(timeseriesFields);

    ASSERT_OK(insertToConfigCollection(operationContext(),
                                       NamespaceString::kConfigsvrCollectionsNamespace,
                                       shardedCollection.toBSON()));

    const ChunkRange newRange1(BSON(metaField << 1 << controlTimeField << 1),
                               BSON(metaField << 10 << controlTimeField << 10));
    ASSERT_THROWS_CODE(ShardingCatalogManager::get(operationContext())
                           ->assignKeyRangeToZone(operationContext(), ns, newRange1, zoneName()),
                       DBException,
                       ErrorCodes::InvalidOptions);
    assertNoZoneDoc();

    const ChunkRange newRange2(BSON(metaField << 1 << controlTimeField << 1),
                               BSON(metaField << 10 << controlTimeField << MAXKEY));
    ASSERT_THROWS_CODE(ShardingCatalogManager::get(operationContext())
                           ->assignKeyRangeToZone(operationContext(), ns, newRange2, zoneName()),
                       DBException,
                       ErrorCodes::InvalidOptions);
    assertNoZoneDoc();

    const ChunkRange newRange3(BSON(metaField << 1 << controlTimeField << MINKEY),
                               BSON(metaField << 10 << controlTimeField << 10));
    ASSERT_THROWS_CODE(ShardingCatalogManager::get(operationContext())
                           ->assignKeyRangeToZone(operationContext(), ns, newRange3, zoneName()),
                       DBException,
                       ErrorCodes::InvalidOptions);
    assertNoZoneDoc();

    const ChunkRange newRange4(BSON(metaField << 1 << controlTimeField << MINKEY),
                               BSON(metaField << 10 << controlTimeField << MAXKEY));
    ASSERT_THROWS_CODE(ShardingCatalogManager::get(operationContext())
                           ->assignKeyRangeToZone(operationContext(), ns, newRange4, zoneName()),
                       DBException,
                       ErrorCodes::InvalidOptions);
    assertNoZoneDoc();

    const ChunkRange newRange5(BSON(metaField << 1 << controlTimeField << MINKEY),
                               BSON(metaField << 10 << controlTimeField << MINKEY));
    ShardingCatalogManager::get(operationContext())
        ->assignKeyRangeToZone(operationContext(), ns, newRange5, zoneName());
    assertOnlyZone(ns, newRange5, zoneName());
}

/**
 * Basic fixture with a one shard with zone, a sharded collection and a zoned key range.
 */
class AssignKeyRangeWithOneRangeFixture : public AssignKeyRangeToZoneTestFixture {
public:
    void setUp() override {
        AssignKeyRangeToZoneTestFixture::setUp();

        ShardingCatalogManager::get(operationContext())
            ->assignKeyRangeToZone(operationContext(), shardedNS(), getExistingRange(), zoneName());
    }

    ChunkRange getExistingRange() {
        return ChunkRange(BSON("x" << 4), BSON("x" << 8));
    }
};


/**
 * new         ZZ
 * existing      ZZZZ
 *           0123456789
 */
TEST_F(AssignKeyRangeWithOneRangeFixture, NewMaxAlignsWithExistingMinShouldSucceed) {
    ShardingCatalogManager::get(operationContext())
        ->assignKeyRangeToZone(operationContext(),
                               shardedNS(),
                               ChunkRange(BSON("x" << 2), BSON("x" << 4)),
                               zoneName());

    {
        auto findStatus = findOneOnConfigCollection(
            operationContext(), TagsType::ConfigNS, BSON("min" << BSON("x" << 2)));
        ASSERT_OK(findStatus);

        auto tagDocStatus = TagsType::fromBSON(findStatus.getValue());
        ASSERT_OK(tagDocStatus.getStatus());

        auto tagDoc = tagDocStatus.getValue();
        ASSERT_EQ(shardedNS(), tagDoc.getNS());
        ASSERT_BSONOBJ_EQ(BSON("x" << 2), tagDoc.getMinKey());
        ASSERT_BSONOBJ_EQ(BSON("x" << 4), tagDoc.getMaxKey());
        ASSERT_EQ(zoneName(), tagDoc.getTag());
    }

    {
        const auto existingRange = getExistingRange();
        auto findStatus = findOneOnConfigCollection(
            operationContext(), TagsType::ConfigNS, BSON("min" << existingRange.getMin()));
        ASSERT_OK(findStatus);

        auto tagDocStatus = TagsType::fromBSON(findStatus.getValue());
        ASSERT_OK(tagDocStatus.getStatus());

        auto tagDoc = tagDocStatus.getValue();
        ASSERT_EQ(shardedNS(), tagDoc.getNS());
        ASSERT_BSONOBJ_EQ(existingRange.getMin(), tagDoc.getMinKey());
        ASSERT_BSONOBJ_EQ(existingRange.getMax(), tagDoc.getMaxKey());
        ASSERT_EQ(zoneName(), tagDoc.getTag());
    }
}

/**
 * new          ZZ
 * existing      ZZZZ
 *           0123456789
 */
TEST_F(AssignKeyRangeWithOneRangeFixture, NewMaxOverlappingExistingShouldFail) {
    ASSERT_THROWS_CODE(ShardingCatalogManager::get(operationContext())
                           ->assignKeyRangeToZone(operationContext(),
                                                  shardedNS(),
                                                  ChunkRange(BSON("x" << 3), BSON("x" << 5)),
                                                  zoneName()),
                       DBException,
                       ErrorCodes::RangeOverlapConflict);

    assertOnlyZone(shardedNS(), getExistingRange(), zoneName());
}

/**
 * new            ZZ
 * existing      ZZZZ
 *           0123456789
 */
TEST_F(AssignKeyRangeWithOneRangeFixture, NewRangeOverlappingInsideExistingShouldFail) {
    ASSERT_THROWS_CODE(ShardingCatalogManager::get(operationContext())
                           ->assignKeyRangeToZone(operationContext(),
                                                  shardedNS(),
                                                  ChunkRange(BSON("x" << 5), BSON("x" << 7)),
                                                  zoneName()),
                       DBException,
                       ErrorCodes::RangeOverlapConflict);

    assertOnlyZone(shardedNS(), getExistingRange(), zoneName());
}

/**
 * new            ZZ
 * existing      ZZZZ
 *           0123456789
 */
TEST_F(AssignKeyRangeWithOneRangeFixture, NewRangeOverlappingWithDifferentNSShouldSucceed) {
    CollectionType shardedCollection(NamespaceString::createNamespaceString_forTest("other.coll"),
                                     OID::gen(),
                                     Timestamp(1, 1),
                                     Date_t::now(),
                                     UUID::gen(),
                                     BSON("x" << 1));

    ASSERT_OK(insertToConfigCollection(operationContext(),
                                       NamespaceString::kConfigsvrCollectionsNamespace,
                                       shardedCollection.toBSON()));

    ShardingCatalogManager::get(operationContext())
        ->assignKeyRangeToZone(operationContext(),
                               shardedCollection.getNss(),
                               ChunkRange(BSON("x" << 5), BSON("x" << 7)),
                               zoneName());

    {
        const auto existingRange = getExistingRange();
        auto findStatus = findOneOnConfigCollection(
            operationContext(), TagsType::ConfigNS, BSON("min" << existingRange.getMin()));
        ASSERT_OK(findStatus);

        auto tagDocStatus = TagsType::fromBSON(findStatus.getValue());
        ASSERT_OK(tagDocStatus.getStatus());

        auto tagDoc = tagDocStatus.getValue();
        ASSERT_EQ(shardedNS(), tagDoc.getNS());
        ASSERT_BSONOBJ_EQ(existingRange.getMin(), tagDoc.getMinKey());
        ASSERT_BSONOBJ_EQ(existingRange.getMax(), tagDoc.getMaxKey());
        ASSERT_EQ(zoneName(), tagDoc.getTag());
    }
    {
        auto findStatus = findOneOnConfigCollection(
            operationContext(), TagsType::ConfigNS, BSON("min" << BSON("x" << 5)));
        ASSERT_OK(findStatus);

        auto tagDocStatus = TagsType::fromBSON(findStatus.getValue());
        ASSERT_OK(tagDocStatus.getStatus());

        auto tagDoc = tagDocStatus.getValue();
        ASSERT_EQ(shardedCollection.getNss(), tagDoc.getNS());
        ASSERT_BSONOBJ_EQ(BSON("x" << 5), tagDoc.getMinKey());
        ASSERT_BSONOBJ_EQ(BSON("x" << 7), tagDoc.getMaxKey());
        ASSERT_EQ(zoneName(), tagDoc.getTag());
    }
}

/**
 * new           ZZZZ
 * existing      ZZZZ
 *           0123456789
 */
TEST_F(AssignKeyRangeWithOneRangeFixture, NewRangeEquivalentToExistingOneShouldBeNoOp) {
    ShardingCatalogManager::get(operationContext())
        ->assignKeyRangeToZone(operationContext(), shardedNS(), getExistingRange(), zoneName());

    assertOnlyZone(shardedNS(), getExistingRange(), zoneName());
}

/**
 * new           YYYY
 * existing      ZZZZ
 *           0123456789
 */
TEST_F(AssignKeyRangeWithOneRangeFixture,
       NewRangeEquivalentToExistingOneWithDifferentZoneShouldFail) {
    ShardType shard;
    shard.setName("b");
    shard.setHost("b:1234");
    shard.setTags({"y"});

    ASSERT_OK(insertToConfigCollection(
        operationContext(), NamespaceString::kConfigsvrShardsNamespace, shard.toBSON()));

    ASSERT_THROWS_CODE(
        ShardingCatalogManager::get(operationContext())
            ->assignKeyRangeToZone(operationContext(), shardedNS(), getExistingRange(), "y"),
        DBException,
        ErrorCodes::RangeOverlapConflict);

    assertOnlyZone(shardedNS(), getExistingRange(), zoneName());
}

/**
 * new              ZZ
 * existing      ZZZZ
 *           0123456789
 */
TEST_F(AssignKeyRangeWithOneRangeFixture, NewMinOverlappingExistingShouldFail) {
    ASSERT_THROWS_CODE(ShardingCatalogManager::get(operationContext())
                           ->assignKeyRangeToZone(operationContext(),
                                                  shardedNS(),
                                                  ChunkRange(BSON("x" << 7), BSON("x" << 9)),
                                                  zoneName()),
                       DBException,
                       ErrorCodes::RangeOverlapConflict);

    assertOnlyZone(shardedNS(), getExistingRange(), zoneName());
}

/**
 * new               ZZ
 * existing      ZZZZ
 *           0123456789
 */
TEST_F(AssignKeyRangeWithOneRangeFixture, NewMinAlignsWithExistingMaxShouldSucceed) {
    ShardingCatalogManager::get(operationContext())
        ->assignKeyRangeToZone(operationContext(),
                               shardedNS(),
                               ChunkRange(BSON("x" << 8), BSON("x" << 10)),
                               zoneName());

    {
        const auto existingRange = getExistingRange();
        auto findStatus = findOneOnConfigCollection(
            operationContext(), TagsType::ConfigNS, BSON("min" << existingRange.getMin()));
        ASSERT_OK(findStatus);

        auto tagDocStatus = TagsType::fromBSON(findStatus.getValue());
        ASSERT_OK(tagDocStatus.getStatus());

        auto tagDoc = tagDocStatus.getValue();
        ASSERT_EQ(shardedNS(), tagDoc.getNS());
        ASSERT_BSONOBJ_EQ(existingRange.getMin(), tagDoc.getMinKey());
        ASSERT_BSONOBJ_EQ(existingRange.getMax(), tagDoc.getMaxKey());
        ASSERT_EQ(zoneName(), tagDoc.getTag());
    }

    {
        auto findStatus = findOneOnConfigCollection(
            operationContext(), TagsType::ConfigNS, BSON("min" << BSON("x" << 8)));
        ASSERT_OK(findStatus);

        auto tagDocStatus = TagsType::fromBSON(findStatus.getValue());
        ASSERT_OK(tagDocStatus.getStatus());

        auto tagDoc = tagDocStatus.getValue();
        ASSERT_EQ(shardedNS(), tagDoc.getNS());
        ASSERT_BSONOBJ_EQ(BSON("x" << 8), tagDoc.getMinKey());
        ASSERT_BSONOBJ_EQ(BSON("x" << 10), tagDoc.getMaxKey());
        ASSERT_EQ(zoneName(), tagDoc.getTag());
    }
}

/**
 * new          ZZZZZZ
 * existing      ZZZZ
 *           0123456789
 */
TEST_F(AssignKeyRangeWithOneRangeFixture, NewRangeIsSuperSetOfExistingShouldFail) {
    ASSERT_THROWS_CODE(ShardingCatalogManager::get(operationContext())
                           ->assignKeyRangeToZone(operationContext(),
                                                  shardedNS(),
                                                  ChunkRange(BSON("x" << 3), BSON("x" << 9)),
                                                  zoneName()),
                       DBException,
                       ErrorCodes::RangeOverlapConflict);

    assertOnlyZone(shardedNS(), getExistingRange(), zoneName());
}

/**
 * new       ZZ
 * existing      ZZZZ
 * existing         ZZZ
 *           0123456789
 */
TEST_F(AssignKeyRangeWithOneRangeFixture, AssignWithExistingOveralpShouldFail) {
    TagsType tagDoc;
    tagDoc.setNS(shardedNS());
    tagDoc.setRange({BSON("x" << 0), BSON("x" << 2)});
    tagDoc.setTag("z");

    ASSERT_OK(insertToConfigCollection(operationContext(), TagsType::ConfigNS, tagDoc.toBSON()));

    ASSERT_THROWS_CODE(ShardingCatalogManager::get(operationContext())
                           ->assignKeyRangeToZone(operationContext(),
                                                  shardedNS(),
                                                  ChunkRange(BSON("x" << 0), BSON("x" << 1)),
                                                  zoneName()),
                       DBException,
                       ErrorCodes::RangeOverlapConflict);
}

TEST_F(AssignKeyRangeWithOneRangeFixture, BasicRemoveKeyRange) {
    ShardingCatalogManager::get(operationContext())
        ->removeKeyRangeFromZone(operationContext(), shardedNS(), getExistingRange());

    assertNoZoneDoc();
}

TEST_F(AssignKeyRangeWithOneRangeFixture, BasicRemoveKeyRangeOnUnshardedColl) {
    ShardingCatalogManager::get(operationContext())
        ->assignKeyRangeToZone(operationContext(), unshardedNS(), getExistingRange(), zoneName());
    ShardingCatalogManager::get(operationContext())
        ->removeKeyRangeFromZone(operationContext(), unshardedNS(), getExistingRange());

    assertNoZoneDocWithNamespace(unshardedNS());
}

TEST_F(AssignKeyRangeWithOneRangeFixture, RemoveWithInvalidMinShardKeyShouldFail) {
    ASSERT_THROWS_CODE(ShardingCatalogManager::get(operationContext())
                           ->removeKeyRangeFromZone(operationContext(),
                                                    shardedNS(),
                                                    ChunkRange(BSON("a" << 0), BSON("x" << 10))),
                       DBException,
                       ErrorCodes::ShardKeyNotFound);

    assertOnlyZone(shardedNS(), getExistingRange(), zoneName());
}

TEST_F(AssignKeyRangeWithOneRangeFixture, RemoveWithInvalidMaxShardKeyShouldFail) {
    ASSERT_THROWS_CODE(ShardingCatalogManager::get(operationContext())
                           ->removeKeyRangeFromZone(operationContext(),
                                                    shardedNS(),
                                                    ChunkRange(BSON("x" << 0), BSON("y" << 10))),
                       DBException,
                       ErrorCodes::ShardKeyNotFound);

    assertOnlyZone(shardedNS(), getExistingRange(), zoneName());
}

TEST_F(AssignKeyRangeWithOneRangeFixture, RemoveWithPartialMinPrefixShouldRemoveRange) {
    NamespaceString ns = NamespaceString::createNamespaceString_forTest("compound.shard");
    CollectionType shardedCollection(
        ns, OID::gen(), Timestamp(1, 1), Date_t::now(), UUID::gen(), BSON("x" << 1 << "y" << 1));

    ASSERT_OK(insertToConfigCollection(operationContext(),
                                       NamespaceString::kConfigsvrCollectionsNamespace,
                                       shardedCollection.toBSON()));

    const ChunkRange existingRange(fromjson("{ x: 0, y: { $minKey: 1 }}"),
                                   BSON("x" << 10 << "y" << 10));
    ShardingCatalogManager::get(operationContext())
        ->assignKeyRangeToZone(operationContext(), ns, existingRange, zoneName());

    ShardingCatalogManager::get(operationContext())
        ->removeKeyRangeFromZone(
            operationContext(), ns, ChunkRange(BSON("x" << 0), BSON("x" << 10 << "y" << 10)));

    // Check that zone range removal targets a shard key in its refined (expanded) state.
    auto findStatus = findOneOnConfigCollection(
        operationContext(), TagsType::ConfigNS, BSON("min" << existingRange.getMin()));
    ASSERT_EQUALS(ErrorCodes::NoMatchingDocument, findStatus);
}

TEST_F(AssignKeyRangeWithOneRangeFixture, RemoveWithPartialMaxPrefixShouldRemoveRange) {
    NamespaceString ns = NamespaceString::createNamespaceString_forTest("compound.shard");
    CollectionType shardedCollection(
        ns, OID::gen(), Timestamp(1, 1), Date_t::now(), UUID::gen(), BSON("x" << 1 << "y" << 1));

    ASSERT_OK(insertToConfigCollection(operationContext(),
                                       NamespaceString::kConfigsvrCollectionsNamespace,
                                       shardedCollection.toBSON()));

    const ChunkRange existingRange(BSON("x" << 0 << "y" << 0),
                                   fromjson("{ x: 10, y: { $minKey: 1 }}"));
    ShardingCatalogManager::get(operationContext())
        ->assignKeyRangeToZone(operationContext(), ns, existingRange, zoneName());

    ShardingCatalogManager::get(operationContext())
        ->removeKeyRangeFromZone(
            operationContext(), ns, ChunkRange(BSON("x" << 0 << "y" << 0), BSON("x" << 10)));

    // Check that zone range removal targets a shard key in its refined (expanded) state.
    auto findStatus = findOneOnConfigCollection(
        operationContext(), TagsType::ConfigNS, BSON("min" << existingRange.getMin()));
    ASSERT_EQUALS(ErrorCodes::NoMatchingDocument, findStatus);
}

TEST_F(AssignKeyRangeToZoneTestFixture, RemoveWithInvalidHashedRangeShouldFail) {
    NamespaceString ns = NamespaceString::createNamespaceString_forTest("hashed.shard");
    CollectionType shardedCollection(
        ns, OID::gen(), Timestamp(1, 1), Date_t::now(), UUID::gen(), BSON("x" << "hashed"));

    ASSERT_OK(insertToConfigCollection(operationContext(),
                                       NamespaceString::kConfigsvrCollectionsNamespace,
                                       shardedCollection.toBSON()));

    const ChunkRange zoneRange(fromjson("{x: NumberLong(0)}"), fromjson("{x: NumberLong(10)}"));
    ShardingCatalogManager::get(operationContext())
        ->assignKeyRangeToZone(operationContext(), ns, zoneRange, zoneName());

    // Non-NumberLong bounds matching no existing range must fail instead of reporting success
    // while leaving the range in place.
    ASSERT_THROWS_CODE(ShardingCatalogManager::get(operationContext())
                           ->removeKeyRangeFromZone(
                               operationContext(), ns, ChunkRange(BSON("x" << 0), BSON("x" << 25))),
                       DBException,
                       ErrorCodes::InvalidOptions);

    assertOnlyZone(ns, zoneRange, zoneName());

    // The range is still removable with valid bounds.
    ShardingCatalogManager::get(operationContext())
        ->removeKeyRangeFromZone(operationContext(), ns, zoneRange);
    assertNoZoneDoc();
}

TEST_F(AssignKeyRangeToZoneTestFixture, RemoveWithInvalidHashedRangeThatExistsShouldSucceed) {
    NamespaceString ns = NamespaceString::createNamespaceString_forTest("hashed.shard");
    CollectionType shardedCollection(
        ns, OID::gen(), Timestamp(1, 1), Date_t::now(), UUID::gen(), BSON("x" << "hashed"));

    ASSERT_OK(insertToConfigCollection(operationContext(),
                                       NamespaceString::kConfigsvrCollectionsNamespace,
                                       shardedCollection.toBSON()));

    // A range with non-NumberLong bounds can only be written directly to config.tags, e.g. by an
    // older version. It must stay removable so the corrupt metadata can be cleaned up.
    TagsType tagDoc;
    tagDoc.setNS(ns);
    tagDoc.setRange({fromjson("{x: 0}"), fromjson("{x: 10}")});
    tagDoc.setTag(zoneName());
    ASSERT_OK(insertToConfigCollection(operationContext(), TagsType::ConfigNS, tagDoc.toBSON()));

    ShardingCatalogManager::get(operationContext())
        ->removeKeyRangeFromZone(
            operationContext(), ns, ChunkRange(BSON("x" << 0), BSON("x" << 10)));

    assertNoZoneDoc();
}

}  // namespace
}  // namespace mongo
