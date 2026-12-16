// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

/**
 * Tests for StatsCatalog::getSingleFieldStats() and StatsCatalog::getCompoundFieldStats(), which
 * serve persisted field statistics from <db>.system.stats.fieldStats.
 */

#include "mongo/bson/bsonobj.h"
#include "mongo/db/query/collation/collation_spec.h"
#include "mongo/db/query/collation/collator_interface.h"
#include "mongo/db/query/collation/collator_interface_mock.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats_builder.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats_gen.h"
#include "mongo/db/query/compiler/ce/sampling/sampling_test_utils.h"
#include "mongo/db/query/compiler/stats/stats_cache_loader_impl.h"
#include "mongo/db/query/compiler/stats/stats_catalog.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/future.h"
#include "mongo/util/uuid.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace mongo::ce {
namespace {

class StatsCatalogFieldStatsTest : public SamplingEstimatorTest {
protected:
    static constexpr size_t kCollCard = 500;

    void setUp() override {
        SamplingEstimatorTest::setUp();
        _catalog = std::make_unique<stats::StatsCatalog>(
            getService(), std::make_unique<stats::StatsCacheLoaderImpl>());
        _uuid = UUID::gen();
    }

    void tearDown() override {
        _catalog.reset();
        SamplingEstimatorTest::tearDown();
    }

    NamespaceString statsNss() {
        return NamespaceString::createNamespaceString_forTest(
            _kTestNss.dbName(), NamespaceString::kStatsFieldStatsCollectionName);
    }

    void insertStatsDoc(const BSONObj& doc) {
        const auto status =
            storageInterface()->createCollection(operationContext(), statsNss(), {});
        if (status != ErrorCodes::NamespaceExists) {
            ASSERT_OK(status);
        }
        insertDocuments(statsNss(), {doc});
    }

    static NdvSketch makeSketch(long long ndv) {
        NdvSketch sketch;
        sketch.setNdv(ndv);
        sketch.setRegisters(std::vector<std::uint8_t>(1 << 14));
        sketch.setPrecision(14);
        return sketch;
    }

    static BasicStatistics makeBasicStatistics() {
        BasicStatistics basic;
        basic.setDocumentCount(kCollCard);
        basic.setTrueCount(0);
        basic.setFalseCount(0);
        basic.setNanCount(0);
        basic.setEmptyArrayCount(0);
        basic.setMissingCount(0);
        basic.setNonScalarCount(0);
        basic.setTypeCount({});
        return basic;
    }

    /**
     * Removes the persisted document with the given _id, so that it can be written again.
     */
    void removeStatsDoc(const std::string& id) {
        ASSERT_OK(
            storageInterface()->deleteByFilter(operationContext(), statsNss(), BSON("_id" << id)));
    }

    void persistSingle(const std::string& path,
                       long long ndv,
                       std::int32_t schemaVersion = kFieldStatsSchemaVersion) {
        SingleFieldStatsDoc doc;
        doc.set_id(makeFieldStatsId(_uuid, {path}, nullptr));
        doc.setSchemaVersion(schemaVersion);
        doc.setCollectedAt(Date_t::fromMillisSinceEpoch(42000));
        doc.setCollation(CollationSpec::kSimpleCollation);
        doc.setBasicStatistics(makeBasicStatistics());
        doc.setNdvSketch(makeSketch(ndv));
        McvSketch mcvSketch;
        mcvSketch.setEntries({});
        doc.setMcvSketch(std::move(mcvSketch));
        insertStatsDoc(doc.toBSON());
    }

    void persistCompound(std::vector<std::string> paths,
                         long long baseNdv,
                         boost::optional<size_t> sketchCountOverride = boost::none) {
        std::sort(paths.begin(), paths.end());
        std::vector<NdvSketch> sketches;
        const size_t numSketches = sketchCountOverride.value_or(paths.size() + 2);
        for (size_t i = 0; i < numSketches; ++i) {
            sketches.push_back(makeSketch(baseNdv + static_cast<long long>(i)));
        }
        CompoundFieldStatsDoc doc;
        doc.set_id(makeFieldStatsId(_uuid, paths, nullptr));
        doc.setSchemaVersion(kFieldStatsSchemaVersion);
        doc.setCollectedAt(Date_t::fromMillisSinceEpoch(42000));
        doc.setCollation(CollationSpec::kSimpleCollation);
        doc.setDocumentCount(kCollCard);
        doc.setNdvSketches(std::move(sketches));
        insertStatsDoc(doc.toBSON());
    }

