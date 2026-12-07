// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

/**
 * Tests for serving NDV estimates from persisted field statistics (analyze statType "fieldStats")
 * in SamplingEstimatorImpl::estimateNDV(), including all fallbacks to the sample-based estimate.
 */

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/db/index_builds/index_build_test_helpers.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/query/collation/collation_spec.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats_builder.h"
#include "mongo/db/query/compiler/ce/field_stats/field_stats_gen.h"
#include "mongo/db/query/compiler/ce/sampling/sampling_estimator_impl.h"
#include "mongo/db/query/compiler/ce/sampling/sampling_test_utils.h"
#include "mongo/db/query/compiler/physical_model/index_bounds/index_bounds.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/uuid.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace mongo::ce {

class PersistentNDVTest : public SamplingEstimatorTest {
protected:
    static constexpr size_t kCollCard = 500;
    static constexpr size_t kSampleSize = 100;
    // Distinct values of field "a" in the test data; far from the persisted values below, so a
    // test can always tell which path produced an estimate.
    static constexpr int kDataNDV = 7;
    static constexpr long long kPersistedNDV = 123;
    // Fixed collection time so metadata assertions can compare exactly.
    const Date_t kCollectedAt = Date_t::fromMillisSinceEpoch(42000);

    void setUp() override {
        SamplingEstimatorTest::setUp();
        insertTestDocuments();
    }

    void insertTestDocuments() {
        std::vector<BSONObj> docs;
        for (size_t i = 0; i < kCollCard; ++i) {
            docs.push_back(BSON("_id" << static_cast<int>(i) << "a"
                                      << static_cast<int>(i % kDataNDV) << "b"
                                      << static_cast<int>(i)));
        }
        insertDocuments(_kTestNss, std::move(docs));
    }

    CollectionOrViewAcquisition acquireTestCollection() {
        return acquireCollectionOrView(
            operationContext(),
            CollectionOrViewAcquisitionRequest::fromOpCtx(
                operationContext(), _kTestNss, AcquisitionPrerequisites::kRead),
            LockMode::MODE_IS);
    }