    std::shared_ptr<const SingleFieldStats> getSingle(std::string_view path,
                                                      const CollatorInterface* collator = nullptr) {
        return _catalog->getSingleFieldStats(
            operationContext(), _kTestNss.dbName(), _uuid, path, collator);
    }

    std::shared_ptr<const CompoundFieldStats> getCompound(
        std::vector<std::string_view> paths, const CollatorInterface* collator = nullptr) {
        return _catalog->getCompoundFieldStats(
            operationContext(), _kTestNss.dbName(), _uuid, paths, collator);
    }

    std::unique_ptr<stats::StatsCatalog> _catalog;
    UUID _uuid = UUID::gen();
};

TEST_F(StatsCatalogFieldStatsTest, SingleFieldStatsReturnsPersistedStats) {
    persistSingle("a", 123);
    auto stats = getSingle("a");
    ASSERT_TRUE(stats);
    ASSERT_EQ(stats->ndv, 123.0);
    ASSERT_EQ(stats->totalDocsNum, kCollCard);
    ASSERT_TRUE(stats->mcv.empty());
}

TEST_F(StatsCatalogFieldStatsTest, SingleFieldStatsCacheSeparatesCollations) {
    persistSingle("a", 2);
    const CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kToLowerString);
    SingleFieldStatsBuilder builder({"a"}, _uuid, &collator, 1000);
    builder.accumulate(BSON("a" << "value"));
    insertStatsDoc(builder.getStats().front().toBSON());

    ASSERT_TRUE(getSingle("a"));
    const auto collated = getSingle("a", &collator);
    ASSERT_TRUE(collated);
    ASSERT_EQ(collated->ndv, 1.0);
}

TEST_F(StatsCatalogFieldStatsTest, SingleFieldStatsDistinguishesPaths) {
    persistSingle("a", 10);
    persistSingle("a.b", 20);
    ASSERT_EQ(getSingle("a")->ndv, 10.0);
    ASSERT_EQ(getSingle("a.b")->ndv, 20.0);
}

TEST_F(StatsCatalogFieldStatsTest, SingleFieldStatsMissingReturnsNull) {
    // No stats collection at all.
    ASSERT_FALSE(getSingle("a"));
    // Stats collection exists, but not this path.
    persistSingle("a", 10);
    ASSERT_FALSE(getSingle("b"));
}

TEST_F(StatsCatalogFieldStatsTest, SingleFieldStatsOtherCollectionReturnsNull) {
    persistSingle("a", 10);
    ASSERT_FALSE(_catalog->getSingleFieldStats(
        operationContext(), _kTestNss.dbName(), UUID::gen(), "a", nullptr));
}

TEST_F(StatsCatalogFieldStatsTest, SingleFieldStatsMalformedDocReturnsNull) {
    insertStatsDoc(BSON("_id" << makeFieldStatsId(_uuid, {"a"}, nullptr) << "garbage" << 1));
    ASSERT_FALSE(getSingle("a"));
}

TEST_F(StatsCatalogFieldStatsTest, SingleFieldStatsOtherSchemaVersionReturnsNull) {
    // The _id encodes the current schema version, but the stored field disagrees.
    persistSingle("a", 10, kFieldStatsSchemaVersion + 1);
    ASSERT_FALSE(getSingle("a"));
}

TEST_F(StatsCatalogFieldStatsTest, CompoundFieldStatsReturnsPersistedStats) {
    persistCompound({"a", "b"}, 100);
    auto stats = getCompound({"a", "b"});
    ASSERT_TRUE(stats);
    ASSERT_EQ(stats->totalDocsNum, kCollCard);
    ASSERT_EQ(stats->ndvs.size(), 4u);
    ASSERT_EQ(stats->ndvs[0], 100.0);
    ASSERT_EQ(stats->ndvs[3], 103.0);
}