    UUID collectionUuid() {
        return acquireTestCollection().getCollectionPtr()->uuid();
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
     * Builds a well-formed single-field document for 'path' of the test collection. A 'ndv' of
     * boost::none leaves out the NDV sketch.
     */
    SingleFieldStatsDoc makeSingleFieldDoc(boost::optional<long long> ndv,
                                           const std::string& path,
                                           const UUID& collUuid) {
        SingleFieldStatsDoc doc;
        doc.set_id(makeFieldStatsId(collUuid, {path}, nullptr));
        doc.setSchemaVersion(kFieldStatsSchemaVersion);
        doc.setCollectedAt(kCollectedAt);
        doc.setCollation(CollationSpec::kSimpleCollation);
        doc.setBasicStatistics(makeBasicStatistics());
        if (ndv) {
            doc.setNdvSketch(makeSketch(*ndv));
        }
        McvSketch mcvSketch;
        mcvSketch.setEntries({});
        doc.setMcvSketch(std::move(mcvSketch));
        return doc;
    }

    /**
     * Persists a well-formed field-stats document for 'path' of the test collection.
     */
    BSONObj makeStatsDoc(long long ndv,
                         const std::string& path = "a",
                         boost::optional<UUID> uuid = boost::none) {
        return makeSingleFieldDoc(ndv, path, uuid.value_or(collectionUuid())).toBSON();
    }

    void persistNDV(long long ndv,
                    const std::string& path = "a",
                    boost::optional<UUID> uuid = boost::none) {
        insertStatsDoc(makeStatsDoc(ndv, path, uuid));
    }

    /**
     * Persists a single-field document for path "a" that has no NDV sketch, which is not usable
     * for an NDV estimate.
     */
    void persistWithoutNdvSketch() {
        insertStatsDoc(makeSingleFieldDoc(boost::none, "a", collectionUuid()).toBSON());
    }

    /**
     * Persists a composite field-stats document over 'paths' whose n+2 sketches carry
     * distinguishable NDVs: 'baseNdv' in the strict tuple sketch and baseNdv + 1 + i in the
     * variant folding the i-th sorted path, followed by baseNdv + n + 1 in the all-match
     * variant, so tests can tell exactly which sketch was served.
     * 'sketchCountOverride' produces a malformed document with that many sketches instead.
     */
    void persistCompositeNDV(std::vector<std::string> paths,
                             long long baseNdv,
                             boost::optional<size_t> sketchCountOverride = boost::none) {
        const UUID collUuid = collectionUuid();
        std::sort(paths.begin(), paths.end());

        std::vector<NdvSketch> sketches;
        const size_t numSketches = sketchCountOverride.value_or(paths.size() + 2);
        for (size_t i = 0; i < numSketches; ++i) {
            sketches.push_back(makeSketch(baseNdv + static_cast<long long>(i)));
        }

        CompoundFieldStatsDoc doc;
        doc.set_id(makeFieldStatsId(collUuid, paths, nullptr));
        doc.setSchemaVersion(kFieldStatsSchemaVersion);
        doc.setCollectedAt(kCollectedAt);
        doc.setCollation(CollationSpec::kSimpleCollation);
        doc.setDocumentCount(kCollCard);
        doc.setNdvSketches(std::move(sketches));
        insertStatsDoc(doc.toBSON());
    }

    /**
     * Runs 'fn' with an estimator over the test collection and a generated sample. The estimator
     * holds references to the collection acquisition, so all three must share the same scope.
     */
    template <typename F>
    void withEstimator(F&& fn) {
        auto coll = acquireTestCollection();
        auto colls = MultipleCollectionAccessor(
            coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

        SamplingEstimatorForTesting estimator(operationContext(),
                                              colls,
                                              _kTestNss,
                                              PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                              kSampleSize,
                                              SamplingCEMethodEnum::kRandom,
                                              /*numChunks=*/boost::none,
                                              makeCardinalityEstimate(kCollCard),
                                              /*customerQueryExpCtx=*/nullptr);
        estimator.generateSample(ce::NoProjection{});
        fn(estimator);
    }

    /**
     * Shorthand for the single-field estimate the tests assert on.
     */
    double estimateForA() {
        double result = 0;
        withEstimator([&](SamplingEstimatorForTesting& estimator) {
            result = estimator.estimateNDV({{.path = "a"}}).toDouble();
        });
        return result;
    }

    unittest::ServerParameterGuard _featureFlag{"featureFlagPersistentStats", true};
    unittest::ServerParameterGuard _knob{"internalQueryEnablePersistentNDVStats", true};
};

TEST_F(PersistentNDVTest, MetadataRecordsServedPaths) {
    persistNDV(kPersistedNDV);
    withEstimator([&](SamplingEstimatorForTesting& estimator) {
        ASSERT_EQ(estimator.getNumPersistedNDVStatsUsed(), 0u);

        // Two calls, one metadata entry: memoized re-reads must not duplicate it.
        estimator.estimateNDV({{.path = "a"}});
        estimator.estimateNDV({{.path = "a"}});
        ASSERT_EQ(estimator.getNumPersistedNDVStatsUsed(), 1u);

        const auto meta = estimator.getPersistedNDVMetadata();
        ASSERT_EQ(meta.size(), 1u);
        ASSERT_EQ(meta.front().sortedFieldPaths, std::vector<std::string>{"a"});
        ASSERT_EQ(meta.front().collectedAt, kCollectedAt);
    });
}

TEST_F(PersistentNDVTest, MetadataIsSortedByFieldPaths) {
    persistNDV(kPersistedNDV, "a");
    persistNDV(kPersistedNDV, "b");
    withEstimator([&](SamplingEstimatorForTesting& estimator) {
        // Request in reverse order; the metadata must come back sorted.
        estimator.estimateNDV({{.path = "b"}});
        estimator.estimateNDV({{.path = "a"}});

        const auto meta = estimator.getPersistedNDVMetadata();
        ASSERT_EQ(meta.size(), 2u);
        ASSERT_EQ(meta[0].sortedFieldPaths, std::vector<std::string>{"a"});
        ASSERT_EQ(meta[1].sortedFieldPaths, std::vector<std::string>{"b"});
    });
}

TEST_F(PersistentNDVTest, MetadataEmptyWithoutServedEstimates) {
    // No persisted statistics: the fallback estimate must not record metadata.
    withEstimator([&](SamplingEstimatorForTesting& estimator) {
        estimator.estimateNDV({{.path = "a"}});
        ASSERT_TRUE(estimator.getPersistedNDVMetadata().empty());
    });
}

TEST_F(PersistentNDVTest, ServesPersistedNDV) {
    persistNDV(kPersistedNDV);
    withEstimator([&](SamplingEstimatorForTesting& estimator) {
        const auto estimate = estimator.estimateNDV({{.path = "a"}});
        ASSERT_EQ(estimate.toDouble(), kPersistedNDV);
        ASSERT_EQ(estimate.source(), cost_based_ranker::EstimationSource::HyperLogLog);
    });
}

TEST_F(PersistentNDVTest, TryEstimateServesPersistedStatsWithoutSampleFallback) {
    persistNDV(kPersistedNDV);
    withEstimator([&](SamplingEstimatorForTesting& estimator) {
        const auto served = estimator.tryEstimateNDVFromPersistentStats({{.path = "a"}});
        ASSERT_TRUE(served.has_value());
        ASSERT_EQ(served->toDouble(), kPersistedNDV);

        // Field "b" has no persisted statistic; unlike estimateNDV(), this must report a miss
        // rather than fall back to the sample.
        ASSERT_FALSE(estimator.tryEstimateNDVFromPersistentStats({{.path = "b"}}).has_value());
    });
}

TEST_F(PersistentNDVTest, FallsBackWhenDisabled) {
    persistNDV(kPersistedNDV);

    {
        unittest::ServerParameterGuard knobOff("internalQueryEnablePersistentNDVStats", false);
        ASSERT_NE(estimateForA(), kPersistedNDV);
    }
    {
        unittest::ServerParameterGuard flagOff("featureFlagPersistentStats", false);
        ASSERT_NE(estimateForA(), kPersistedNDV);
    }
}

TEST_F(PersistentNDVTest, DoesNotServePersistedNDVForHashedCollatedIndex) {
    persistNDV(kPersistedNDV);

    ASSERT_OK(createIndexFromSpec(operationContext(),
                                  _kTestNss.ns_forTest(),
                                  BSON("name" << "a_1" << "key" << BSON("a" << 1) << "v" << 2)));
    ASSERT_OK(createIndexFromSpec(
        operationContext(),
        _kTestNss.ns_forTest(),
        BSON("name" << "a_hashed" << "key" << BSON("a" << "hashed") << "v" << 2)));
    ASSERT_OK(
        createIndexFromSpec(operationContext(),
                            _kTestNss.ns_forTest(),
                            BSON("name" << "a_1_coll" << "key" << BSON("a" << 1) << "collation"
                                        << BSON("locale" << "en" << "strength" << 2) << "v" << 2)));

    auto coll = acquireTestCollection();

    auto regularIndex = makeIndexEntry(operationContext(), coll.getCollectionPtr(), "a_1");
    auto collIndex = makeIndexEntry(operationContext(), coll.getCollectionPtr(), "a_1_coll");
    auto hashedIndex = makeIndexEntry(operationContext(), coll.getCollectionPtr(), "a_hashed");

    withEstimator([&](SamplingEstimatorForTesting& estimator) {
        // Control: uncollated index serves the persisted statistics.
        ASSERT_EQ(estimator.estimateNDV({{.path = "a"}}, boost::none, &regularIndex).toDouble(),
                  kPersistedNDV);

        // Collated index does not use the persisted stats.
        ASSERT_NE(estimator.estimateNDV({{.path = "a"}}, boost::none, &collIndex).toDouble(),
                  kPersistedNDV);

        // Hashed index does not use the persisted stats.
        ASSERT_NE(estimator.estimateNDV({{.path = "a"}}, boost::none, &hashedIndex).toDouble(),
                  kPersistedNDV);

        // Only the control consumed the persisted statistics.
        ASSERT_EQ(estimator.getNumPersistedNDVStatsUsed(), 1u);
    });
}

TEST_F(PersistentNDVTest, DoesNotServePersistedNDVForPartialIndex) {
    persistNDV(kPersistedNDV);
    ASSERT_OK(createIndexFromSpec(operationContext(),
                                  _kTestNss.ns_forTest(),
                                  fromjson("{name: 'regular', key: {a: 1}, v: 2}")));
    ASSERT_OK(createIndexFromSpec(
        operationContext(),
        _kTestNss.ns_forTest(),
        fromjson("{name: 'partial', key: {a: 1}, partialFilterExpression: {a: {$gte: 3}}, v: 2}")));
    auto coll = acquireTestCollection();
    auto entryPartial = makeIndexEntry(operationContext(), coll.getCollectionPtr(), "partial");
    auto entryRegular = makeIndexEntry(operationContext(), coll.getCollectionPtr(), "regular");
    withEstimator([&](SamplingEstimatorForTesting& estimator) {
        ASSERT_NE(estimator.estimateNDV({{.path = "a"}}, boost::none, &entryPartial).toDouble(),
                  kPersistedNDV);
        ASSERT_EQ(estimator.getNumPersistedNDVStatsUsed(), 0u);
        ASSERT_EQ(estimator.estimateNDV({{.path = "a"}}, boost::none, &entryRegular).toDouble(),
                  kPersistedNDV);
        ASSERT_EQ(estimator.getNumPersistedNDVStatsUsed(), 1u);
    });
}

TEST_F(PersistentNDVTest, ServesBothEqualitySemanticsIdentically) {
    // The persisted sketch counts null and missing as distinct values ($expr semantics). Regular
    // equality (null == missing) gets the same number, off by at most one, which the design
    // accepts for single fields. This test pins that both semantics are served from the sketch.
    persistNDV(kPersistedNDV);
    withEstimator([&](SamplingEstimatorForTesting& estimator) {
        ASSERT_EQ(estimator.estimateNDV({{.path = "a", .isExprEq = true}}).toDouble(),
                  kPersistedNDV);
        ASSERT_EQ(estimator.estimateNDV({{.path = "a", .isExprEq = false}}).toDouble(),
                  kPersistedNDV);
    });
}

TEST_F(PersistentNDVTest, FallsBackForMultipleFieldsWithoutCompositeStats) {
    // A single-field statistic must not serve a composite request; without a composite document
    // the lookup misses and the sample answers.
    persistNDV(kPersistedNDV);
    withEstimator([&](SamplingEstimatorForTesting& estimator) {
        ASSERT_NE(estimator.estimateNDV({{.path = "a"}, {.path = "b"}}).toDouble(), kPersistedNDV);
    });
}

TEST_F(PersistentNDVTest, FallsBackWithBounds) {
    persistNDV(kPersistedNDV);
    withEstimator([&](SamplingEstimatorForTesting& estimator) {
        OrderedIntervalList oil("a");
        oil.intervals.push_back(Interval(BSON("" << 0 << "" << 3), true, true));
        const std::vector<OrderedIntervalList> bounds{oil};
        ASSERT_NE(estimator.estimateNDV({{.path = "a"}}, std::span(bounds), /*indexEntry=*/nullptr)
                      .toDouble(),
                  kPersistedNDV);
    });
}

TEST_F(PersistentNDVTest, FallsBackWithoutStatsDoc) {
    // No stats persisted at all: the estimate comes from the sample and is near the real NDV.
    const auto estimate = estimateForA();
    ASSERT_NE(estimate, kPersistedNDV);
    ASSERT_LTE(estimate, kCollCard);
}

TEST_F(PersistentNDVTest, FallsBackForDifferentCollectionUuid) {
    // Statistics persisted for a dropped incarnation of the collection must not be served.
    persistNDV(kPersistedNDV, "a", UUID::gen());
    ASSERT_NE(estimateForA(), kPersistedNDV);
}

TEST_F(PersistentNDVTest, ClampsToCollectionCardinality) {
    persistNDV(10 * kCollCard);
    withEstimator([&](SamplingEstimatorForTesting& estimator) {
        const auto estimate = estimator.estimateNDV({{.path = "a"}});
        ASSERT_EQ(estimate.toDouble(), kCollCard);
        ASSERT_EQ(estimate.source(), cost_based_ranker::EstimationSource::HyperLogLog);
    });
}

TEST_F(PersistentNDVTest, MissingNdvSketchFallsBack) {
    persistWithoutNdvSketch();
    ASSERT_NE(estimateForA(), kPersistedNDV);
}

TEST_F(PersistentNDVTest, NegativeNdvFallsBack) {
    persistNDV(-1);
    const auto estimate = estimateForA();
    ASSERT_GT(estimate, 0);
    ASSERT_LTE(estimate, kCollCard);
}

TEST_F(PersistentNDVTest, MalformedStatsDocFallsBack) {
    // A document with the right _id but the wrong schema must degrade to the sample-based
    // estimate, not fail the query.
    insertStatsDoc(
        BSON("_id" << makeFieldStatsId(collectionUuid(), {"a"}, nullptr) << "garbage" << 1));
    ASSERT_NE(estimateForA(), kPersistedNDV);
}

TEST_F(PersistentNDVTest, InconsistentSchemaVersionFallsBack) {
    // The _id string claims the current schema version; a body disagreeing with it must not be
    // trusted.
    BSONObjBuilder bob;
    bob.append("schemaVersion", 99);
    bob.appendElementsUnique(makeStatsDoc(kPersistedNDV));
    insertStatsDoc(bob.obj());
    ASSERT_NE(estimateForA(), kPersistedNDV);
}

TEST_F(PersistentNDVTest, MissingBasicStatisticsFallsBack) {
    // basicStatistics is required by the schema, so a stored document lacking it fails to parse
    // on the read path and must not be served.
    insertStatsDoc(makeStatsDoc(kPersistedNDV).removeField("basicStatistics"));
    ASSERT_NE(estimateForA(), kPersistedNDV);
}

TEST_F(PersistentNDVTest, MissingMcvSketchIsStillServed) {
    // The MCV sketch is optional and the NDV estimate does not depend on it.
    insertStatsDoc(makeStatsDoc(kPersistedNDV).removeField("mcvSketch"));
    ASSERT_EQ(estimateForA(), kPersistedNDV);
}

// --- Composite NDV (SERVER-131766) ---

// The composite sketch layout persisted by persistCompositeNDV({"a", "b"}, 200):
// sketches[0] = 200 (all strict), sketches[1] = 201 (fold "a"), sketches[2] = 202 (fold "b"),
// sketches[3] = 203 (all-match).
constexpr long long kCompositeBase = 200;

TEST_F(PersistentNDVTest, ServesCompositeStrictVariant) {
    persistCompositeNDV({"a", "b"}, kCompositeBase);
    withEstimator([&](SamplingEstimatorForTesting& estimator) {
        // All fields under $expr semantics select the strict tuple sketch.
        ASSERT_EQ(
            estimator
                .estimateNDV({{.path = "a", .isExprEq = true}, {.path = "b", .isExprEq = true}})
                .toDouble(),
            kCompositeBase);
    });
}

TEST_F(PersistentNDVTest, ServesCompositeStatsWithCollectionDefaultCollation) {
    _kTestNss = NamespaceString::createNamespaceString_forTest(_kTestNss.dbName(), "CollatedColl");
    ASSERT_OK(storageInterface()->createCollection(
        operationContext(), _kTestNss, {.collation = BSON("locale" << "en")}));
    insertTestDocuments();

    const auto doc = [&] {
        const auto collection = acquireTestCollection();
        const auto& collectionPtr = collection.getCollectionPtr();
        const auto* collator = collectionPtr->getDefaultCollator();
        ASSERT_TRUE(collator);
        CompoundFieldStatsBuilder builder({"a", "b"}, collectionPtr->uuid(), collator);
        builder.accumulate(BSON("a" << 1 << "b" << 1));
        return builder.getStats().toBSON();
    }();
    insertStatsDoc(doc);

    withEstimator([](SamplingEstimatorForTesting& estimator) {
        ASSERT_TRUE(estimator.tryEstimateNDVFromPersistentStats({{.path = "a"}, {.path = "b"}}));
    });
}

TEST_F(PersistentNDVTest, ServesCompositeFoldedVariants) {
    persistCompositeNDV({"a", "b"}, kCompositeBase);
    withEstimator([&](SamplingEstimatorForTesting& estimator) {
        // Exactly one regular-eq field selects the variant folding that field.
        ASSERT_EQ(
            estimator
                .estimateNDV({{.path = "a", .isExprEq = false}, {.path = "b", .isExprEq = true}})
                .toDouble(),
            kCompositeBase + 1);
        ASSERT_EQ(
            estimator
                .estimateNDV({{.path = "a", .isExprEq = true}, {.path = "b", .isExprEq = false}})
                .toDouble(),
            kCompositeBase + 2);
        ASSERT_EQ(
            estimator
                .estimateNDV({{.path = "a", .isExprEq = false}, {.path = "b", .isExprEq = false}})
                .toDouble(),
            kCompositeBase + 3);
    });
}

TEST_F(PersistentNDVTest, CompositeRequestsAreOrderInsensitive) {
    persistCompositeNDV({"a", "b"}, kCompositeBase);
    withEstimator([&](SamplingEstimatorForTesting& estimator) {
        // NDV(a, b) == NDV(b, a): both orders hit the same document and variant, and the
        // second call is memoized rather than re-read.
        ASSERT_EQ(
            estimator
                .estimateNDV({{.path = "a", .isExprEq = true}, {.path = "b", .isExprEq = true}})
                .toDouble(),
            kCompositeBase);
        ASSERT_EQ(
            estimator
                .estimateNDV({{.path = "b", .isExprEq = true}, {.path = "a", .isExprEq = true}})
                .toDouble(),
            kCompositeBase);
        ASSERT_EQ(estimator.getNumPersistedNDVStatsUsed(), 1u);
        // The folded variant on the same paths is a separate estimate served from the cached
        // document; the statistic still counts as one used document.
        ASSERT_EQ(
            estimator
                .estimateNDV({{.path = "b", .isExprEq = false}, {.path = "a", .isExprEq = true}})
                .toDouble(),
            kCompositeBase + 2);
        ASSERT_EQ(estimator.getNumPersistedNDVStatsUsed(), 1u);
        ASSERT_EQ(estimator.getPersistedNDVMetadata().size(), 1u);
    });
}

TEST_F(PersistentNDVTest, PathSetsWithEqualConcatenationDoNotCollide) {
    // "a" + "bc" and "ab" + "c" concatenate to the same string; the caches must still treat
    // them as different path sets. Only the first has a persisted statistic.
    persistCompositeNDV({"a", "bc"}, kCompositeBase);
    withEstimator([&](SamplingEstimatorForTesting& estimator) {
        ASSERT_EQ(
            estimator
                .estimateNDV({{.path = "a", .isExprEq = true}, {.path = "bc", .isExprEq = true}})
                .toDouble(),
            kCompositeBase);
        // The other path set must miss, not be served from the ("a", "bc") cache entries.
        const auto estimate =
            estimator
                .estimateNDV({{.path = "ab", .isExprEq = true}, {.path = "c", .isExprEq = true}})
                .toDouble();
        for (long long persisted = kCompositeBase; persisted <= kCompositeBase + 2; ++persisted) {
            ASSERT_NE(estimate, persisted);
        }
        ASSERT_EQ(estimator.getNumPersistedNDVStatsUsed(), 1u);
    });
}

TEST_F(PersistentNDVTest, CompositeFallsBackWhenOnlyTwoOfThreeFieldsFolded) {
    persistCompositeNDV({"a", "b", "c"}, kCompositeBase);
    withEstimator([&](SamplingEstimatorForTesting& estimator) {
        ASSERT_FALSE(
            estimator.tryEstimateNDVFromPersistentStats({{.path = "a", .isExprEq = false},
                                                         {.path = "b", .isExprEq = false},
                                                         {.path = "c", .isExprEq = true}}));
    });
}

TEST_F(PersistentNDVTest, CompositeWrongSketchCountFallsBack) {
    // Two fields require exactly four sketches; a document missing all-match is malformed.
    persistCompositeNDV({"a", "b"}, kCompositeBase, /*sketchCountOverride=*/3);
    withEstimator([&](SamplingEstimatorForTesting& estimator) {
        ASSERT_NE(
            estimator
                .estimateNDV({{.path = "a", .isExprEq = true}, {.path = "b", .isExprEq = true}})
                .toDouble(),
            kCompositeBase);
    });
}

TEST_F(PersistentNDVTest, CompositeMetadataRecordsAllPaths) {
    persistCompositeNDV({"a", "b"}, kCompositeBase);
    withEstimator([&](SamplingEstimatorForTesting& estimator) {
        estimator.estimateNDV({{.path = "b", .isExprEq = true}, {.path = "a", .isExprEq = true}});

        const auto meta = estimator.getPersistedNDVMetadata();
        ASSERT_EQ(meta.size(), 1u);
        ASSERT_EQ(meta.front().sortedFieldPaths, (std::vector<std::string>{"a", "b"}));
        ASSERT_EQ(meta.front().collectedAt, kCollectedAt);
    });
}

TEST_F(PersistentNDVTest, ServesThreeFieldVariants) {
    // persistCompositeNDV({"a", "b", "c"}, base) persists sketches [base .. base + 4]:
    // all-strict first, then one folded variant per sorted field, then all-match.
    persistCompositeNDV({"a", "b", "c"}, kCompositeBase);
    withEstimator([&](SamplingEstimatorForTesting& estimator) {
        ASSERT_EQ(estimator
                      .estimateNDV({{.path = "a", .isExprEq = true},
                                    {.path = "b", .isExprEq = true},
                                    {.path = "c", .isExprEq = true}})
                      .toDouble(),
                  kCompositeBase);
        ASSERT_EQ(estimator
                      .estimateNDV({{.path = "a", .isExprEq = false},
                                    {.path = "b", .isExprEq = true},
                                    {.path = "c", .isExprEq = true}})
                      .toDouble(),
                  kCompositeBase + 1);
        ASSERT_EQ(estimator
                      .estimateNDV({{.path = "a", .isExprEq = true},
                                    {.path = "b", .isExprEq = false},
                                    {.path = "c", .isExprEq = true}})
                      .toDouble(),
                  kCompositeBase + 2);
        ASSERT_EQ(estimator
                      .estimateNDV({{.path = "a", .isExprEq = true},
                                    {.path = "b", .isExprEq = true},
                                    {.path = "c", .isExprEq = false}})
                      .toDouble(),
                  kCompositeBase + 3);
        ASSERT_EQ(estimator
                      .estimateNDV({{.path = "a", .isExprEq = false},
                                    {.path = "b", .isExprEq = false},
                                    {.path = "c", .isExprEq = false}})
                      .toDouble(),
                  kCompositeBase + 4);
    });
}

}  // namespace mongo::ce