TEST_F(StatsCatalogFieldStatsTest, CompoundFieldStatsCacheSeparatesCollations) {
    persistCompound({"a", "b"}, 2);
    const CollatorInterfaceMock collator(CollatorInterfaceMock::MockType::kToLowerString);
    CompoundFieldStatsBuilder builder({"a", "b"}, _uuid, &collator);
    builder.accumulate(BSON("a" << "value" << "b" << 1));
    insertStatsDoc(builder.getStats().toBSON());

    ASSERT_TRUE(getCompound({"a", "b"}));
    const auto collated = getCompound({"a", "b"}, &collator);
    ASSERT_TRUE(collated);
    ASSERT_EQ(collated->ndvs.front(), 1.0);
}

TEST_F(StatsCatalogFieldStatsTest, CompoundFieldStatsIsOrderInsensitive) {
    persistCompound({"a", "b", "c"}, 50);
    auto stats = getCompound({"c", "a", "b"});
    ASSERT_TRUE(stats);
    ASSERT_EQ(stats->ndvs.size(), 5u);
}

TEST_F(StatsCatalogFieldStatsTest, CompoundFieldStatsMissingReturnsNull) {
    ASSERT_FALSE(getCompound({"a", "b"}));
    persistCompound({"a", "b"}, 100);
    ASSERT_FALSE(getCompound({"a", "c"}));
}

TEST_F(StatsCatalogFieldStatsTest, CompoundFieldStatsWrongSketchCountReturnsNull) {
    persistCompound({"a", "b"}, 100, /*sketchCountOverride=*/3);
    ASSERT_FALSE(getCompound({"a", "b"}));
}

TEST_F(StatsCatalogFieldStatsTest, SingleFieldStatsAreServedFromCache) {
    persistSingle("a", 10);
    auto first = getSingle("a");
    ASSERT_TRUE(first);

    // Replace the persisted document; the cached entry is still served.
    removeStatsDoc(makeFieldStatsId(_uuid, {"a"}, nullptr));
    persistSingle("a", 99);
    auto second = getSingle("a");
    ASSERT_EQ(second.get(), first.get());
    ASSERT_EQ(second->ndv, 10.0);
}

TEST_F(StatsCatalogFieldStatsTest, InvalidateFieldStatsReloadsSingleFieldStats) {
    persistSingle("a", 10);
    auto stale = getSingle("a");
    ASSERT_EQ(stale->ndv, 10.0);

    removeStatsDoc(makeFieldStatsId(_uuid, {"a"}, nullptr));
    persistSingle("a", 99);
    _catalog->invalidateFieldStats(_uuid);

    ASSERT_EQ(getSingle("a")->ndv, 99.0);
    // Handles obtained before the invalidation stay valid.
    ASSERT_EQ(stale->ndv, 10.0);
}

TEST_F(StatsCatalogFieldStatsTest, InvalidateFieldStatsReloadsCompoundFieldStats) {
    persistCompound({"a", "b"}, 100);
    auto first = getCompound({"a", "b"});
    ASSERT_EQ(first->ndvs[0], 100.0);

    removeStatsDoc(makeFieldStatsId(_uuid, {"a", "b"}, nullptr));
    persistCompound({"a", "b"}, 200);
    ASSERT_EQ(getCompound({"a", "b"}).get(), first.get());

    _catalog->invalidateFieldStats(_uuid);
    ASSERT_EQ(getCompound({"a", "b"})->ndvs[0], 200.0);
}

TEST_F(StatsCatalogFieldStatsTest, InvalidateFieldStatsOnlyAffectsThatCollection) {
    persistSingle("a", 10);
    auto cached = getSingle("a");
    _catalog->invalidateFieldStats(UUID::gen());
    ASSERT_EQ(getSingle("a").get(), cached.get());
}

TEST_F(StatsCatalogFieldStatsTest, CompoundFieldStatsPathOrderSharesCacheEntry) {
    persistCompound({"a", "b"}, 100);
    ASSERT_EQ(getCompound({"a", "b"}).get(), getCompound({"b", "a"}).get());
}

}  // namespace
}  // namespace mongo::ce
