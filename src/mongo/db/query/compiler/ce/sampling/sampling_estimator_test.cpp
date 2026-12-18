// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/sampling/sampling_estimator.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/db/hasher.h"
#include "mongo/db/index_builds/index_build_test_helpers.h"
#include "mongo/db/matcher/expression_leaf.h"
#include "mongo/db/matcher/expression_tree.h"
#include "mongo/db/memory_tracking/operation_memory_usage_tracker.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/query/compiler/ce/persistence/persistent_stats_config_gen.h"
#include "mongo/db/query/compiler/ce/sampling/ce_index_keystring_support.h"
#include "mongo/db/query/compiler/ce/sampling/persistent_sample_loader.h"
#include "mongo/db/query/compiler/ce/sampling/sample_spec.h"
#include "mongo/db/query/compiler/ce/sampling/sampling_estimator_impl.h"
#include "mongo/db/query/compiler/ce/sampling/sampling_test_utils.h"
#include "mongo/db/query/compiler/optimizer/cost_based_ranker/cbr_test_utils.h"
#include "mongo/db/query/compiler/optimizer/cost_based_ranker/estimates.h"
#include "mongo/db/query/compiler/optimizer/index_bounds_builder/index_bounds_builder.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/db/query/plan_yield_policy.h"
#include "mongo/db/query/query_knobs/query_knob_configuration.h"
#include "mongo/db/query/query_knobs/query_knob_configuration_test_util.h"
#include "mongo/db/query/query_settings/query_settings_context_test_util.h"
#include "mongo/db/query/random_utils.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/log_capture.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"

#include <cstdint>
#include <string_view>

namespace mongo::ce {
using namespace std::literals::string_view_literals;

namespace {
// Exercise the public NDV dispatcher on the same index's multikey path, including for scalar
// fixtures whose membership and keys also have a well-defined multikey estimate.
CardinalityEstimate estimateMultikeyNDV(
    const SamplingEstimator& estimator,
    const std::vector<FieldPathAndEqSemantics>& fields,
    boost::optional<std::span<const OrderedIntervalList>> bounds,
    IndexEntry index) {
    index.multikey = true;
    return estimator.estimateNDV(fields, bounds, &index);
}

/**
 * Returns true if 'doc' has an '_id' field and shardHash(_id) % modulus == 0.
 * Mirrors the hash-mod filter used by stride sampling in SamplingEstimatorImpl.
 */
bool idPassesHashModFilter(const BSONObj& doc, int64_t modulus) {
    const auto idElem = doc.getField("_id");
    if (idElem.eoo()) {
        return false;
    }
    const auto hashVal = BSONElementHasher::hash64(idElem, BSONElementHasher::DEFAULT_HASH_SEED);
    return (hashVal % modulus) == 0;
}

/**
 * Returns the '_id' values (0 .. collCard-1) that stride sampling would select when
 * scanning in natural order: documents satisfying shardHash(_id) % modulus == 0, where
 * modulus = max(1, collCard / sampleSize), stopping after 'sampleSize' matches.
 */
std::set<int> expectedHashModSampleIds(size_t collCard, size_t sampleSize) {
    const int64_t modulus = std::max(int64_t{1}, static_cast<int64_t>(collCard / sampleSize));
    std::set<int> expectedIds;
    for (size_t i = 0; i < collCard && expectedIds.size() < sampleSize; ++i) {
        BSONObj doc = BSON("_id" << static_cast<int>(i) << "a" << static_cast<int>(i));
        if (idPassesHashModFilter(doc, modulus)) {
            expectedIds.insert(static_cast<int>(i));
        }
    }
    return expectedIds;
}

}  // namespace

using namespace mongo::cost_based_ranker;

const NamespaceString kTestNss =
    NamespaceString::createNamespaceString_forTest("TestDB", "TestColl");
const size_t kSampleSize = 5;
const int numChunks = 10;
const StringSet includedSampleFields = {"_id", "a", "b", "obj"};

CollectionOrViewAcquisition acquireCollection(OperationContext* opCtx, const NamespaceString& nss) {
    return acquireCollectionOrView(
        opCtx,
        CollectionOrViewAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kWrite),
        LockMode::MODE_IX);
}

void setPersistentStatsConfigForTest(OperationContext* opCtx,
                                     const NamespaceString& nss,
                                     PersistentStatsConfig config) {
    auto acquisition = mongo::acquireCollection(
        opCtx,
        CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kWrite),
        LockMode::MODE_X);
    CollectionWriter writer(opCtx, &acquisition);
    WriteUnitOfWork wuow(opCtx);
    writer.getWritableCollection(opCtx)->setPersistentStatsConfig(opCtx, config);
    wuow.commit();
}

PersistentStatsConfig makePersistentStatsConfig(boost::optional<std::int32_t> sampleSize,
                                                boost::optional<std::int32_t> joinSampleSize) {
    PersistentStatsSamplesConfig samples;
    samples.setSampleSize(sampleSize);
    samples.setJoinSampleSize(joinSampleSize);
    PersistentStatsConfig config;
    config.setSamples(samples);
    return config;
}

TEST_F(SamplingEstimatorTest, RandomSamplingProcess) {
    insertDocuments(kTestNss, createDocuments(10));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  kSampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(10),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(ce::NoProjection{});

    auto sample = samplingEstimator.getSample();
    ASSERT_EQUALS(sample.size(), kSampleSize);
}

TEST_F(SamplingEstimatorTest, PartialIndexEstimates) {
    const std::vector<BSONObj> docs = {fromjson("{_id: 0, a: null, included: true, keep: true}"),
                                       fromjson("{_id: 1, a: 1, included: true, keep: false}"),
                                       fromjson("{_id: 2, a: 2, included: false, keep: true}"),
                                       fromjson("{_id: 3, included: false, keep: true}")};
    insertDocuments(kTestNss, docs);
    ASSERT_OK(createIndexFromSpec(
        operationContext(),
        kTestNss.ns_forTest(),
        fromjson(
            "{name: 'partial', key: {a: 1}, partialFilterExpression: {included: true}, v: 2}")));
    ASSERT_OK(createIndexFromSpec(operationContext(),
                                  kTestNss.ns_forTest(),
                                  fromjson("{name: 'partial_hashed', key: {a: 'hashed'}, "
                                           "partialFilterExpression: {included: true}, v: 2}")));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);
    auto entries = {makeIndexEntry(operationContext(), coll.getCollectionPtr(), "partial"),
                    makeIndexEntry(operationContext(), coll.getCollectionPtr(), "partial_hashed")};
    for (const auto& entry : entries) {
        SamplingEstimatorForTesting estimator(operationContext(),
                                              colls,
                                              kTestNss,
                                              PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                              docs.size(),
                                              SamplingCEMethodEnum::kRandom,
                                              /*numChunks=*/boost::none,
                                              /*collectionCard=*/makeCardinalityEstimate(40),
                                              /*customerQueryExpCtx=*/nullptr);
        estimator.setSampleForTesting(docs);
        IndexBounds bounds;
        bounds.fields.emplace_back("a");
        IndexBoundsBuilder::allValuesForField(BSON("a" << 1).firstElement(), &bounds.fields.back());
        const auto residualBson = fromjson("{keep: true}");
        auto residual = parse(residualBson);
        auto noMatchBounds = bounds;
        noMatchBounds.fields[0].intervals = {IndexBoundsBuilder::makePointInterval(999.0)};
        const auto noMatchOils = std::span<const OrderedIntervalList>(noMatchBounds.fields);

        // The sample has 2/4 docs included in the index.
        const double indexCard = 20;
        ASSERT_EQ(estimator.estimateKeysScanned(bounds, entry).toDouble(), indexCard);
        ASSERT_EQ(estimator.estimateRIDs(bounds, nullptr, entry).toDouble(), indexCard);
        // Among those included in the index, 1/2 also satisfies the residual filter.
        ASSERT_EQ(estimator.estimateRIDs(bounds, residual.get(), entry).toDouble(), indexCard / 2);
        // All matching keys are unique, so these trigger the fast path.
        ASSERT_EQ(estimator.estimateNDV({{.path = "a"}}, boost::none, &entry).toDouble(),
                  indexCard);
        ASSERT_EQ(estimator
                      .estimateNDV({{.path = "a"}},
                                   std::span<const OrderedIntervalList>(bounds.fields),
                                   &entry)
                      .toDouble(),
                  indexCard);
        ASSERT_EQ(estimateMultikeyNDV(estimator, {{.path = "a"}}, boost::none, entry).toDouble(),
                  indexCard);
        // Membership is nonempty, but these bounds match no keys. In particular, 0 distinct
        // matching keys == 0 matching keys must not trigger the uniqueness fast path.
        ASSERT_EQ(estimator.estimateNDV({{.path = "a"}}, noMatchOils, &entry).toDouble(), 0);
        ASSERT_EQ(estimateMultikeyNDV(estimator, {{.path = "a"}}, noMatchOils, entry).toDouble(),
                  0);

        // No samples matching the index filter.
        estimator.setSampleForTesting({fromjson("{_id: 0, included: false}")});
        ASSERT_EQ(estimator.estimateKeysScanned(bounds, entry).toDouble(), 0);
        ASSERT_EQ(estimator.estimateRIDs(bounds, nullptr, entry).toDouble(), 0);
        ASSERT_EQ(estimator.estimateNDV({{.path = "a"}}, /*bounds=*/boost::none, &entry).toDouble(),
                  0);
        ASSERT_EQ(estimator
                      .estimateNDV({{.path = "a"}},
                                   /*bounds=*/std::span<const OrderedIntervalList>(bounds.fields),
                                   &entry)
                      .toDouble(),
                  0);
        ASSERT_EQ(estimateMultikeyNDV(estimator, {{.path = "a"}}, /*bounds=*/boost::none, entry)
                      .toDouble(),
                  0);
        ASSERT_EQ(
            estimateMultikeyNDV(estimator,
                                {{.path = "a"}},
                                /*bounds=*/std::span<const OrderedIntervalList>(bounds.fields),
                                entry)
                .toDouble(),
            0);

        // These test method-of-moments.
        estimator.setSampleForTesting({fromjson("{_id: 0, a: 0, included: true}"),
                                       fromjson("{_id: 1, a: 0, included: true}")});
        const auto duplicateEstimate =
            estimator.estimateNDV({{.path = "a"}}, boost::none, &entry).toDouble();
        ASSERT_GT(duplicateEstimate, 1);
        ASSERT_LT(duplicateEstimate, 2);
        ASSERT_EQ(duplicateEstimate,
                  estimateMultikeyNDV(estimator, {{.path = "a"}}, boost::none, entry).toDouble());
        ASSERT_EQ(estimator
                      .estimateNDV({{.path = "a"}},
                                   std::span<const OrderedIntervalList>(bounds.fields),
                                   &entry)
                      .toDouble(),
                  duplicateEstimate);
    }
}

TEST(SamplingSample, UniqueDocCountUsesFullUnfilteredSample) {
    const auto repeated = fromjson("{_id:1,a:10,included:true}");
    auto sample = Sample::makeOnTheFly(
        {repeated, repeated, fromjson("{_id:2,a:20}"), fromjson("{_id:3,a:30,included:true}")},
        SamplingTechniqueEnum::kRandom);
    auto partial = buildSimpleIndexEntry({"a"});
    ExistsMatchExpression filter("included"sv);
    partial.filterExpr = &filter;

    ASSERT_EQ(sample.uniqueDocCount(), 3u);
    ASSERT_EQ(sample.getSampleForIndex(&partial).size(), 3u);
    ASSERT_EQ(countUniqueDocuments(sample.getSampleForIndex(&partial)), 2u);
    ASSERT_EQ(sample.uniqueDocCount(), 3u);
    ASSERT_EQ(sample.getSampleForIndex(&partial).size(), 3u);
}

TEST_F(SamplingEstimatorTest, HashModStrideSampling) {
    const size_t collCard = 10;
    const size_t sampleSize = 5;
    insertDocuments(kTestNss, createDocuments(collCard));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    unittest::ServerParameterGuard stridesKnob("internalQuerySamplingByStrides", true);

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  sampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(collCard),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(ce::NoProjection{});

    const auto expectedIds = expectedHashModSampleIds(collCard, sampleSize);
    const auto sample = samplingEstimator.getSample();
    ASSERT_LTE(sample.size(), sampleSize);
    ASSERT_EQUALS(sample.size(), std::min(sampleSize, expectedIds.size()));

    std::set<int> actualIds;
    for (const auto& doc : sample) {
        ASSERT(idPassesHashModFilter(
            doc, std::max(int64_t{1}, static_cast<int64_t>(collCard / sampleSize))));
        actualIds.insert(doc.getField("_id").numberInt());
    }
    ASSERT_EQUALS(actualIds, expectedIds);
}

TEST_F(SamplingEstimatorTest, HashModStrideSamplingSmallCollection) {
    const size_t collCard = 10;
    const size_t sampleSize = 20;
    insertDocuments(kTestNss, createDocuments(collCard));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    unittest::ServerParameterGuard stridesKnob("internalQuerySamplingByStrides", true);

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  sampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(collCard),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(ce::NoProjection{});

    ASSERT_EQUALS(samplingEstimator.getSample().size(), collCard);
}

TEST_F(SamplingEstimatorTest, HashModStrideSamplingWithProjection) {
    const size_t collCard = 10;
    const size_t sampleSize = 5;
    insertDocuments(kTestNss, createDocuments(collCard));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    unittest::ServerParameterGuard stridesKnob("internalQuerySamplingByStrides", true);

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  sampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(collCard),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(includedSampleFields);

    const auto expectedIds = expectedHashModSampleIds(collCard, sampleSize);
    const auto sample = samplingEstimator.getSample();
    ASSERT_LTE(sample.size(), sampleSize);
    ASSERT_EQUALS(sample.size(), std::min(sampleSize, expectedIds.size()));

    std::set<int> actualIds;
    for (const auto& doc : sample) {
        ASSERT_EQUALS(doc.getFieldNames<std::set<std::string>>(),
                      std::set(includedSampleFields.begin(), includedSampleFields.end()));
        ASSERT_TRUE(doc.getObjectField("obj").hasField("nil"));
        ASSERT(idPassesHashModFilter(
            doc, std::max(int64_t{1}, static_cast<int64_t>(collCard / sampleSize))));
        actualIds.insert(doc.getField("_id").numberInt());
    }
    ASSERT_EQUALS(actualIds, expectedIds);
}

TEST_F(SamplingEstimatorTest, RandomSamplingProcessWithProjection) {
    insertDocuments(kTestNss, createDocuments(10));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  kSampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(10),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(includedSampleFields);

    auto sample = samplingEstimator.getSample();
    ASSERT_EQUALS(sample.size(), kSampleSize);

    for (auto& doc : sample) {
        ASSERT_EQUALS(doc.getFieldNames<std::set<std::string>>(),
                      std::set(includedSampleFields.begin(), includedSampleFields.end()));
        // Check that we correctly included the sub-document fields.
        ASSERT_TRUE(doc.getObjectField("obj").hasField("nil"));
    }
}

TEST_F(SamplingEstimatorTest, ChunkSamplingProcess) {
    insertDocuments(kTestNss, createDocuments(2000));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    auto optCtx = operationContext();
    auto testChunkBasedSampling = [&](int chunkNum, int sampleSize) {
        const size_t kChunkSize = (sampleSize + chunkNum - 1) / chunkNum;
        SamplingEstimatorForTesting samplingEstimator(optCtx,
                                                      colls,
                                                      kTestNss,
                                                      PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                      sampleSize,
                                                      SamplingCEMethodEnum::kChunk,
                                                      chunkNum,
                                                      makeCardinalityEstimate(2000),
                                                      /*customerQueryExpCtx=*/nullptr);
        samplingEstimator.generateSample(ce::NoProjection{});

        auto sample = samplingEstimator.getSample();
        bool chunkHitEOF = false;
        auto preId = sample[0].getField("_id").numberInt();
        // Exam all the documents of the sample and make sure documents are chunked. Documents in a
        // same chunk have an incremental int value, the difference of two adjacent documents within
        // a same chunk must be 1.
        for (size_t i = 0, chunkSize = kChunkSize; i < sample.size(); i++) {
            auto id = sample[i].getField("_id").numberInt();
            if (chunkSize != kChunkSize) {
                // Test two adjacent documents are in the same chunk if we are not at the first doc
                // of a new chunk.
                ASSERT_EQUALS(id - preId, 1);
            }
            chunkSize -= 1;
            // Starting a new chunk.
            chunkSize = chunkSize == 0 || id == 1999 ? kChunkSize : chunkSize;
            chunkHitEOF |= (id == 1999);
            preId = id;
        }
        // No chunk hits the end of the collection, the sample should have 'sampleSize' documents.
        if (!chunkHitEOF) {
            ASSERT_EQUALS(sample.size(), sampleSize);
        } else {
            // If any chunk hits EOF, the sample could be smaller than expected.
            ASSERT_LTE(sample.size(), sampleSize);
        }
    };

    // Test the chunk-based sampling method with different number of chunks and sampleSize.
    testChunkBasedSampling(10, 384);
    testChunkBasedSampling(10, 400);
    testChunkBasedSampling(20, 500);
    testChunkBasedSampling(30, 600);
}

TEST_F(SamplingEstimatorTest, ChunkSamplingProcessWithProjection) {
    insertDocuments(kTestNss, createDocuments(2000));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    auto optCtx = operationContext();
    auto testChunkBasedSampling = [&](int chunkNum, int sampleSize) {
        const size_t kChunkSize = (sampleSize + chunkNum - 1) / chunkNum;
        SamplingEstimatorForTesting samplingEstimator(optCtx,
                                                      colls,
                                                      kTestNss,
                                                      PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                      sampleSize,
                                                      SamplingCEMethodEnum::kChunk,
                                                      chunkNum,
                                                      makeCardinalityEstimate(2000),
                                                      /*customerQueryExpCtx=*/nullptr);
        samplingEstimator.generateSample(includedSampleFields);

        auto sample = samplingEstimator.getSample();
        for (auto& doc : sample) {
            ASSERT_EQUALS(doc.getFieldNames<std::set<std::string>>(),
                          std::set(includedSampleFields.begin(), includedSampleFields.end()));
            // Check that we correctly included the sub-document fields.
            ASSERT_TRUE(doc.getObjectField("obj").hasField("nil"));
        }
        bool chunkHitEOF = false;
        auto preId = sample[0].getField("_id").numberInt();
        // Exam all the documents of the sample and make sure documents are chunked. Documents in a
        // same chunk have an incremental int value, the difference of two adjacent documents within
        // a same chunk must be 1.
        for (size_t i = 0, chunkSize = kChunkSize; i < sample.size(); i++) {
            auto id = sample[i].getField("_id").numberInt();
            if (chunkSize != kChunkSize) {
                // Test two adjacent documents are in the same chunk if we are not at the first doc
                // of a new chunk.
                ASSERT_EQUALS(id - preId, 1);
            }
            chunkSize -= 1;
            // Starting a new chunk.
            chunkSize = chunkSize == 0 || id == 1999 ? kChunkSize : chunkSize;
            chunkHitEOF |= (id == 1999);
            preId = id;
        }
        // No chunk hits the end of the collection, the sample should have 'sampleSize' documents.
        if (!chunkHitEOF) {
            ASSERT_EQUALS(sample.size(), sampleSize);
        } else {
            // If any chunk hits EOF, the sample could be smaller than expected.
            ASSERT_LTE(sample.size(), sampleSize);
        }
    };

    // Test the chunk-based sampling method with different number of chunks and sampleSize.
    testChunkBasedSampling(10, 384);
    testChunkBasedSampling(10, 400);
    testChunkBasedSampling(20, 500);
    testChunkBasedSampling(30, 600);
}

TEST_F(SamplingEstimatorTest, FullCollScanSamplingProcess) {
    insertDocuments(kTestNss, createDocuments(50));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    // Require a sample larger than the collection.
    const int sampleSize = 100;
    const int collectionSize = 50;
    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  sampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  boost::none, /* numChunks */
                                                  makeCardinalityEstimate(collectionSize),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(ce::NoProjection{});

    auto sample = samplingEstimator.getSample();
    // The SamplingEstimator should scan the collection and collect all the documents to generate
    // the sample.
    ASSERT_EQUALS(sample.size(), collectionSize);
}

TEST_F(SamplingEstimatorTest, FullCollScanSamplingProcessWithProjection) {
    insertDocuments(kTestNss, createDocuments(50));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    // Require a sample larger than the collection.
    const int sampleSize = 100;
    const int collectionSize = 50;
    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  sampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  boost::none, /* numChunks */
                                                  makeCardinalityEstimate(collectionSize),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(includedSampleFields);

    auto sample = samplingEstimator.getSample();
    // The SamplingEstimator should scan the collection and collect all the documents to generate
    // the sample.
    ASSERT_EQUALS(sample.size(), collectionSize);
    for (auto& doc : sample) {
        ASSERT_EQUALS(doc.getFieldNames<std::set<std::string>>(),
                      std::set(includedSampleFields.begin(), includedSampleFields.end()));
        // Check that we correctly included the sub-document fields.
        ASSERT_TRUE(doc.getObjectField("obj").hasField("nil"));
    }
}

TEST_F(SamplingEstimatorTest, ProjectAllFieldsRandomSampling) {
    insertDocuments(kTestNss, createDocuments(10));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);


    const auto topLevelSampleFieldNames = StringSet{"_id", "a", "b", "nil", "arr", "obj"};
    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  kSampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(10),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(topLevelSampleFieldNames);

    auto sample = samplingEstimator.getSample();
    // The SamplingEstimator should scan the collection and collect all the documents to generate
    // the sample.
    ASSERT_EQUALS(sample.size(), kSampleSize);
    for (auto& doc : sample) {
        ASSERT_EQUALS(doc.getFieldNames<std::set<std::string>>(),
                      std::set(topLevelSampleFieldNames.begin(), topLevelSampleFieldNames.end()));
        // Check that we correctly included the sub-document fields.
        ASSERT_TRUE(doc.getObjectField("obj").hasField("nil"));
    }
}

TEST_F(SamplingEstimatorTest, ProjectOneFieldRandomSampling) {
    insertDocuments(kTestNss, createDocuments(10));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    const auto topLevelSampleFieldNames = StringSet{"a"};

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  kSampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(10),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(topLevelSampleFieldNames);

    auto sample = samplingEstimator.getSample();
    // The SamplingEstimator should scan the collection and collect all the documents to generate
    // the sample.
    ASSERT_EQUALS(sample.size(), kSampleSize);
    for (auto& doc : sample) {
        ASSERT_EQUALS(doc.getFieldNames<std::set<std::string>>(),
                      std::set(topLevelSampleFieldNames.begin(), topLevelSampleFieldNames.end()));
    }
}

TEST_F(SamplingEstimatorTest, NoProjectionRandomSampling) {
    insertDocuments(kTestNss, createDocuments(10));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  kSampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(10),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(ce::NoProjection{});

    auto sample = samplingEstimator.getSample();
    // The SamplingEstimator should scan the collection and collect all the documents to generate
    // the sample.
    ASSERT_EQUALS(sample.size(), kSampleSize);
    for (auto& doc : sample) {
        // The sampled docs will have all fields if an empty vector of field names is used. This is
        // based on the fields generated in createDocuments().
        ASSERT_EQUALS(doc.getFieldNames<std::set<std::string>>().size(), 6);
    }
}

TEST_F(SamplingEstimatorTest, ProjectNonExistentFieldRandomSampling) {
    insertDocuments(kTestNss, createDocuments(10));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    const auto topLevelSampleFieldNames = StringSet{"c"};
    // Project field "c" which does not exist on any documents in the collection.
    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  kSampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(10),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(topLevelSampleFieldNames);

    auto sample = samplingEstimator.getSample();
    // The SamplingEstimator should scan the collection and collect all the documents to generate
    // the sample.
    ASSERT_EQUALS(sample.size(), kSampleSize);
    for (auto& doc : sample) {
        ASSERT_EQUALS(doc.getFieldNames<std::set<std::string>>().size(), 0);
    }
}

TEST_F(SamplingEstimatorTest, DrawANewSample) {
    insertDocuments(kTestNss, createDocuments(10));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    // A sample was generated on construction with size being the pre-determined size.
    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  kSampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(10),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(ce::NoProjection{});

    auto sample = samplingEstimator.getSample();
    ASSERT_EQUALS(sample.size(), kSampleSize);

    // A separate estimator with a different sample size draws a sample of that size.
    SamplingEstimatorForTesting smallerEstimator(operationContext(),
                                                 colls,
                                                 kTestNss,
                                                 PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                 /*requestedSampleSize=*/3,
                                                 SamplingCEMethodEnum::kRandom,
                                                 numChunks,
                                                 makeCardinalityEstimate(10),
                                                 /*customerQueryExpCtx=*/nullptr);
    smallerEstimator.generateSample(ce::NoProjection{});
    auto newSample = smallerEstimator.getSample();
    ASSERT_EQUALS(newSample.size(), 3);
}

TEST_F(SamplingEstimatorTest, CalculateSampleSize) {
    std::map<std::pair<SamplingConfidenceIntervalEnum, double>, size_t> sampleSizes = {
        {std::make_pair(SamplingConfidenceIntervalEnum::k90, 2), 1691},
        {std::make_pair(SamplingConfidenceIntervalEnum::k95, 2), 2401},
        {std::make_pair(SamplingConfidenceIntervalEnum::k99, 2), 4147},
        {std::make_pair(SamplingConfidenceIntervalEnum::k90, 5), 271},
        {std::make_pair(SamplingConfidenceIntervalEnum::k95, 5), 384},
        {std::make_pair(SamplingConfidenceIntervalEnum::k99, 5), 664},
    };
    for (auto& el : sampleSizes) {
        ASSERT_EQUALS(sampleSizeForKnobs(el.first.first, el.first.second), el.second);
    }
}

TEST_F(SamplingEstimatorTest, CalculateSampleSizeOverrideKnobTakesPrecedence) {
    // The override wins over the confidence interval and margin of error knobs.
    ASSERT_EQUALS(sampleSizeForKnobs(SamplingConfidenceIntervalEnum::k95, 5.0, 42), 42);
    ASSERT_EQUALS(sampleSizeForKnobs(SamplingConfidenceIntervalEnum::k90, 1.0, 42), 42);

    // Without the override, the size is derived from those two knobs again.
    ASSERT_EQUALS(sampleSizeForKnobs(SamplingConfidenceIntervalEnum::k95, 5.0), 384);
}

TEST_F(SamplingEstimatorTest, CalculateSampleSizeRespectsQuerySettingsKnobOverrides) {
    const size_t card = 500;
    insertDocuments(kTestNss, createDocuments(card));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);


    // Persistent query settings takes effect even though the global knob value is unchanged.
    query_settings::QuerySettingsGuardForTest settingsGuard{
        operationContext(), fromjson(R"({queryKnobs: {samplingMarginOfError: 2.0}})")};

    auto cq =
        createCanonicalQueryFromMatchExpression(*this, std::make_unique<AndMatchExpression>());
    auto estimator = SamplingEstimatorImpl::makeDefaultSamplingEstimator(
        *cq,
        SamplingEstimatorTest::makeCardinalityEstimate(card),
        PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
        colls);
    // The size reflects k95 with the 2% margin of error from the query settings.
    ASSERT_EQUALS(estimator->getSampleSize(),
                  sampleSizeForKnobs(SamplingConfidenceIntervalEnum::k95, 2.0));
}

TEST_F(SamplingEstimatorTest, CalculateSampleSizeRespectsQuerySettingsSampleSizeOverride) {
    const size_t card = 500;
    insertDocuments(kTestNss, createDocuments(card));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    query_settings::QuerySettingsGuardForTest settingsGuard{
        operationContext(), fromjson(R"({queryKnobs: {samplingSizeOverride: 77}})")};

    auto cq =
        createCanonicalQueryFromMatchExpression(*this, std::make_unique<AndMatchExpression>());
    auto estimator = SamplingEstimatorImpl::makeDefaultSamplingEstimator(
        *cq,
        SamplingEstimatorTest::makeCardinalityEstimate(card),
        PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
        colls);
    ASSERT_EQUALS(estimator->getSampleSize(), 77);
}

TEST_F(SamplingEstimatorTest, CalculateSampleSizePrefersCollectionConfigOverKnobs) {
    const size_t card = 500;
    insertDocuments(kTestNss, createDocuments(card));
    setPersistentStatsConfigForTest(
        operationContext(), kTestNss, makePersistentStatsConfig(/*sampleSize=*/123, boost::none));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    QueryKnobGuardForTest samplingSizeOverrideGuard{
        operationContext(), "internalSamplingSizeOverride", 100};

    auto cq =
        createCanonicalQueryFromMatchExpression(*this, std::make_unique<AndMatchExpression>());
    auto estimator = SamplingEstimatorImpl::makeDefaultSamplingEstimator(
        *cq,
        SamplingEstimatorTest::makeCardinalityEstimate(card),
        PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
        colls);
    ASSERT_EQUALS(estimator->getSampleSize(), 123);
}

TEST_F(SamplingEstimatorTest, CalculateSampleSizeFallsBackToKnobsWithoutCollectionConfig) {
    const size_t card = 500;
    insertDocuments(kTestNss, createDocuments(card));

    // A join sample size alone does not configure the sample size used by CBR.
    setPersistentStatsConfigForTest(operationContext(),
                                    kTestNss,
                                    makePersistentStatsConfig(boost::none, /*joinSampleSize=*/123));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    QueryKnobGuardForTest samplingSizeOverrideGuard{
        operationContext(), "internalSamplingSizeOverride", 100};

    auto cq =
        createCanonicalQueryFromMatchExpression(*this, std::make_unique<AndMatchExpression>());
    auto estimator = SamplingEstimatorImpl::makeDefaultSamplingEstimator(
        *cq,
        SamplingEstimatorTest::makeCardinalityEstimate(card),
        PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
        colls);
    ASSERT_EQUALS(estimator->getSampleSize(), 100);
}

TEST_F(SamplingEstimatorTest, SampleSizeRespectsSampleSizeParamState) {
    const size_t card = 500;
    insertDocuments(kTestNss, createDocuments(card));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    // When 'internalSamplingSizeOverride' is not set and no query settings are applied, the sample
    // size is derived from default confidence interval and margin of error values
    // (k95, 5.0 -> 384).
    const size_t defaultSampleSize =
        ce::calculateSampleSize(QueryKnobConfiguration{query_settings::QuerySettings{}});

    auto cq =
        createCanonicalQueryFromMatchExpression(*this, std::make_unique<AndMatchExpression>());
    auto estimatorDefault = SamplingEstimatorImpl::makeDefaultSamplingEstimator(
        *cq,
        SamplingEstimatorTest::makeCardinalityEstimate(card),
        PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
        colls);
    ASSERT_EQUALS(estimatorDefault->getSampleSize(), defaultSampleSize);

    const int overrideSize = 100;
    QueryKnobGuardForTest samplingSizeOverrideGuard{
        operationContext(), "internalSamplingSizeOverride", overrideSize};

    auto cqOverride =
        createCanonicalQueryFromMatchExpression(*this, std::make_unique<AndMatchExpression>());
    auto estimatorOverride = SamplingEstimatorImpl::makeDefaultSamplingEstimator(
        *cqOverride,
        SamplingEstimatorTest::makeCardinalityEstimate(card),
        PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
        colls);
    ASSERT_EQUALS(estimatorOverride->getSampleSize(), static_cast<size_t>(overrideSize));
}

TEST_F(SamplingEstimatorTest, EstimateCardinality) {
    const size_t card = 4000;
    insertDocuments(kTestNss, createDocuments(card));
    const size_t sampleSize = 400;

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  sampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(card),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(ce::NoProjection{});

    {  // All documents in the collection satisfy the predicate.
        auto operand = BSON("$lt" << 100);
        LTMatchExpression lt("a"sv, operand["$lt"]);
        auto cardinalityEstimate = samplingEstimator.estimateCardinality(&lt);

        CardinalityEstimate expectedEstimate = samplingEstimator.getCollCard();
        ASSERT_TRUE(cardinalityEstimate == expectedEstimate);
    }

    {  // Predicate with 50% selectivity.
        auto operand = BSON("$lt" << 50);
        LTMatchExpression lt("a"sv, operand["$lt"]);
        auto cardinalityEstimate = samplingEstimator.estimateCardinality(&lt);

        samplingEstimator.assertEstimateInConfidenceInterval(cardinalityEstimate, 0.5 * card);
    }

    {  // Predicate with 20% selectivity.
        auto operand = BSON("$gte" << 80);
        GTEMatchExpression gte("a"sv, operand["$gte"]);
        auto cardinalityEstimate = samplingEstimator.estimateCardinality(&gte);

        samplingEstimator.assertEstimateInConfidenceInterval(cardinalityEstimate, 0.2 * card);
    }

    {  // Equality predicate with 10% selectivity.
        auto operand = BSON("$eq" << 5);
        EqualityMatchExpression eq("b"sv, operand["$eq"]);
        auto cardinalityEstimate = samplingEstimator.estimateCardinality(&eq);

        samplingEstimator.assertEstimateInConfidenceInterval(cardinalityEstimate, 0.1 * card);
    }
}

TEST_F(SamplingEstimatorTest, EstimateCardinalityWithProjection) {
    const size_t card = 4000;
    insertDocuments(kTestNss, createDocuments(card));
    const size_t sampleSize = 400;

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  sampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(card),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(ce::NoProjection{});

    SamplingEstimatorForTesting samplingEstimatorWithProjection(
        operationContext(),
        colls,
        kTestNss,
        PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
        sampleSize,
        SamplingCEMethodEnum::kRandom,
        numChunks,
        makeCardinalityEstimate(card),
        /*customerQueryExpCtx=*/nullptr);
    samplingEstimatorWithProjection.generateSample(StringSet{"a", "b"});

    {  // All documents in the collection satisfy the predicate.
        auto operand = BSON("$lt" << 100);
        LTMatchExpression lt("a"sv, operand["$lt"]);
        auto cardinalityEstimate = samplingEstimator.estimateCardinality(&lt);
        auto cardinalityEstimateWithProjection =
            samplingEstimatorWithProjection.estimateCardinality(&lt);

        CardinalityEstimate expectedEstimate = samplingEstimator.getCollCard();
        ASSERT_TRUE(cardinalityEstimate == expectedEstimate);
        ASSERT_TRUE(cardinalityEstimate == cardinalityEstimateWithProjection);
    }

    {  // Predicate with 50% selectivity.
        auto operand = BSON("$lt" << 50);
        LTMatchExpression lt("a"sv, operand["$lt"]);
        auto cardinalityEstimate = samplingEstimator.estimateCardinality(&lt);
        auto cardinalityEstimateWithProjection =
            samplingEstimatorWithProjection.estimateCardinality(&lt);

        samplingEstimator.assertEstimateInConfidenceInterval(cardinalityEstimate, 0.5 * card);
        samplingEstimator.assertEstimateInConfidenceInterval(cardinalityEstimateWithProjection,
                                                             0.5 * card);
    }

    {  // Predicate with 20% selectivity.
        auto operand = BSON("$gte" << 80);
        GTEMatchExpression gte("a"sv, operand["$gte"]);
        auto cardinalityEstimate = samplingEstimator.estimateCardinality(&gte);
        auto cardinalityEstimateWithProjection =
            samplingEstimatorWithProjection.estimateCardinality(&gte);

        samplingEstimator.assertEstimateInConfidenceInterval(cardinalityEstimate, 0.2 * card);
        samplingEstimator.assertEstimateInConfidenceInterval(cardinalityEstimateWithProjection,
                                                             0.2 * card);
    }

    {  // Equality predicate with 10% selectivity.
        auto operand = BSON("$eq" << 5);
        EqualityMatchExpression eq("b"sv, operand["$eq"]);
        auto cardinalityEstimate = samplingEstimator.estimateCardinality(&eq);
        auto cardinalityEstimateWithProjection =
            samplingEstimatorWithProjection.estimateCardinality(&eq);

        samplingEstimator.assertEstimateInConfidenceInterval(cardinalityEstimate, 0.1 * card);
        samplingEstimator.assertEstimateInConfidenceInterval(cardinalityEstimateWithProjection,
                                                             0.1 * card);
    }
}

TEST_F(SamplingEstimatorTest, EstimateCardinalityLogicalExpressions) {
    const size_t card = 4000;
    insertDocuments(kTestNss, createDocuments(card));
    const size_t sampleSize = 400;

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  sampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(card),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(ce::NoProjection{});

    {  // Range predicate on "a" with 20% selectivity: a > 40 && a < 60.
        auto operand1 = BSON("$gte" << 40);
        auto operand2 = BSON("$lt" << 60);

        auto pred1 = std::make_unique<GTEMatchExpression>("a"sv, operand1["$gte"]);
        auto pred2 = std::make_unique<LTMatchExpression>("a"sv, operand2["$lt"]);

        auto andExpr = AndMatchExpression{};
        andExpr.add(std::move(pred1));
        andExpr.add(std::move(pred2));

        auto cardinalityEstimate = samplingEstimator.estimateCardinality(&andExpr);
        samplingEstimator.assertEstimateInConfidenceInterval(cardinalityEstimate, 0.2 * card);
    }

    {  // Conjunction of two predicates with ~4% selectivity: a < 40 && b = 5.
        auto operand1 = BSON("$lt" << 40);
        auto operand2 = BSON("$eq" << 5);

        auto pred1 = std::make_unique<LTMatchExpression>("a"sv, operand1["$lt"]);
        auto pred2 = std::make_unique<EqualityMatchExpression>("b"sv, operand2["$eq"]);

        auto andExpr = AndMatchExpression{};
        andExpr.add(std::move(pred1));
        andExpr.add(std::move(pred2));

        auto cardinalityEstimate = samplingEstimator.estimateCardinality(&andExpr);
        samplingEstimator.assertEstimateInConfidenceInterval(cardinalityEstimate, 0.04 * card);
    }

    {  // Disjunction of two predicates with ~28% selectivity: a < 20 || b = 5.
        auto operand1 = BSON("$lt" << 20);
        auto operand2 = BSON("$eq" << 5);

        auto pred1 = std::make_unique<LTMatchExpression>("a"sv, operand1["$lt"]);
        auto pred2 = std::make_unique<EqualityMatchExpression>("b"sv, operand2["$eq"]);

        auto orExpr = OrMatchExpression{};
        orExpr.add(std::move(pred1));
        orExpr.add(std::move(pred2));

        auto cardinalityEstimate = samplingEstimator.estimateCardinality(&orExpr);
        samplingEstimator.assertEstimateInConfidenceInterval(cardinalityEstimate, 0.28 * card);
    }

    {  // Exclusive disjunction of two predicates with ~20% selectivity: b = 3 || b = 5.
        auto operand1 = BSON("$eq" << 3);
        auto operand2 = BSON("$eq" << 5);

        auto pred1 = std::make_unique<EqualityMatchExpression>("b"sv, operand1["$eq"]);
        auto pred2 = std::make_unique<EqualityMatchExpression>("b"sv, operand2["$eq"]);

        auto orExpr = OrMatchExpression{};
        orExpr.add(std::move(pred1));
        orExpr.add(std::move(pred2));

        auto cardinalityEstimate = samplingEstimator.estimateCardinality(&orExpr);
        samplingEstimator.assertEstimateInConfidenceInterval(cardinalityEstimate, 0.20 * card);
    }
}

TEST_F(SamplingEstimatorTest, EstimateCardinalityExistsWithProjection) {
    const size_t card = 50;
    // Create 49 docs
    std::vector<BSONObj> docs = createDocuments(card - 1);
    // Last doc does not have "nil: null" explicitly set.
    docs.push_back(BSON("_id" << 49 << "a" << 1));
    // Force a full collection scan for sample to eliminate randomness in sampling.
    const size_t sampleSize = 100;

    insertDocuments(kTestNss, docs);
    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  sampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(card),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(ce::NoProjection{});
    SamplingEstimatorForTesting samplingEstimatorWithProjection(
        operationContext(),
        colls,
        kTestNss,
        PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
        sampleSize,
        SamplingCEMethodEnum::kRandom,
        numChunks,
        makeCardinalityEstimate(card),
        /*customerQueryExpCtx=*/nullptr);
    samplingEstimatorWithProjection.generateSample(StringSet{"nil"});

    // 1 doc that does not have field "nil".
    auto expectedEstimate = samplingEstimator.getCollCard() - cost_based_ranker::oneCE;

    ExistsMatchExpression exists("nil"sv);

    ASSERT_TRUE(samplingEstimator.estimateCardinality(&exists) == expectedEstimate);
    ASSERT_TRUE(samplingEstimatorWithProjection.estimateCardinality(&exists) == expectedEstimate);
}

TEST_F(SamplingEstimatorTest, EstimateCardinalityByIndexBounds) {
    const size_t card = 4000;
    insertDocuments(kTestNss, createDocuments(card));
    const size_t sampleSize = 400;

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);


    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  sampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(card),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(ce::NoProjection{});

    // Test IndexBounds with single field.
    OrderedIntervalList list("a");
    list.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 0 << "" << 10), BoundInclusion::kIncludeBothStartAndEndKeys));
    list.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 10 << "" << 20), BoundInclusion::kIncludeEndKeyOnly));
    IndexBounds boundsA;
    boundsA.fields.push_back(list);
    auto ce = samplingEstimator.estimateRIDs(boundsA, nullptr, buildSimpleIndexEntry({"a"}));
    samplingEstimator.assertEstimateInConfidenceInterval(ce, 0.2 * card);

    // Test IndexBounds with multiple fields.
    OrderedIntervalList listA("a");
    listA.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 0 << "" << 10), BoundInclusion::kIncludeBothStartAndEndKeys));
    listA.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 10 << "" << 20), BoundInclusion::kIncludeEndKeyOnly));

    OrderedIntervalList listB("b");
    listB.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 0 << "" << 5), BoundInclusion::kIncludeBothStartAndEndKeys));
    IndexBounds boundsAB;
    boundsAB.fields.push_back(listA);
    boundsAB.fields.push_back(listB);
    ce = samplingEstimator.estimateRIDs(boundsAB, nullptr, buildSimpleIndexEntry({"a"}));
    samplingEstimator.assertEstimateInConfidenceInterval(ce, 0.5 * 0.2 * card);

    // Test "allValues" IndexBounds.
    OrderedIntervalList listNil("nil");
    listNil.intervals.push_back(IndexBoundsBuilder::allValues());
    IndexBounds allValuesBounds;
    allValuesBounds.fields.push_back(listNil);
    ce = samplingEstimator.estimateRIDs(allValuesBounds, nullptr, buildSimpleIndexEntry({"a"}));
    samplingEstimator.assertEstimateInConfidenceInterval(ce, 1.0 * card);

    // Test null value.
    listNil.intervals.clear();
    listNil.intervals.push_back(IndexBoundsBuilder::kNullPointInterval);
    IndexBounds nullPointBounds;
    nullPointBounds.fields.push_back(listNil);
    ce = samplingEstimator.estimateRIDs(nullPointBounds, nullptr, buildSimpleIndexEntry({"a"}));
    samplingEstimator.assertEstimateInConfidenceInterval(ce, 1.0 * card);

    // Test missing dotted path field.
    nullPointBounds.fields[0].name = "obj.missing";
    ce = samplingEstimator.estimateRIDs(nullPointBounds, nullptr, buildSimpleIndexEntry({"a"}));
    // In terms of a non-sparse index, documents that have missing field are still indexed by a null
    // key.
    samplingEstimator.assertEstimateInConfidenceInterval(ce, 1.0 * card);

    // Test dotted path field with null value.
    nullPointBounds.fields[0].name = "obj.nil";
    ce = samplingEstimator.estimateRIDs(nullPointBounds, nullptr, buildSimpleIndexEntry({"a"}));
    samplingEstimator.assertEstimateInConfidenceInterval(ce, 1.0 * card);

    // Test batch process of multiple IndexBounds.
    std::vector<const IndexBounds*> boundslist;
    boundslist.push_back(&boundsA);
    boundslist.push_back(&boundsAB);
    boundslist.push_back(&nullPointBounds);
    std::vector<const MatchExpression*> expressions(3, nullptr);
    auto estimates =
        samplingEstimator.estimateRIDs(boundslist, expressions, buildSimpleIndexEntry({"a"}));
    ASSERT_EQUALS(estimates.size(), 3);
    samplingEstimator.assertEstimateInConfidenceInterval(estimates[0], 0.2 * card);
    samplingEstimator.assertEstimateInConfidenceInterval(estimates[1], 0.5 * 0.2 * card);
    samplingEstimator.assertEstimateInConfidenceInterval(estimates[2], 1.0 * card);
}

TEST_F(SamplingEstimatorTest, EstimateIndexKeysScanned) {
    const size_t card = 5000;
    insertDocuments(kTestNss, createDocuments(card));
    const size_t sampleSize = 500;

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);


    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  sampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(card),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(ce::NoProjection{});
    // Test IndexBounds with single field.
    OrderedIntervalList list("arr");
    list.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 0 << "" << 30), BoundInclusion::kIncludeBothStartAndEndKeys));
    IndexBounds boundsA;
    boundsA.fields.push_back(list);
    auto ce = samplingEstimator.estimateKeysScanned(boundsA, buildSimpleIndexEntry({"a"}));
    samplingEstimator.assertEstimateInConfidenceInterval(ce, 3 * card);

    // Test IndexBounds with multiple fields.
    OrderedIntervalList listA("a");
    listA.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 0 << "" << 10), BoundInclusion::kIncludeBothStartAndEndKeys));
    listA.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 10 << "" << 20), BoundInclusion::kIncludeEndKeyOnly));

    OrderedIntervalList listArr("arr");
    listArr.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 0 << "" << 30), BoundInclusion::kIncludeBothStartAndEndKeys));
    IndexBounds boundsAArr;
    boundsAArr.fields.push_back(listA);
    boundsAArr.fields.push_back(listArr);
    ce = samplingEstimator.estimateKeysScanned(boundsAArr, buildSimpleIndexEntry({"a"}));
    samplingEstimator.assertEstimateInConfidenceInterval(ce, 3 * 0.2 * card);

    // Test batch process of index keys scanned estimate.
    std::vector<const IndexBounds*> boundslist;
    boundslist.push_back(&boundsA);
    boundslist.push_back(&boundsAArr);
    auto estimates =
        samplingEstimator.estimateKeysScanned(boundslist, buildSimpleIndexEntry({"a"}));
    ASSERT_EQUALS(estimates.size(), 2);
    samplingEstimator.assertEstimateInConfidenceInterval(estimates[0], 3 * card);
    samplingEstimator.assertEstimateInConfidenceInterval(estimates[1], 3 * 0.2 * card);
}

TEST_F(SamplingEstimatorTest, NumberKeysMatch) {
    const auto document = BSON("a" << 0 << "b" << 1);
    // Single field index
    ASSERT_EQUALS(numberKeysMatch(makePointIntervalBounds(0, "a"), document), 1);
    ASSERT_EQUALS(numberKeysMatch(makePointIntervalBounds(1, "a"), document), 0);
    // Compound index
    IndexBounds bounds;
    bounds.fields = {OrderedIntervalList("a"), OrderedIntervalList("b")};
    bounds.fields[0].intervals = {IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 0 << "" << 0), BoundInclusion::kIncludeBothStartAndEndKeys)};
    bounds.fields[1].intervals = {IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 1), BoundInclusion::kIncludeBothStartAndEndKeys)};
    // Match case
    ASSERT_EQUALS(numberKeysMatch(bounds, document), 1);
    // Mismatch case
    bounds.fields[0].intervals = {IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 1), BoundInclusion::kIncludeBothStartAndEndKeys)};
    ASSERT_EQUALS(numberKeysMatch(bounds, document), 0);
}

TEST_F(SamplingEstimatorTest, NumberKeysMatchMultiKey) {
    // Just numbers
    {
        const auto document = BSON("a" << BSON_ARRAY(0 << 1 << 0));
        // Ignores duplicate elements
        ASSERT_EQUALS(numberKeysMatch(makePointIntervalBounds(0, "a"), document), 1);
        // 1 is in the list, so must find it
        ASSERT_EQUALS(numberKeysMatch(makePointIntervalBounds(1, "a"), document), 1);
        // Both 0 and 1 are in the list
        IndexBounds bounds = makeRangeIntervalBounds(
            BSON("" << 0 << "" << 1), BoundInclusion::kIncludeBothStartAndEndKeys, "a");
        ASSERT_EQUALS(numberKeysMatch(bounds, document), 2);
        // Same interval returns only one when skipDuplicateMatches is given
        ASSERT_EQUALS(numberKeysMatch(bounds, document, true), 1);
        // 2 is not in the list
        bounds = makePointIntervalBounds(2, "a");
        ASSERT_EQUALS(numberKeysMatch(bounds, document), 0);
        // skipDuplicateMatches does not change the behaviour in this case
        ASSERT_EQUALS(numberKeysMatch(bounds, document, true), 0);
    }

    // Mixed types - numbers and strings
    {
        const auto document = BSON("a" << BSON_ARRAY(0 << "test"));
        ASSERT_EQUALS(numberKeysMatch(makePointIntervalBounds(0, "a"), document), 1);
        ASSERT_EQUALS(numberKeysMatch(makePointIntervalBounds(1, "a"), document), 0);
        IndexBounds bounds;
        OrderedIntervalList oil("a");
        oil.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << "test")));
        bounds.fields.push_back(oil);
        ASSERT_EQUALS(numberKeysMatch(bounds, document), 1);
        bounds.fields[0].intervals[0] = IndexBoundsBuilder::makePointInterval(BSON("" << "foo"));
        ASSERT_EQUALS(numberKeysMatch(bounds, document), 0);
    }

    // Mixed types - numbers and string arrays
    {
        const auto document = BSON("a" << BSON_ARRAY(0 << BSON_ARRAY("test")));
        ASSERT_EQUALS(numberKeysMatch(makePointIntervalBounds(0, "a"), document), 1);
        ASSERT_EQUALS(numberKeysMatch(makePointIntervalBounds(1, "a"), document), 0);
        IndexBounds bounds;
        OrderedIntervalList oil("a");
        oil.intervals.push_back(
            IndexBoundsBuilder::makePointInterval(BSON("" << BSON_ARRAY("test"))));
        bounds.fields.push_back(oil);
        ASSERT_EQUALS(numberKeysMatch(bounds, document), 1);
        bounds.fields[0].intervals[0] = IndexBoundsBuilder::makePointInterval(BSON("" << "test"));
        ASSERT_EQUALS(numberKeysMatch(bounds, document), 0);
    }
}

TEST_F(SamplingEstimatorTest, EstimateCardinalityByIndexBoundsAndMatchExpression) {
    const size_t card = 4000;
    insertDocuments(kTestNss, createDocuments(card));
    const size_t sampleSize = 400;

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);


    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  sampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(card),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(ce::NoProjection{});

    auto operand1 = BSON("$lt" << 20);
    LTMatchExpression lt("a"sv, operand1["$lt"]);

    OrderedIntervalList list("b");
    list.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 0 << "" << 5), BoundInclusion::kIncludeBothStartAndEndKeys));
    IndexBounds boundsB;
    boundsB.fields.push_back(list);

    auto ce = samplingEstimator.estimateRIDs(boundsB, &lt, buildSimpleIndexEntry({"a"}));
    samplingEstimator.assertEstimateInConfidenceInterval(ce, 0.5 * 0.2 * card);

    // Test batch process of multiple IndexBounds and optional MatchExpression.
    OrderedIntervalList listA("a");
    listA.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 0 << "" << 10), BoundInclusion::kIncludeBothStartAndEndKeys));
    listA.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 10 << "" << 20), BoundInclusion::kIncludeEndKeyOnly));
    IndexBounds boundsA;
    boundsA.fields.push_back(listA);
    std::vector<const IndexBounds*> boundslist;
    boundslist.push_back(&boundsA);
    boundslist.push_back(&boundsB);
    std::vector<const MatchExpression*> expressions;
    expressions.push_back(&lt);
    expressions.push_back(nullptr);
    auto estimates =
        samplingEstimator.estimateRIDs(boundslist, expressions, buildSimpleIndexEntry({"a"}));
    ASSERT_EQUALS(estimates.size(), 2);
    samplingEstimator.assertEstimateInConfidenceInterval(estimates[0], 0.2 * card);
    samplingEstimator.assertEstimateInConfidenceInterval(estimates[1], 0.5 * 0.2 * card);
}

TEST_F(SamplingEstimatorTest, MatchElementAgainstIntervals) {
    OrderedIntervalList list("val");
    // Test matching against one single interval.
    list.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 0 << "" << 5), BoundInclusion::kIncludeBothStartAndEndKeys));
    ASSERT_FALSE(SamplingEstimatorForTesting::matches(list, BSON("val" << -1).firstElement()));
    ASSERT_TRUE(SamplingEstimatorForTesting::matches(list, BSON("val" << 3).firstElement()));

    // Test matching against multiple intervals.
    list.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 6 << "" << 10), BoundInclusion::kIncludeStartKeyOnly));
    list.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 10 << "" << 15), BoundInclusion::kIncludeEndKeyOnly));
    ASSERT_FALSE(SamplingEstimatorForTesting::matches(list, BSON("val" << 10).firstElement()));
    // Field names should not be compared.
    ASSERT_TRUE(SamplingEstimatorForTesting::matches(list, BSON("other" << 15).firstElement()));

    // Test empty and NULL field.
    list.intervals.clear();
    list.intervals.push_back(IndexBoundsBuilder::kNullPointInterval);
    ASSERT_FALSE(SamplingEstimatorForTesting::matches(list, BSON("val" << "").firstElement()));
    ASSERT_TRUE(SamplingEstimatorForTesting::matches(list, BSON("val" << BSONNULL).firstElement()));

    list.intervals.push_back(IndexBoundsBuilder::allValues());
    ASSERT_TRUE(SamplingEstimatorForTesting::matches(list, BSON("val" << "").firstElement()));
}

TEST_F(SamplingEstimatorTest, ExtractTopLevelFieldsFromMatchExpressionDottedPath) {
    auto filter = fromjson("{a: 1, b: {c: 2}, b: {c: {d: 3}}}");
    auto expr = parse(filter);
    auto topLevelFields = ce::extractTopLevelFieldsFromMatchExpression(expr.get());
    // Expect only top level fields, a and b to be included.
    std::set<std::string> expectedFields{"a", "b"};

    ASSERT_EQUALS(topLevelFields.fieldNames().size(), expectedFields.size());
    for (const auto& topLevelField : topLevelFields.fieldNames()) {
        ASSERT_TRUE(expectedFields.contains(topLevelField));
    }
}

TEST_F(SamplingEstimatorTest, ExtractTopLevelFieldsFromMatchExpressionRootedOr) {
    auto filter = fromjson("{$or: [{a: 1}, {b: 2}, {c: 3}]}");
    auto expr = parse(filter);
    auto topLevelFields = ce::extractTopLevelFieldsFromMatchExpression(expr.get());

    std::set<std::string> expectedFields{"a", "b", "c"};

    ASSERT_EQUALS(topLevelFields.fieldNames().size(), expectedFields.size());
    for (const auto& topLevelField : topLevelFields.fieldNames()) {
        ASSERT_TRUE(expectedFields.contains(topLevelField));
    }
}

TEST_F(SamplingEstimatorTest, ExtractTopLevelFieldsFromMatchExpressionDuplicateField) {
    auto filter = fromjson("{$or: [{a: 1}, {a: 2}, {a: 3}]}");
    auto expr = parse(filter);
    auto topLevelFields = ce::extractTopLevelFieldsFromMatchExpression(expr.get());

    // Duplicate field names should not be included.
    ASSERT_EQUALS(topLevelFields.fieldNames().size(), 1);
    ASSERT_EQUALS(*topLevelFields.fieldNames().begin(), "a"sv);
}

TEST_F(SamplingEstimatorTest, ExtractTopLevelFieldsFromMatchExpressionNestedAndOr) {
    auto filter = fromjson("{$and: [{$or: [{a: 1}, {$and: [{b: 2}, {c: 3}]}]}, {d: 4}]}");
    auto expr = parse(filter);
    auto topLevelFields = ce::extractTopLevelFieldsFromMatchExpression(expr.get());
    std::set<std::string> expectedFields{"a", "b", "c", "d"};

    ASSERT_EQUALS(topLevelFields.fieldNames().size(), expectedFields.size());
    for (const auto& topLevelField : topLevelFields.fieldNames()) {
        ASSERT_TRUE(expectedFields.contains(topLevelField));
    }
}

TEST_F(SamplingEstimatorTest, ExtractTopLevelFieldsFromMatchExpressionWholeDocument) {
    auto filter = fromjson("{a: 1, $expr: {$eq: [{$type: '$$ROOT'}, 'object']}}");
    auto expr = parse(filter);
    ASSERT_TRUE(ce::extractTopLevelFieldsFromMatchExpression(expr.get()).needsAllFields());
}

TEST(TopLevelSampleFieldsTest, FieldNamesAreKeptUnlessAllFieldsAreNeeded) {
    ce::TopLevelSampleFields fields{StringSet{"a", "b"}};
    ASSERT_FALSE(fields.needsAllFields());
    ASSERT_EQ(fields.fieldNames(), (StringSet{"a", "b"}));

    ASSERT_TRUE(ce::TopLevelSampleFields::allFields().needsAllFields());
}

TEST(TopLevelSampleFieldsTest, MergeUnionsFieldNames) {
    ce::TopLevelSampleFields fields{StringSet{"a", "b"}};
    fields.merge(ce::TopLevelSampleFields{StringSet{"b", "c"}});
    ASSERT_EQ(fields.fieldNames(), (StringSet{"a", "b", "c"}));
}

TEST(TopLevelSampleFieldsTest, MergeNeedsAllFieldsIfEitherSideDoes) {
    ce::TopLevelSampleFields fields{StringSet{"a"}};
    fields.merge(ce::TopLevelSampleFields::allFields());
    ASSERT_TRUE(fields.needsAllFields());
    fields.merge(ce::TopLevelSampleFields{StringSet{"b"}});
    ASSERT_TRUE(fields.needsAllFields());
}

// The number of distinct sampled documents is counted from _id, so a projected sample must carry
// it.
TEST(TopLevelSampleFieldsTest, EnsureIdIncludedAddsIdToProjectedFields) {
    ce::TopLevelSampleFields fields{StringSet{"a", "b"}};
    fields.ensureIdIncluded();
    ASSERT_EQ(fields.fieldNames(), (StringSet{"a", "b", "_id"}));
}

TEST(TopLevelSampleFieldsTest, EnsureIdIncludedIsIdempotent) {
    ce::TopLevelSampleFields fields{StringSet{"a", "_id"}};
    fields.ensureIdIncluded();
    ASSERT_EQ(fields.fieldNames(), (StringSet{"a", "_id"}));
}

// An empty field set is sampled without a projection, which already contains _id. Adding _id here
// would turn it into a projection that drops every other field.
TEST(TopLevelSampleFieldsTest, EnsureIdIncludedLeavesEmptyFieldSetAlone) {
    ce::TopLevelSampleFields fields{StringSet{}};
    fields.ensureIdIncluded();
    ASSERT_FALSE(fields.needsAllFields());
    ASSERT_TRUE(fields.fieldNames().empty());
}

TEST(TopLevelSampleFieldsTest, EnsureIdIncludedLeavesAllFieldsAlone) {
    ce::TopLevelSampleFields fields = ce::TopLevelSampleFields::allFields();
    fields.ensureIdIncluded();
    ASSERT_TRUE(fields.needsAllFields());
}

// Deciding whether _id is needed walks the candidate plans, so callers check this first. Only a
// projected sample that does not already carry _id can be changed; a sample of all fields and an
// unprojected sample both already contain it.
TEST(TopLevelSampleFieldsTest, IsProjectedWithoutId) {
    ASSERT_TRUE((ce::TopLevelSampleFields{StringSet{"a", "b"}}).isProjectedWithoutId());
    ASSERT_FALSE((ce::TopLevelSampleFields{StringSet{"a", "_id"}}).isProjectedWithoutId());
    ASSERT_FALSE((ce::TopLevelSampleFields{StringSet{"_id"}}).isProjectedWithoutId());
    ASSERT_FALSE((ce::TopLevelSampleFields{StringSet{}}).isProjectedWithoutId());
    ASSERT_FALSE(ce::TopLevelSampleFields::allFields().isProjectedWithoutId());
}

TEST(TopLevelSampleFieldsTest, RelevantIndexOutputWritesThroughToFieldNames) {
    ce::TopLevelSampleFields fields{StringSet{"a"}};
    auto out = fields.relevantIndexOutput();
    ASSERT_TRUE(out.has_value());
    out->insert("b");
    ASSERT_EQ(fields.fieldNames(), (StringSet{"a", "b"}));
    ASSERT_FALSE(ce::TopLevelSampleFields::allFields().relevantIndexOutput().has_value());
}

TEST(TopLevelSampleFieldsTest, ToProjectionParamsProjectsOnlyNonEmptyFieldNames) {
    auto projection = ce::TopLevelSampleFields{StringSet{"a", "b"}}.toProjectionParams();
    ASSERT_EQ(std::get<ce::TopLevelFieldsProjection>(projection), (StringSet{"a", "b"}));
    ASSERT_TRUE(std::holds_alternative<ce::NoProjection>(
        ce::TopLevelSampleFields{StringSet{}}.toProjectionParams()));
    ASSERT_TRUE(std::holds_alternative<ce::NoProjection>(
        ce::TopLevelSampleFields::allFields().toProjectionParams()));
}

DEATH_TEST(TopLevelSampleFieldsDeathTest, FieldNamesOfAllFieldsIsInvalid, "13452602") {
    ce::TopLevelSampleFields::allFields().fieldNames();
}

using SamplingEstimatorTestDeathTest = SamplingEstimatorTest;
DEATH_TEST_F(SamplingEstimatorTestDeathTest,
             IndexBoundsAlignedWithMatchExpression,
             "bounds and expressions should have equal size.") {
    insertDocuments(kTestNss, createDocuments(10));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  kSampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(10),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(ce::NoProjection{});

    OrderedIntervalList list("a");
    list.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 0 << "" << 10), BoundInclusion::kIncludeBothStartAndEndKeys));
    IndexBounds boundsA;
    boundsA.fields.push_back(list);

    // There're two IndexBounds but only one MatchExpression, which should hit a tassert.
    std::vector<const IndexBounds*> boundslist;
    boundslist.push_back(&boundsA);
    boundslist.push_back(&boundsA);
    std::vector<const MatchExpression*> expressions(1, nullptr);
    auto estimates =
        samplingEstimator.estimateRIDs(boundslist, expressions, buildSimpleIndexEntry({"a"}));
}

DEATH_TEST_F(SamplingEstimatorTestDeathTest,
             TopLevelSampleFieldNamesContainDottedPath,
             "topLevelSampleFieldNames should not contain a dotted field path") {
    insertDocuments(kTestNss, createDocuments(10));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  kSampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(10),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(StringSet{"a", "b.c"});
}

DEATH_TEST_F(SamplingEstimatorTestDeathTest,
             TopLevelSampleFieldNamesIsEmpty,
             "topLevelSampleFieldNames must be a non-empty set if specified.") {
    insertDocuments(kTestNss, createDocuments(10));

    auto coll = acquireCollection(operationContext(), kTestNss);

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  MultipleCollectionAccessor{coll},
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  kSampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(10),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(StringSet{});
}

DEATH_TEST_F(SamplingEstimatorTestDeathTest,
             SampleDoesNotContainFieldInMatchExpressionEstimateCardinality,
             "MatchExpression contains fields not present in topLevelSampleFieldNames") {
    insertDocuments(kTestNss, createDocuments(10));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  kSampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(10),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(StringSet{"a"});

    auto operand = BSON("$eq" << 5);
    EqualityMatchExpression eq("b"sv, operand["$eq"]);
    samplingEstimator.estimateCardinality(&eq);
}

DEATH_TEST_F(SamplingEstimatorTestDeathTest,
             SampleDoesNotContainFieldInMatchExpressionEstimateRIDs,
             "MatchExpression contains fields not present in topLevelSampleFieldNames") {
    insertDocuments(kTestNss, createDocuments(10));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  kSampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(10),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(StringSet{"a"});
    auto operand = BSON("$eq" << 5);
    EqualityMatchExpression eq("b"sv, operand["$eq"]);
    OrderedIntervalList list("b");
    list.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 0 << "" << 10), BoundInclusion::kIncludeBothStartAndEndKeys));
    list.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 10 << "" << 20), BoundInclusion::kIncludeEndKeyOnly));
    IndexBounds bounds;
    bounds.fields.push_back(list);
    samplingEstimator.estimateRIDs(bounds, &eq, buildSimpleIndexEntry({"a"}));
}

DEATH_TEST_F(SamplingEstimatorTestDeathTest,
             SampleDoesNotContainFieldInIndexBoundsEstimateRIDs,
             "Field in index bounds should be included in the set of sampled fields") {
    insertDocuments(kTestNss, createDocuments(10));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  kSampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(10),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(StringSet{"a", "b"});

    const auto filter = fromjson("{a: 1, b: 2}");
    const auto expr = parse(filter);

    OrderedIntervalList listA("a");
    listA.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 1), BoundInclusion::kIncludeBothStartAndEndKeys));
    OrderedIntervalList listB("b");
    listB.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 2 << "" << 2), BoundInclusion::kIncludeBothStartAndEndKeys));
    // Index bounds contain field c but sample does not.
    OrderedIntervalList listC("c");
    listC.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << MINKEY << "" << MAXKEY), BoundInclusion::kIncludeBothStartAndEndKeys));
    IndexBounds bounds;
    bounds.fields = {listA, listB, listC};
    samplingEstimator.estimateRIDs(bounds, expr.get(), buildSimpleIndexEntry({"a"}));
}

DEATH_TEST_F(SamplingEstimatorTestDeathTest,
             SampleDoesNotContainFieldInIndexBoundsEstimateKeysScanned,
             "Field in index bounds should be included in the set of sampled fields") {
    insertDocuments(kTestNss, createDocuments(10));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  kSampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(10),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(StringSet{"a", "b"});

    const auto filter = fromjson("{a: 1, b: 2}");
    const auto expr = parse(filter);

    OrderedIntervalList listA("a");
    listA.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 1), BoundInclusion::kIncludeBothStartAndEndKeys));
    OrderedIntervalList listB("b");
    listB.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 2 << "" << 2), BoundInclusion::kIncludeBothStartAndEndKeys));
    // Index bounds contain field c but sample does not.
    OrderedIntervalList listC("c");
    listC.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << MINKEY << "" << MAXKEY), BoundInclusion::kIncludeBothStartAndEndKeys));
    IndexBounds bounds;
    bounds.fields = {listA, listB, listC};
    samplingEstimator.estimateKeysScanned(bounds, buildSimpleIndexEntry({"a"}));
}

DEATH_TEST_F(SamplingEstimatorTestDeathTest,
             SampleNotGeneratedEstimateKeysScanned,
             "Sample must be generated before calling") {
    insertDocuments(kTestNss, createDocuments(10));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  kSampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(10),
                                                  /*customerQueryExpCtx=*/nullptr);

    const auto filter = fromjson("{a: 1}");
    const auto expr = parse(filter);
    OrderedIntervalList listA("a");
    listA.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 1), BoundInclusion::kIncludeBothStartAndEndKeys));
    IndexBounds bounds;
    bounds.fields = {listA};
    samplingEstimator.estimateKeysScanned(bounds, buildSimpleIndexEntry({"a"}));
}

DEATH_TEST_F(SamplingEstimatorTestDeathTest,
             SampleNotGeneratedEstimateRIDs,
             "Sample must be generated before calling") {
    insertDocuments(kTestNss, createDocuments(10));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  kSampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(10),
                                                  /*customerQueryExpCtx=*/nullptr);

    const auto filter = fromjson("{a: 1}");
    const auto expr = parse(filter);
    OrderedIntervalList listA("a");
    listA.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 1), BoundInclusion::kIncludeBothStartAndEndKeys));
    IndexBounds bounds;
    bounds.fields = {listA};
    samplingEstimator.estimateRIDs(bounds, expr.get(), buildSimpleIndexEntry({"a"}));
}

DEATH_TEST_F(SamplingEstimatorTestDeathTest,
             SampleNotGeneratedEstimateCardinality,
             "Sample must be generated before calling") {
    insertDocuments(kTestNss, createDocuments(10));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  kSampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(10),
                                                  /*customerQueryExpCtx=*/nullptr);

    const auto filter = fromjson("{a: 1}");
    const auto expr = parse(filter);
    samplingEstimator.estimateCardinality(expr.get());
}

namespace {
std::vector<BSONObj> createDocumentsForNDVTesting(int num) {
    random_utils::PseudoRandomGenerator gen(0);
    std::vector<BSONObj> docs;
    for (int i = 0; i < num; i++) {
        // These fields are uniformly distributed.
        BSONObj obj = BSON("_id" << i << "a" << i % 1000 << "b" << i % 100 << "c" << i % 10 << "d"
                                 << i % 7 << "e" << 1);
        docs.push_back(obj);
    }
    gen.shuffleVector(docs);
    return docs;
}

void assertBetween(CardinalityEstimate actual, double min, double max) {
    ASSERT_GTE(actual.toDouble(), min);
    ASSERT_LTE(actual.toDouble(), max);
}

void makeNDVAssertions(SamplingEstimatorForTesting& estimator, const size_t sampleSize) {
    // For the purposes of safe assertions, we must generate a stable sample.
    unittest::ServerParameterGuard knobController("internalQuerySamplingBySequentialScan", true);
    estimator.generateSample(ce::NoProjection{});

    // We know the true NDV for each of these fields; see 'createDocumentsForNDVTesting' for
    // details. In most of the cases below, we allow for a 20% buffer.
    auto ndvId = estimator.estimateNDV({{.path = "_id"}});
    auto ndvA = estimator.estimateNDV({{.path = "a"}});
    auto ndvB = estimator.estimateNDV({{.path = "b"}});
    auto ndvC = estimator.estimateNDV({{.path = "c"}});
    auto ndvD = estimator.estimateNDV({{.path = "d"}});
    auto ndvE = estimator.estimateNDV({{.path = "e"}});
    auto ndvNonexistent = estimator.estimateNDV({{.path = "nonexistent"}});

    // All unique values; true number is 5000.
    assertBetween(ndvId, 4000, 6000);

    // Some unique values. When the sample size is small (here, 1%-2%), we see a lot of unique
    // values for A and B, causing us to overestimate the true number of unique values.
    if (sampleSize > 100) {
        assertBetween(ndvA, 800, 1200);
        assertBetween(ndvB, 80, 120);
    } else {
        assertBetween(ndvA, 800, 5000);
        assertBetween(ndvB, 80, 200);
    }

    assertBetween(ndvC, 8, 12);
    assertBetween(ndvD, 5.6, 8.4);

    // Single unique value.
    assertBetween(ndvE, .8, 1.2);
    assertBetween(ndvNonexistent, .8, 1.2);

    // Combination of fields.
    auto ndvAB = estimator.estimateNDV({{.path = "a"}, {.path = "b"}});
    auto ndvBC = estimator.estimateNDV({{.path = "b"}, {.path = "c"}});
    auto ndvBD = estimator.estimateNDV({{.path = "b"}, {.path = "d"}});

    // Again: when the sample size is small (here, 1%-2%), we see a lot of unique values for A and
    // B, causing us to overestimate the true number of unique values.
    if (sampleSize > 100) {
        assertBetween(ndvAB, 800, 1200);
        assertBetween(ndvBC, 80, 120);
        assertBetween(ndvBD, 560, 840);
    } else {
        assertBetween(ndvAB, 800, 5000);
        assertBetween(ndvBC, 80, 200);
        assertBetween(ndvBD, 560, 5000);
    }
}
}  // namespace

TEST_F(SamplingEstimatorTest, EstimateNDVForFieldsSampleSizeOnePercent) {
    const size_t card = 5000;
    const size_t sampleSize = 50;
    insertDocuments(kTestNss, createDocumentsForNDVTesting(card));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting estimator(operationContext(),
                                          colls,
                                          kTestNss,
                                          PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                          sampleSize,
                                          SamplingCEMethodEnum::kRandom,
                                          numChunks,
                                          makeCardinalityEstimate(card),
                                          /*customerQueryExpCtx=*/nullptr);
    makeNDVAssertions(estimator, sampleSize);
}

TEST_F(SamplingEstimatorTest, EstimateNDVForFieldsSampleSizeTwoPercent) {
    const size_t card = 5000;
    const size_t sampleSize = 100;
    insertDocuments(kTestNss, createDocumentsForNDVTesting(card));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting estimator(operationContext(),
                                          colls,
                                          kTestNss,
                                          PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                          sampleSize,
                                          SamplingCEMethodEnum::kRandom,
                                          numChunks,
                                          makeCardinalityEstimate(card),
                                          /*customerQueryExpCtx=*/nullptr);
    makeNDVAssertions(estimator, sampleSize);
}

TEST_F(SamplingEstimatorTest, EstimateNDVForFieldsSampleSizeTenPercent) {
    const size_t card = 5000;
    const size_t sampleSize = 500;
    insertDocuments(kTestNss, createDocumentsForNDVTesting(card));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting estimator(operationContext(),
                                          colls,
                                          kTestNss,
                                          PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                          sampleSize,
                                          SamplingCEMethodEnum::kRandom,
                                          numChunks,
                                          makeCardinalityEstimate(card),
                                          /*customerQueryExpCtx=*/nullptr);
    makeNDVAssertions(estimator, sampleSize);
}

TEST_F(SamplingEstimatorTest, EstimateNDVMultiKeyUsesBoundsMatchingPopulation) {
    const std::vector<BSONObj> docs = {
        BSON("_id" << 0 << "a" << BSON_ARRAY(0 << 1 << 10 << 11)),
        BSON("_id" << 1 << "a" << BSON_ARRAY(2 << 3 << 12 << 13)),
    };
    insertDocuments(kTestNss, docs);
    ASSERT_OK(createIndexFromSpec(
        operationContext(), kTestNss.ns_forTest(), fromjson("{name: 'a_1', key: {a: 1}, v: 2}")));
    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);
    const auto bounds = makeRangeIntervalBounds(
        BSON("" << 0 << "" << 3), BoundInclusion::kIncludeBothStartAndEndKeys, "a");
    const auto oils = std::span<const OrderedIntervalList>(bounds.fields);
    const auto noMatchBounds = makePointIntervalBounds(999.0, "a");

    const auto index = makeIndexEntry(operationContext(), coll.getCollectionPtr(), "a_1");
    ASSERT_TRUE(index.multikey);

    {
        const size_t collCard = 100;
        SamplingEstimatorForTesting estimator(operationContext(),
                                              colls,
                                              kTestNss,
                                              PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                              docs.size(),
                                              SamplingCEMethodEnum::kRandom,
                                              boost::none,
                                              makeCardinalityEstimate(collCard),
                                              nullptr);
        estimator.setSampleForTesting(docs);
        // Fast path: all matching keys are unique.
        ASSERT_EQ(estimator.estimateNDV({{.path = "a"}}, boost::none, &index).toDouble(),
                  collCard * 4);
        // Eight unique keys in total, but only four satisfy the bounds.
        ASSERT_EQ(estimator.estimateNDV({{.path = "a"}}, oils, &index).toDouble(), collCard * 2);
        ASSERT_EQ(estimator
                      .estimateNDV({{.path = "a"}},
                                   std::span<const OrderedIntervalList>(noMatchBounds.fields),
                                   &index)
                      .toDouble(),
                  0);
    }

    // Use different collection sizes to test estimate clipping.
    for (const size_t collCard : {2, 100}) {
        SamplingEstimatorForTesting estimator(operationContext(),
                                              colls,
                                              kTestNss,
                                              PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                              docs.size(),
                                              SamplingCEMethodEnum::kRandom,
                                              boost::none,
                                              makeCardinalityEstimate(collCard),
                                              nullptr);

        // There are duplicate matching keys in the sample, so no fast path.
        estimator.setSampleForTesting({BSON("_id" << 0 << "a" << BSON_ARRAY(0 << 1 << 10 << 11)),
                                       BSON("_id" << 1 << "a" << BSON_ARRAY(1 << 2 << 12 << 13))});
        // Three distinct keys among four matching occurrences: NR(3, 4) is about 6.6.
        // Make sure it is capped to the estimated number of matching keys.
        const auto ndv = estimator.estimateNDV({{.path = "a"}}, oils, &index).toDouble();
        if (collCard == 2) {
            const double estimatedNumMatchingKeys = 4 * collCard / 2;
            // NDV is capped because 6.6 > estimatedNumMatchingKeys
            ASSERT_EQ(ndv, estimatedNumMatchingKeys);
        } else {
            // NDV not capped.
            ASSERT_GT(ndv, 6);
            ASSERT_LT(ndv, 7);
        }
    }
}

// Parameterized test: validate that estimateNDV() over a multikey index is consistent with the
// single-key estimate when the array-valued field has elements drawn from a fixed set of unique
// values.
//
// For {a: [v]}: each document produces exactly one index key, so countNDVMultiKey sees
// (totalSampleKeys=sampleSize, uniqueKeys=uniqueValueCount) - identical to countNDV on the scalar
// equivalent.  Both must produce the same NewtonRaphson estimate (ASSERT_EQ).
//
// For {a: [v, v, v, v]}: four identical keys per document inflate totalSampleKeys but not
// uniqueKeys. The NR call receives a different sampleSize but the same sampleNDV, so the result is
// no longer numerically equal to the scalar case, but must still converge to ~= uniqueValueCount.
struct NDVMultiKeyTestParams {
    size_t card;
    size_t sampleSize;
    size_t uniqueValueCount;
};

class EstimateNDVMultiKeyTest : public SamplingEstimatorTest,
                                public ::testing::WithParamInterface<NDVMultiKeyTestParams> {};

TEST_P(EstimateNDVMultiKeyTest, ConsistentWithScalarForSameValueArrays) {
    // Use sequential scan so all estimators draw a deterministic, identically-sized sample.
    unittest::ServerParameterGuard knob("internalQuerySamplingBySequentialScan", true);

    const size_t card = GetParam().card;
    const size_t sampleSize = GetParam().sampleSize;
    const size_t uniqueValueCount = GetParam().uniqueValueCount;

    const auto singleElemNss =
        NamespaceString::createNamespaceString_forTest("TestDB", "SingleElemArray");
    const auto multiElemNss =
        NamespaceString::createNamespaceString_forTest("TestDB", "MultiElemArray");

    // Create and populate all collections before acquiring any locks (lock upgrade is disallowed).
    std::vector<BSONObj> scalarDocs;
    for (int i = 0; i < static_cast<int>(card); i++) {
        scalarDocs.push_back(BSON("_id" << i << "a" << static_cast<int>(i % uniqueValueCount)));
    }
    insertDocuments(_kTestNss, scalarDocs);

    std::vector<BSONObj> singleElemDocs;
    for (int i = 0; i < static_cast<int>(card); i++) {
        int v = static_cast<int>(i % uniqueValueCount);
        singleElemDocs.push_back(BSON("_id" << i << "a" << BSON_ARRAY(v)));
    }
    createCollAndInsertDocuments(operationContext(), singleElemNss, singleElemDocs);

    std::vector<BSONObj> multiElemDocs;
    for (int i = 0; i < static_cast<int>(card); i++) {
        int v = static_cast<int>(i % uniqueValueCount);
        multiElemDocs.push_back(BSON("_id" << i << "a" << BSON_ARRAY(v << v << v << v)));
    }
    createCollAndInsertDocuments(operationContext(), multiElemNss, multiElemDocs);

    auto scalarColl = acquireCollection(operationContext(), _kTestNss);
    auto scalarColls = MultipleCollectionAccessor(
        scalarColl, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    auto singleElemColl = acquireCollection(operationContext(), singleElemNss);
    auto singleElemColls = MultipleCollectionAccessor(
        singleElemColl, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    auto multiElemColl = acquireCollection(operationContext(), multiElemNss);
    auto multiElemColls = MultipleCollectionAccessor(
        multiElemColl, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    // Baseline: scalar field {a: i%n} -> the single-key and multikey estimates must agree.
    SamplingEstimatorForTesting scalarEstimator(operationContext(),
                                                scalarColls,
                                                _kTestNss,
                                                PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                sampleSize,
                                                SamplingCEMethodEnum::kRandom,
                                                numChunks,
                                                makeCardinalityEstimate(card),
                                                /*customerQueryExpCtx=*/nullptr);
    scalarEstimator.generateSample(ce::NoProjection{});
    auto fakeMultikeyEntry = buildMultikeyIndexEntry({"a"}, "a");
    auto ndvScalar = scalarEstimator.estimateNDV({{.path = "a"}});
    auto ndvScalarMK =
        scalarEstimator.estimateNDV({{.path = "a"}}, boost::none, &fakeMultikeyEntry);
    ASSERT_EQUALS(ndvScalar, ndvScalarMK);
    const double n = static_cast<double>(uniqueValueCount);
    assertBetween(ndvScalar, n * 0.5, n * 2.0 + 1.0);

    // Single-element array {a: [v]}: countNDVMultiKey sees the same (sampleNDV, totalSampleKeys) as
    // the scalar case, so newtonRaphsonNDV receives identical arguments -> exact equality.
    SamplingEstimatorForTesting singleElemEstimator(operationContext(),
                                                    singleElemColls,
                                                    singleElemNss,
                                                    PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                    sampleSize,
                                                    SamplingCEMethodEnum::kRandom,
                                                    numChunks,
                                                    makeCardinalityEstimate(card),
                                                    /*customerQueryExpCtx=*/nullptr);
    singleElemEstimator.generateSample(ce::NoProjection{});
    auto ndvSingleElem =
        singleElemEstimator.estimateNDV({{.path = "a"}}, boost::none, &fakeMultikeyEntry);
    ASSERT_EQ(ndvScalar, ndvSingleElem);

    // Multi-element same-value array {a: [v, v, v, v]}: totalSampleKeys grows to 4*sampleSize but
    // uniqueKeys stays at uniqueValueCount.  NR receives a larger sampleSize so the result
    // differs numerically from the scalar case, but must still converge to ~= uniqueValueCount.
    SamplingEstimatorForTesting multiElemEstimator(operationContext(),
                                                   multiElemColls,
                                                   multiElemNss,
                                                   PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                   sampleSize,
                                                   SamplingCEMethodEnum::kRandom,
                                                   numChunks,
                                                   makeCardinalityEstimate(card),
                                                   /*customerQueryExpCtx=*/nullptr);
    multiElemEstimator.generateSample(ce::NoProjection{});
    auto ndvMultiElem =
        multiElemEstimator.estimateNDV({{.path = "a"}}, boost::none, &fakeMultikeyEntry);
    assertBetween(ndvMultiElem, n * 0.5, n * 2.0 + 1.0);
}

INSTANTIATE_TEST_SUITE_P(
    NDVMultiKeyTestCases,
    EstimateNDVMultiKeyTest,
    ::testing::Values(NDVMultiKeyTestParams{.card = 100, .sampleSize = 20, .uniqueValueCount = 1},
                      NDVMultiKeyTestParams{.card = 100, .sampleSize = 20, .uniqueValueCount = 5},
                      NDVMultiKeyTestParams{.card = 1000, .sampleSize = 50, .uniqueValueCount = 1},
                      NDVMultiKeyTestParams{
                          .card = 1000, .sampleSize = 100, .uniqueValueCount = 10}));

DEATH_TEST_F(SamplingEstimatorTestDeathTest,
             EstimateNDVFailsWhenTopLevelFieldIsExcluded,
             "Sample must include the NDV fieldName as a top-level field") {
    const size_t card = 100;
    insertDocuments(kTestNss, createDocuments(card));
    const size_t sampleSize = 1;

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);
    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  sampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(card),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(StringSet{"a"});
    // Ignore $expr semantics for now.
    absl::flat_hash_set<FieldPath> exprPaths;
    samplingEstimator.estimateNDV({{.path = "b.c"}});
}

// Test that estimateCardinality uses the fast path for AND-of-same-path equalities ($all
// semantics), and that it produces the same result as the generic matcher path.
TEST_F(SamplingEstimatorTest, EstimateCardinalityAndOfEqualitiesFastPath) {
    // Build a collection where:
    //   docs 0..49: f0 = [1, 2, 3]  -> matches $all:[1,2] and $all:[1,2,3] but not $all:[1,2,4]
    //   docs 50..74: f0 = [1, 3, 5] -> matches $all:[1] and $all:[1,3] but not $all:[1,2]
    //   docs 75..99: f0 = [2, 4, 6] -> matches $all:[2] but not $all:[1,2]
    const size_t card = 100;
    std::vector<BSONObj> docs;
    for (int i = 0; i < 50; ++i) {
        docs.push_back(BSON("_id" << i << "f0" << BSON_ARRAY(1 << 2 << 3)));
    }
    for (int i = 50; i < 75; ++i) {
        docs.push_back(BSON("_id" << i << "f0" << BSON_ARRAY(1 << 3 << 5)));
    }
    for (int i = 75; i < 100; ++i) {
        docs.push_back(BSON("_id" << i << "f0" << BSON_ARRAY(2 << 4 << 6)));
    }

    insertDocuments(kTestNss, docs);

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    // Use the whole collection as the sample to get deterministic results.
    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  card,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(card),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(ce::NoProjection{});

    // Helper: build AND(EQ(path, v0), EQ(path, v1), ...) and return the CE.
    // We keep the operand BSONObjs alive for the duration of the estimate call.
    auto estimateAll = [&](std::string_view path, std::vector<int> vals) -> double {
        std::vector<BSONObj> operands;
        std::vector<std::unique_ptr<EqualityMatchExpression>> eqs;
        std::vector<std::unique_ptr<MatchExpression>> children;
        for (int v : vals) {
            operands.push_back(BSON("x" << v));
            auto eq = std::make_unique<EqualityMatchExpression>(path, operands.back()["x"]);
            children.push_back(std::move(eq));
        }
        AndMatchExpression andExpr(std::move(children));
        return samplingEstimator.estimateCardinality(&andExpr).toDouble();
    };

    // $all:[1,2] -> only docs 0..49 match (50 docs).
    ASSERT_EQ(estimateAll("f0"sv, {1, 2}), 50.0);

    // $all:[1,2,3] -> only docs 0..49 match (50 docs).
    ASSERT_EQ(estimateAll("f0"sv, {1, 2, 3}), 50.0);

    // $all:[1,3] -> docs 0..74 match (75 docs: both [1,2,3] and [1,3,5] contain 1 and 3).
    ASSERT_EQ(estimateAll("f0"sv, {1, 3}), 75.0);

    // $all:[2] -> docs 0..49 and 75..99 match (75 docs: [1,2,3] and [2,4,6] contain 2).
    ASSERT_EQ(estimateAll("f0"sv, {2}), 75.0);

    // $all:[1,2,4] -> no docs match (0 docs).
    ASSERT_EQ(estimateAll("f0"sv, {1, 2, 4}), 0.0);
}

TEST_F(SamplingEstimatorTest, EstimateRIDsWithAllFastPath) {
    const size_t card = 4000;
    insertDocuments(kTestNss, createDocuments(card));
    const size_t sampleSize = 400;

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  sampleSize,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(card),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(ce::NoProjection{});

    // Each document has arr: [10, 20, 30, 40, 50]. A $all query is canonically represented as an
    // AndMatchExpression of EqualityMatchExpressions on the same path, which exercises the fast
    // path in estimateRIDs.

    // {arr: {$all: [10, 20]}}: all documents have both values, so selectivity is 100%.
    {
        auto op1 = BSON("$eq" << 10);
        auto op2 = BSON("$eq" << 20);
        auto eq1 = std::make_unique<EqualityMatchExpression>("arr"sv, op1["$eq"]);
        auto eq2 = std::make_unique<EqualityMatchExpression>("arr"sv, op2["$eq"]);
        AndMatchExpression andExpr;
        andExpr.add(std::move(eq1));
        andExpr.add(std::move(eq2));

        // Index bounds on arr covering the leading $all value (10); all documents are in bounds
        // because every document's arr array contains 10.
        OrderedIntervalList oil("arr");
        oil.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 10)));
        IndexBounds bounds;
        bounds.fields.push_back(oil);

        auto ce = samplingEstimator.estimateRIDs(bounds, &andExpr, buildSimpleIndexEntry({"a"}));
        samplingEstimator.assertEstimateInConfidenceInterval(ce, 1.0 * card);
    }

    // {arr: {$all: [10, 60]}}: no document has 60 in arr, so no documents match.
    {
        auto op1 = BSON("$eq" << 10);
        auto op2 = BSON("$eq" << 60);
        auto eq1 = std::make_unique<EqualityMatchExpression>("arr"sv, op1["$eq"]);
        auto eq2 = std::make_unique<EqualityMatchExpression>("arr"sv, op2["$eq"]);
        AndMatchExpression andExpr;
        andExpr.add(std::move(eq1));
        andExpr.add(std::move(eq2));

        // Index bounds on arr covering 10; all documents are in bounds, but none satisfy the
        // $all predicate because 60 is absent from every document's arr array.
        OrderedIntervalList oil("arr");
        oil.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 10)));
        IndexBounds bounds;
        bounds.fields.push_back(oil);

        auto ce = samplingEstimator.estimateRIDs(bounds, &andExpr, buildSimpleIndexEntry({"a"}));
        ASSERT_EQ(ce.toDouble(), 0.0);
    }
}

// Test that the $all fast path bails out and falls back to the generic matcher when the AND
// contains a non-EQ child (e.g. GT) in an unsorted position between two EQ nodes on the same path.
//
// Without the per-child type check in the loop, the fast path would cast the GT node to
// EqualityMatchExpression* and include its operand (0) in the required-value list, producing a
// wrong CE of 0 instead of 50. With the fix it bails out and the generic matcher gives 50.
TEST_F(SamplingEstimatorTest, FastPathBailsOutWithNonEqChildInMiddle) {
    // docs 0..9:   f0 = [1, 2, 3], other = 5   (match $all:[1,2] on f0 AND other == 5)
    // docs 10..14: f0 = [1, 3, 5]              (no "other" field)
    // docs 15..19: f0 = [2, 4, 6]              (no "other" field)
    const size_t card = 100;
    std::vector<BSONObj> docs;
    for (int i = 0; i < 10; ++i) {
        docs.push_back(BSON("_id" << i << "f0" << BSON_ARRAY(1 << 2 << 3) << "other" << 5));
    }
    for (int i = 10; i < 15; ++i) {
        docs.push_back(BSON("_id" << i << "f0" << BSON_ARRAY(1 << 3 << 5)));
    }
    for (int i = 15; i < 20; ++i) {
        docs.push_back(BSON("_id" << i << "f0" << BSON_ARRAY(2 << 4 << 6)));
    }
    insertDocuments(kTestNss, docs);

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls = MultipleCollectionAccessor(coll, {}, false);
    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  card,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(card),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(ce::NoProjection{});

    auto opEq1 = BSON("x" << 1);
    auto opGt = BSON("x" << 0);
    auto opEq2 = BSON("x" << 2);
    AndMatchExpression andExpr;
    andExpr.add(std::make_unique<EqualityMatchExpression>("f0"sv, opEq1["x"]));
    andExpr.add(std::make_unique<GTMatchExpression>("f0"sv, opGt["x"]));
    andExpr.add(std::make_unique<EqualityMatchExpression>("f0"sv, opEq2["x"]));

    // Expected: 50 docs (f0=[1,2,3] satisfies both equalities and the GT predicate).
    auto ce = samplingEstimator.estimateCardinality(&andExpr).toDouble();
    ASSERT_EQ(ce, 50.0);
}

// Test that the fast path bails out and falls back to the generic matcher when the AND contains an
// EQ node on a different path in an unsorted position between two EQ nodes on the common path.
//
// Without the per-child path check in the loop, the fast path would include the foreign EQ's
// value (5) in the required-value list for "f0", producing a wrong CE of 0. With the fix it bails
// out and the generic matcher gives 50.
TEST_F(SamplingEstimatorTest, FastPathBailsOutWithDifferentPathEqChildInMiddle) {
    // docs 0..9:   f0 = [1, 2, 3], other = 5   (match $all:[1,2] on f0 AND other == 5)
    // docs 10..14: f0 = [1, 3, 5]              (no "other" field)
    // docs 15..19: f0 = [2, 4, 6]              (no "other" field)
    const size_t card = 100;
    std::vector<BSONObj> docs;
    for (int i = 0; i < 10; ++i) {
        docs.push_back(BSON("_id" << i << "f0" << BSON_ARRAY(1 << 2 << 3) << "other" << 5));
    }
    for (int i = 10; i < 15; ++i) {
        docs.push_back(BSON("_id" << i << "f0" << BSON_ARRAY(1 << 3 << 5)));
    }
    for (int i = 15; i < 20; ++i) {
        docs.push_back(BSON("_id" << i << "f0" << BSON_ARRAY(2 << 4 << 6)));
    }
    insertDocuments(kTestNss, docs);

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls = MultipleCollectionAccessor(coll, {}, false);
    SamplingEstimatorForTesting samplingEstimator(operationContext(),
                                                  colls,
                                                  kTestNss,
                                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                                  card,
                                                  SamplingCEMethodEnum::kRandom,
                                                  numChunks,
                                                  makeCardinalityEstimate(card),
                                                  /*customerQueryExpCtx=*/nullptr);
    samplingEstimator.generateSample(ce::NoProjection{});

    auto opEq1 = BSON("x" << 1);
    auto opOther = BSON("x" << 5);
    auto opEq2 = BSON("x" << 2);
    AndMatchExpression andExpr;
    andExpr.add(std::make_unique<EqualityMatchExpression>("f0"sv, opEq1["x"]));
    andExpr.add(std::make_unique<EqualityMatchExpression>("other"sv, opOther["x"]));
    andExpr.add(std::make_unique<EqualityMatchExpression>("f0"sv, opEq2["x"]));

    // Expected: 50 docs (f0=[1,2,3] and other=5 for docs 0..49).
    auto ce = samplingEstimator.estimateCardinality(&andExpr).toDouble();
    ASSERT_EQ(ce, 50.0);
}

TEST_F(SamplingEstimatorTest, EstimateNDVReturnsCollCardWhenDuplicateDocsFromSampling) {
    // Regression test for SERVER-123652.
    // Verify that estimateNDV() returns _collectionCard for a defacto unique field even when the
    // sample contains a duplicate document from sampling with replacement.
    const size_t card = 5000;
    insertDocuments(kTestNss, createDocuments(card));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    const size_t sampleSize = 10;
    SamplingEstimatorForTesting estimator(operationContext(),
                                          colls,
                                          kTestNss,
                                          PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                          sampleSize,
                                          SamplingCEMethodEnum::kRandom,
                                          numChunks,
                                          makeCardinalityEstimate(card),
                                          /*customerQueryExpCtx=*/nullptr);

    // Build a sample with 10 unique documents and all-unique "a" values, then append a duplicate
    // of the first document (simulating sampling with replacement producing a duplicate).
    std::vector<BSONObj> sample;
    for (int i = 0; i < 9; i++) {
        sample.push_back(BSON("_id" << i << "a" << i));
    }
    sample.push_back(BSON("_id" << 0 << "a" << 0));  // duplicate of doc 0

    estimator.setSampleForTesting(std::move(sample));

    auto ndv = estimator.estimateNDV({{.path = "a"}});
    ASSERT_EQ(ndv.toDouble(), static_cast<double>(card));
    ASSERT_EQ(ndv.source(), cost_based_ranker::EstimationSource::Sampling);
}

TEST_F(SamplingEstimatorTest, EstimateNDVUsesNRWhenFieldGenuinelyNonUnique) {
    // Verify that estimateNDV() does NOT return _collectionCard when two genuinely different
    // documents (distinct _id) share a field value — i.e., the field is not unique.
    const size_t card = 5000;
    insertDocuments(kTestNss, createDocuments(card));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    const size_t sampleSize = 5;
    SamplingEstimatorForTesting estimator(operationContext(),
                                          colls,
                                          kTestNss,
                                          PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                          sampleSize,
                                          SamplingCEMethodEnum::kRandom,
                                          numChunks,
                                          makeCardinalityEstimate(card),
                                          /*customerQueryExpCtx=*/nullptr);

    // 5 documents with distinct _id values, but "a" is not unique: docs 0 and 4 share a=0.
    std::vector<BSONObj> sample = {
        BSON("_id" << 0 << "a" << 0),
        BSON("_id" << 1 << "a" << 1),
        BSON("_id" << 2 << "a" << 2),
        BSON("_id" << 3 << "a" << 3),
        BSON("_id" << 4 << "a" << 0),  // different doc, same "a" value as doc 0
    };

    estimator.setSampleForTesting(std::move(sample));

    auto ndv = estimator.estimateNDV({{.path = "a"}});
    ASSERT_LT(ndv.toDouble(), static_cast<double>(card));
}

TEST_F(SamplingEstimatorTest, EstimateNDVUniqueFastPathWithBounds) {
    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);
    SamplingEstimatorForTesting estimator(operationContext(),
                                          colls,
                                          kTestNss,
                                          PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                          kSampleSize,
                                          SamplingCEMethodEnum::kRandom,
                                          numChunks,
                                          makeCardinalityEstimate(100),
                                          nullptr);
    const std::vector<BSONObj> docs = {
        BSON("_id" << 0 << "a" << 0 << "included" << true),
        BSON("_id" << 1 << "a" << 1 << "included" << true),
        BSON("_id" << 2 << "a" << 2),
        BSON("_id" << 3 << "a" << 3),
    };
    const auto allBounds = makeRangeIntervalBounds(
        BSON("" << 0 << "" << 3), BoundInclusion::kIncludeBothStartAndEndKeys, "a");
    const auto allOils = std::span<const OrderedIntervalList>(allBounds.fields);
    const auto selectiveBounds = makePointIntervalBounds(0.0, "a");
    const auto selectiveOils = std::span<const OrderedIntervalList>(selectiveBounds.fields);
    const auto noMatchBounds = makePointIntervalBounds(999.0, "a");
    const auto noMatchOils = std::span<const OrderedIntervalList>(noMatchBounds.fields);

    for (bool emptySample : {false, true}) {
        estimator.setSampleForTesting(emptySample ? std::vector<BSONObj>{} : docs);
        for (bool partial : {false, true}) {
            auto index = buildSimpleIndexEntry({"a"});
            ExistsMatchExpression filter("included"sv);
            if (partial) {
                index.filterExpr = &filter;
            }

            const double indexCard = emptySample || !partial ? 100 : 50;
            ASSERT_EQ(estimator.estimateNDV({{.path = "a"}}, boost::none, &index).toDouble(),
                      indexCard);
            ASSERT_EQ(estimator.estimateNDV({{.path = "a"}}, allOils, &index).toDouble(),
                      indexCard);
            ASSERT_EQ(estimator.estimateNDV({{.path = "a"}}, selectiveOils, &index).toDouble(),
                      emptySample ? 100 : 25);
            ASSERT_EQ(estimator.estimateNDV({{.path = "a"}}, noMatchOils, &index).toDouble(),
                      emptySample ? 100 : 0);
        }
    }
}

TEST_F(SamplingEstimatorTest, EstimateKeysScannedEmptySampleReturnsZero) {
    // An empty source sample must not cause division by zero. estimateKeysScanned should report
    // zero keys scanned (mirroring estimateCardinality's empty-sample handling) rather than
    // producing NaN/inf and tripping assertValid().
    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting estimator(operationContext(),
                                          colls,
                                          kTestNss,
                                          PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                          kSampleSize,
                                          SamplingCEMethodEnum::kRandom,
                                          numChunks,
                                          makeCardinalityEstimate(5000),
                                          /*customerQueryExpCtx=*/nullptr);
    estimator.setSampleForTesting({});  // empty sample

    OrderedIntervalList list("a");
    list.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 0 << "" << 30), BoundInclusion::kIncludeBothStartAndEndKeys));
    IndexBounds bounds;
    bounds.fields.push_back(list);

    ASSERT_EQ(estimator.estimateKeysScanned(bounds, buildSimpleIndexEntry({"a"})).toDouble(), 0.0);
}

DEATH_TEST_F(SamplingEstimatorTestDeathTest, EstimateNDVMultiKeyEmptySampleTasserts, "12552502") {
    // NDV over an empty sample is undefined. The non-bounded multikey path must fail with an
    // explicit precondition rather than divide by an empty sample and return NaN.
    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls =
        MultipleCollectionAccessor(coll, {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);

    SamplingEstimatorForTesting estimator(operationContext(),
                                          colls,
                                          kTestNss,
                                          PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                          kSampleSize,
                                          SamplingCEMethodEnum::kRandom,
                                          numChunks,
                                          makeCardinalityEstimate(5000),
                                          /*customerQueryExpCtx=*/nullptr);
    estimator.setSampleForTesting({});  // empty sample

    auto fakeMultikeyEntry = buildMultikeyIndexEntry({"a"}, "a");
    estimator.estimateNDV({{.path = "a"}}, boost::none /* non-bounded */, &fakeMultikeyEntry);
}

TEST_F(SamplingEstimatorTest, SamplingEstimatorLoadsMultiPageSample) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    // Source collection has docs that must NOT appear in the returned sample — hitting the
    // persistent sample means we never read from them.
    insertDocuments(kTestNss, {BSON("_id" << 1 << "tag" << "not_persisted")});
    // Read the source collection UUID in a scope so its IS lock on the db is released before
    // we create the samples collection (which needs MODE_X on the same db).
    const UUID uuid = [&] {
        auto srcColl = acquireCollection(operationContext(), kTestNss);
        return srcColl.getCollectionPtr()->uuid();
    }();
    std::vector<BSONObj> persistedDocs{BSON("_id" << 2 << "tag" << "persisted"),
                                       BSON("_id" << 3 << "tag" << "persisted"),
                                       BSON("_id" << 4 << "tag" << "persisted")};
    createCollAndInsertDocuments(
        operationContext(),
        NamespaceStringUtil::deserialize(kTestNss.dbName(), kSamplesCollectionName),
        {buildPersistentSampleDoc(uuid,
                                  SamplingTechniqueEnum::kRandom,
                                  persistedDocs.size(),
                                  {persistedDocs[0], persistedDocs[1]},
                                  kPersistentSampleSchemaVersion,
                                  BSONObj(),
                                  /*pageNo=*/0,
                                  /*numDocsDiscarded=*/0,
                                  /*genId=*/kFirstPersistentSampleGenId,
                                  /*numPages=*/2),
         buildPersistentSampleDoc(uuid,
                                  SamplingTechniqueEnum::kRandom,
                                  persistedDocs.size(),
                                  {persistedDocs[2]},
                                  kPersistentSampleSchemaVersion,
                                  BSONObj(),
                                  /*pageNo=*/1,
                                  /*numDocsDiscarded=*/0,
                                  /*genId=*/kFirstPersistentSampleGenId,
                                  /*numPages=*/2)},
        /*clustered=*/true);

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls = MultipleCollectionAccessor(coll, {}, false);
    // Cardinality estimate must exceed `sampleSize` so `generateSample` takes the
    // generateRandomSample path (which consults the persistent sample) instead of falling
    // into the full-collection-scan branch.
    SamplingEstimatorForTesting estimator(operationContext(),
                                          colls,
                                          kTestNss,
                                          PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                          persistedDocs.size(),
                                          SamplingCEMethodEnum::kRandom,
                                          numChunks,
                                          makeCardinalityEstimate(100),
                                          /*customerQueryExpCtx=*/nullptr);
    estimator.generateSample(ce::NoProjection{});

    const auto& sample = estimator.getSample();
    ASSERT_EQUALS(sample.size(), persistedDocs.size());
    for (const auto& doc : sample) {
        ASSERT_EQUALS(doc.getStringField("tag"), "persisted");
    }
}

TEST_F(SamplingEstimatorTest, TryLoadReportsPagesReadAndBsonBytes) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(kTestNss, {BSON("_id" << 1 << "tag" << "not_persisted")});

    const UUID uuid = [&] {
        auto srcColl = acquireCollection(operationContext(), kTestNss);
        return srcColl.getCollectionPtr()->uuid();
    }();
    // 3 docs across 2 pages, so a `pagesRead` taken from the doc count would report 3, not 2.
    std::vector<BSONObj> persistedDocs{BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)};
    const BSONObj pageZero = buildPersistentSampleDoc(uuid,
                                                      SamplingTechniqueEnum::kRandom,
                                                      persistedDocs.size(),
                                                      {persistedDocs[0], persistedDocs[1]},
                                                      kPersistentSampleSchemaVersion,
                                                      BSONObj(),
                                                      /*pageNo=*/0,
                                                      /*numDocsDiscarded=*/0,
                                                      /*genId=*/kFirstPersistentSampleGenId,
                                                      /*numPages=*/2);
    const BSONObj pageOne = buildPersistentSampleDoc(uuid,
                                                     SamplingTechniqueEnum::kRandom,
                                                     persistedDocs.size(),
                                                     {persistedDocs[2]},
                                                     kPersistentSampleSchemaVersion,
                                                     BSONObj(),
                                                     /*pageNo=*/1,
                                                     /*numDocsDiscarded=*/0,
                                                     /*genId=*/kFirstPersistentSampleGenId,
                                                     /*numPages=*/2);
    createCollAndInsertDocuments(
        operationContext(),
        NamespaceStringUtil::deserialize(kTestNss.dbName(), kSamplesCollectionName),
        {pageZero, pageOne},
        /*clustered=*/true);

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls = MultipleCollectionAccessor(coll, {}, false);
    const ce::SampleSpec spec{
        .nss = kTestNss,
        .requestedSampleSize = persistedDocs.size(),
        .sampleGenerationMethod = SamplingCEMethodEnum::kRandom,
        .numChunks = boost::none,
        .samplingSource = SamplingSourceEnum::kPersistentSample,
        .topLevelSampleFieldNames = {},
    };
    PersistentSampleLoader loader(operationContext(),
                                  colls,
                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                  nullptr /*customerQueryExpCtx*/);
    auto result = loader.tryLoad(spec);
    ASSERT_OK(result.getStatus());
    const auto& sample = result.getValue();

    ASSERT_EQUALS(sample.numPagesInFullSample().value_or(0), 2u);
    ASSERT_EQUALS(sample.size(), 3u);
    ASSERT_BSONOBJ_EQ(sample.docs()[0], persistedDocs[0]);
    ASSERT_BSONOBJ_EQ(sample.docs()[1], persistedDocs[1]);
    ASSERT_BSONOBJ_EQ(sample.docs()[2], persistedDocs[2]);
}

TEST_F(SamplingEstimatorTest, SamplingEstimatorLoadsPersistentSample) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    // Source collection has docs that must NOT appear in the returned sample — hitting the
    // persistent sample means we never read from them.
    insertDocuments(kTestNss, {BSON("_id" << 1 << "tag" << "not_persisted")});
    // Read the source collection UUID in a scope so its IS lock on the db is released before
    // we create the samples collection (which needs MODE_X on the same db).
    const UUID uuid = [&] {
        auto srcColl = acquireCollection(operationContext(), kTestNss);
        return srcColl.getCollectionPtr()->uuid();
    }();
    std::vector<BSONObj> persistedDocs{BSON("_id" << 2 << "tag" << "persisted"),
                                       BSON("_id" << 3 << "tag" << "persisted"),
                                       BSON("_id" << 4 << "tag" << "persisted")};
    createCollAndInsertDocuments(
        operationContext(),
        NamespaceStringUtil::deserialize(kTestNss.dbName(), kSamplesCollectionName),
        {buildPage(
            uuid,
            {.requestedSampleSize = persistedDocs.size(), .numPages = 1, .docs = persistedDocs})},
        /*clustered=*/true);

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls = MultipleCollectionAccessor(coll, {}, false);
    // Cardinality estimate exceeds `sampleSize` so we avoid the full-collection-scan branch.
    SamplingEstimatorForTesting estimator(operationContext(),
                                          colls,
                                          kTestNss,
                                          PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                          persistedDocs.size(),
                                          SamplingCEMethodEnum::kRandom,
                                          numChunks,
                                          makeCardinalityEstimate(100),
                                          /*customerQueryExpCtx=*/nullptr);
    estimator.generateSample(ce::NoProjection{});

    const auto& sample = estimator.getSample();
    ASSERT_EQUALS(sample.size(), persistedDocs.size());
    for (const auto& doc : sample) {
        ASSERT_EQUALS(doc.getStringField("tag"), "persisted");
    }
}

TEST_F(SamplingEstimatorTest, SamplingEstimatorFallsBackOnPersistedMiss) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(kTestNss,
                    {BSON("_id" << 1 << "tag" << "not_persisted"),
                     BSON("_id" << 2 << "tag" << "not_persisted"),
                     BSON("_id" << 3 << "tag" << "not_persisted"),
                     BSON("_id" << 4 << "tag" << "not_persisted"),
                     BSON("_id" << 5 << "tag" << "not_persisted"),
                     BSON("_id" << 6 << "tag" << "not_persisted"),
                     BSON("_id" << 7 << "tag" << "not_persisted"),
                     BSON("_id" << 8 << "tag" << "not_persisted"),
                     BSON("_id" << 9 << "tag" << "not_persisted"),
                     BSON("_id" << 10 << "tag" << "not_persisted")});
    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls = MultipleCollectionAccessor(coll, {}, false);

    SamplingEstimatorForTesting estimator(operationContext(),
                                          colls,
                                          kTestNss,
                                          PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                          kSampleSize,
                                          SamplingCEMethodEnum::kRandom,
                                          numChunks,
                                          makeCardinalityEstimate(10),
                                          /*customerQueryExpCtx=*/nullptr);
    estimator.generateSample(ce::NoProjection{});

    const auto& sample = estimator.getSample();
    ASSERT_EQUALS(sample.size(), kSampleSize);
    for (const auto& doc : sample) {
        ASSERT_EQUALS(doc.getStringField("tag"), "not_persisted");
    }
}

TEST_F(SamplingEstimatorTest, SamplingEstimatorRequestsPersistenceOnPersistedMiss) {
    ScopedEnablePSAME psameEnabled;
    insertDocuments(kTestNss, createDocuments(10));
    // No sample is persisted, so the estimator samples on the fly and asks PSAME to persist one.
    testing::StrictMock<MockPSAMEQueue> psameQueue;
    EXPECT_CALL(psameQueue,
                tryPush(IsSamplePersistenceRequest(kTestNss, defaultPersistentSampleSize())))
        .WillOnce(testing::Return(true));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls = MultipleCollectionAccessor(coll, {}, false);
    SamplingEstimatorForTesting estimator(operationContext(),
                                          colls,
                                          kTestNss,
                                          PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                          kSampleSize,
                                          SamplingCEMethodEnum::kRandom,
                                          numChunks,
                                          makeCardinalityEstimate(10),
                                          /*customerQueryExpCtx=*/nullptr,
                                          SamplingSourceEnum::kPersistentSample,
                                          psameQueue);
    estimator.generateSample(ce::NoProjection{});
    ASSERT_FALSE(estimator.getSamplingMetadata().isPersisted);
}

TEST_F(SamplingEstimatorTest, OnTheFlySourceSkipsPersistedLookup) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    // A matching persistent sample exists, but the estimator is constructed with kOnTheFlySample so
    // it must ignore it and sample fresh from the source collection.
    insertDocuments(kTestNss,
                    {BSON("_id" << 1 << "tag" << "not_persisted"),
                     BSON("_id" << 2 << "tag" << "not_persisted"),
                     BSON("_id" << 3 << "tag" << "not_persisted"),
                     BSON("_id" << 4 << "tag" << "not_persisted"),
                     BSON("_id" << 5 << "tag" << "not_persisted"),
                     BSON("_id" << 6 << "tag" << "not_persisted"),
                     BSON("_id" << 7 << "tag" << "not_persisted"),
                     BSON("_id" << 8 << "tag" << "not_persisted"),
                     BSON("_id" << 9 << "tag" << "not_persisted"),
                     BSON("_id" << 10 << "tag" << "not_persisted")});
    const UUID uuid = [&] {
        auto srcColl = acquireCollection(operationContext(), kTestNss);
        return srcColl.getCollectionPtr()->uuid();
    }();
    std::vector<BSONObj> persistedDocs{BSON("_id" << 11 << "tag" << "persisted"),
                                       BSON("_id" << 12 << "tag" << "persisted")};
    createCollAndInsertDocuments(
        operationContext(),
        NamespaceStringUtil::deserialize(kTestNss.dbName(), kSamplesCollectionName),
        {buildPage(
            uuid,
            {.requestedSampleSize = persistedDocs.size(), .numPages = 1, .docs = persistedDocs})},
        /*clustered=*/true);
    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls = MultipleCollectionAccessor(coll, {}, false);

    SamplingEstimatorForTesting estimator(operationContext(),
                                          colls,
                                          kTestNss,
                                          PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                          persistedDocs.size(),
                                          SamplingCEMethodEnum::kRandom,
                                          numChunks,
                                          makeCardinalityEstimate(10),
                                          /*customerQueryExpCtx=*/nullptr,
                                          SamplingSourceEnum::kOnTheFlySample);
    estimator.generateSample(ce::NoProjection{});

    const auto& sample = estimator.getSample();
    ASSERT_EQUALS(sample.size(), persistedDocs.size());
    for (const auto& doc : sample) {
        // Would be "persisted" if we had consulted the persistent sample.
        ASSERT_EQUALS(doc.getStringField("tag"), "not_persisted");
    }
}

TEST_F(SamplingEstimatorTest, PersistedSampleIsLoadedRegardlessOfGenerationMethod) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(kTestNss,
                    {BSON("_id" << 1 << "tag" << "not_persisted"),
                     BSON("_id" << 2 << "tag" << "not_persisted"),
                     BSON("_id" << 3 << "tag" << "not_persisted"),
                     BSON("_id" << 4 << "tag" << "not_persisted")});
    const UUID uuid = [&] {
        auto srcColl = acquireCollection(operationContext(), kTestNss);
        return srcColl.getCollectionPtr()->uuid();
    }();
    std::vector<BSONObj> persistedDocs{BSON("_id" << 2 << "tag" << "persisted"),
                                       BSON("_id" << 3 << "tag" << "persisted"),
                                       BSON("_id" << 4 << "tag" << "persisted")};
    createCollAndInsertDocuments(
        operationContext(),
        NamespaceStringUtil::deserialize(kTestNss.dbName(), kSamplesCollectionName),
        {buildPage(
            uuid,
            {.requestedSampleSize = persistedDocs.size(), .numPages = 1, .docs = persistedDocs})},
        /*clustered=*/true);

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls = MultipleCollectionAccessor(coll, {}, false);
    const int testNumChunks = 1;
    SamplingEstimatorForTesting estimator(operationContext(),
                                          colls,
                                          kTestNss,
                                          PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                          persistedDocs.size(),
                                          SamplingCEMethodEnum::kChunk,
                                          testNumChunks,
                                          makeCardinalityEstimate(100),
                                          /*customerQueryExpCtx=*/nullptr);
    estimator.generateSample(ce::NoProjection{});

    const auto& sample = estimator.getSample();
    ASSERT_EQUALS(sample.size(), persistedDocs.size());
    for (const auto& doc : sample) {
        ASSERT_EQUALS(doc.getStringField("tag"), "persisted");
    }
    const auto meta = estimator.getSamplingMetadata();
    ASSERT_TRUE(meta.isPersisted);
    ASSERT_TRUE(meta.technique == SamplingTechniqueEnum::kRandom);
    ASSERT_FALSE(meta.numChunks.has_value());
    // Page count is only known for a sample that was loaded from the persisted samples collection.
    ASSERT_TRUE(meta.numPages.has_value());
    ASSERT_EQUALS(meta.numPages.value(), 1u);
}

TEST_F(SamplingEstimatorTest, PersistedMissFallsBackToOnTheFlySamplingMethod) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    // No sample is persisted for this collection, so the lookup misses.
    std::vector<BSONObj> sourceDocs;
    for (int i = 0; i < 20; ++i) {
        sourceDocs.push_back(BSON("_id" << i << "tag" << "not_persisted"));
    }
    insertDocuments(kTestNss, sourceDocs);
    const int testNumChunks = 1;
    const size_t sampleSize = 3;
    std::vector<BSONObj> persistedDocs{BSON("_id" << 100 << "tag" << "persisted"),
                                       BSON("_id" << 101 << "tag" << "persisted"),
                                       BSON("_id" << 102 << "tag" << "persisted")};
    // Persist a sample for another collection, which the lookup must ignore.
    createCollAndInsertDocuments(
        operationContext(),
        NamespaceStringUtil::deserialize(kTestNss.dbName(), kSamplesCollectionName),
        {buildPersistentSampleDoc(
            UUID::gen(), SamplingTechniqueEnum::kRandom, sampleSize, persistedDocs)});

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls = MultipleCollectionAccessor(coll, {}, false);
    // Cardinality estimate exceeds `sampleSize` so we avoid the full-collection-scan branch.
    SamplingEstimatorForTesting estimator(operationContext(),
                                          colls,
                                          kTestNss,
                                          PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                          sampleSize,
                                          SamplingCEMethodEnum::kChunk,
                                          testNumChunks,
                                          makeCardinalityEstimate(sourceDocs.size()),
                                          /*customerQueryExpCtx=*/nullptr);
    estimator.generateSample(ce::NoProjection{});

    // Fell back to on-the-fly chunk sampling from the source collection.
    const auto& sample = estimator.getSample();
    ASSERT_GREATER_THAN(sample.size(), 0u);
    for (const auto& doc : sample) {
        ASSERT_EQUALS(doc.getStringField("tag"), "not_persisted");
    }
    const auto meta = estimator.getSamplingMetadata();
    ASSERT_FALSE(meta.isPersisted);
    ASSERT_TRUE(meta.technique == SamplingTechniqueEnum::kChunk);
    ASSERT_EQ(meta.numChunks, boost::optional<int>(testNumChunks));
    // An on-the-fly sample was never paged to disk, so the page count does not apply.
    ASSERT_FALSE(meta.numPages.has_value());
}

TEST_F(SamplingEstimatorTest, SamplingEstimatorSkipsPersistentSampleWhenFeatureFlagDisabled) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", false};
    // A matching persistent sample exists, but the estimator must ignore it and sample
    // fresh from the source collection.
    insertDocuments(kTestNss,
                    {BSON("_id" << 1 << "tag" << "not_persisted"),
                     BSON("_id" << 2 << "tag" << "not_persisted"),
                     BSON("_id" << 3 << "tag" << "not_persisted"),
                     BSON("_id" << 4 << "tag" << "not_persisted"),
                     BSON("_id" << 5 << "tag" << "not_persisted"),
                     BSON("_id" << 6 << "tag" << "not_persisted"),
                     BSON("_id" << 7 << "tag" << "not_persisted"),
                     BSON("_id" << 8 << "tag" << "not_persisted"),
                     BSON("_id" << 9 << "tag" << "not_persisted"),
                     BSON("_id" << 10 << "tag" << "not_persisted")});
    const UUID uuid = [&] {
        auto srcColl = acquireCollection(operationContext(), kTestNss);
        return srcColl.getCollectionPtr()->uuid();
    }();
    std::vector<BSONObj> persistedDocs{BSON("_id" << 11 << "tag" << "persisted"),
                                       BSON("_id" << 12 << "tag" << "persisted")};
    createCollAndInsertDocuments(
        operationContext(),
        NamespaceStringUtil::deserialize(kTestNss.dbName(), kSamplesCollectionName),
        {buildPage(
            uuid,
            {.requestedSampleSize = persistedDocs.size(), .numPages = 1, .docs = persistedDocs})},
        /*clustered=*/true);
    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls = MultipleCollectionAccessor(coll, {}, false);

    // Default samplingSource is kPersistentSample — the feature flag off is the only thing
    // forcing the fallback to on-the-fly sampling.
    SamplingEstimatorForTesting estimator(operationContext(),
                                          colls,
                                          kTestNss,
                                          PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                          persistedDocs.size(),
                                          SamplingCEMethodEnum::kRandom,
                                          numChunks,
                                          makeCardinalityEstimate(10),
                                          /*customerQueryExpCtx=*/nullptr);
    estimator.generateSample(ce::NoProjection{});

    const auto& sample = estimator.getSample();
    ASSERT_EQUALS(sample.size(), persistedDocs.size());
    for (const auto& doc : sample) {
        // Would be "persisted" if the flag check hadn't kicked us off the persistent path.
        ASSERT_EQUALS(doc.getStringField("tag"), "not_persisted");
    }
}

TEST_F(SamplingEstimatorTest, MalformedPersistentSampleFallsBackToOnTheFly) {
    // A doc with the correct _id key exists in system.stats.samples but is malformed
    // (requestedSampleSize field is less than the docs array length). tryLoadPersistentSample
    // must log the error and fall back to on-the-fly sampling rather than crashing or returning a
    // corrupt sample.
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(kTestNss,
                    {BSON("_id" << 1 << "tag" << "not_persisted"),
                     BSON("_id" << 2 << "tag" << "not_persisted"),
                     BSON("_id" << 3 << "tag" << "not_persisted"),
                     BSON("_id" << 4 << "tag" << "not_persisted"),
                     BSON("_id" << 5 << "tag" << "not_persisted"),
                     BSON("_id" << 6 << "tag" << "not_persisted"),
                     BSON("_id" << 7 << "tag" << "not_persisted"),
                     BSON("_id" << 8 << "tag" << "not_persisted"),
                     BSON("_id" << 9 << "tag" << "not_persisted"),
                     BSON("_id" << 10 << "tag" << "not_persisted")});
    const UUID uuid = [&] {
        auto srcColl = acquireCollection(operationContext(), kTestNss);
        return srcColl.getCollectionPtr()->uuid();
    }();
    // Build a doc whose _id matches the lookup key but whose requestedSampleSize disagrees with the
    // docs array — parsePersistentSample will return UnsupportedFormat (not NoSuchKey), triggering
    // the non-miss logging path and the on-the-fly fallback.
    std::vector<BSONObj> persistedDocs{BSON("_id" << 11 << "tag" << "persisted"),
                                       BSON("_id" << 12 << "tag" << "persisted"),
                                       BSON("_id" << 13 << "tag" << "persisted")};
    createCollAndInsertDocuments(
        operationContext(),
        NamespaceStringUtil::deserialize(kTestNss.dbName(), kSamplesCollectionName),
        {buildPersistentSampleDoc(uuid,
                                  SamplingTechniqueEnum::kRandom,
                                  persistedDocs.size(),
                                  persistedDocs,
                                  /*schemaVersion=*/kPersistentSampleSchemaVersion,
                                  // Corrupt requestedSampleSize: claims 1 doc but array has 3.
                                  BSON(PersistentSampleDoc::kRequestedSampleSizeFieldName << 1LL),
                                  /*pageNo=*/0,
                                  /*numDocsDiscarded=*/0,
                                  /*genId=*/kFirstPersistentSampleGenId,
                                  /*numPages=*/1)},
        /*clustered=*/true);

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls = MultipleCollectionAccessor(coll, {}, false);
    SamplingEstimatorForTesting estimator(operationContext(),
                                          colls,
                                          kTestNss,
                                          PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                          persistedDocs.size(),
                                          SamplingCEMethodEnum::kRandom,
                                          numChunks,
                                          makeCardinalityEstimate(100),
                                          /*customerQueryExpCtx=*/nullptr);
    estimator.generateSample(ce::NoProjection{});

    const auto& sample = estimator.getSample();
    ASSERT_EQUALS(sample.size(), persistedDocs.size());
    for (const auto& doc : sample) {
        ASSERT_EQUALS(doc.getStringField("tag"), "not_persisted");
    }
}

DEATH_TEST_F(SamplingEstimatorTestDeathTest,
             GenerateSampleAssertsOnReuse,
             "SamplingEstimatorImpl must not be reused") {
    auto estimator =
        createSamplingEstimatorForTesting(/*collCard=*/10, kSampleSize, ce::NoProjection{});
    // This is indeed the 2nd call since createSamplingEstimatorForTesting() calls generateSample()
    // once already.
    estimator.generateSample(ce::NoProjection{});
}

DEATH_TEST_F(SamplingEstimatorTestDeathTest,
             GetSamplingMetadataAssertsOnNonOwnedDoc,
             "Sample documents must be owned BSONObjs") {
    auto estimator =
        createSamplingEstimatorForTesting(/*collCard=*/10, kSampleSize, ce::NoProjection{});

    // Create a non-owned BSONObj (raw-pointer view into an existing buffer).
    auto owned = BSON("a" << 1);
    BSONObj unowned(owned.objdata());

    estimator.setSampleForTesting({unowned});
    estimator.getSamplingMetadata();
}

TEST_F(SamplingEstimatorTest, OnTheFlyFullSampleIsAuthoritative) {
    const int collectionSize = 50;
    insertDocuments(kTestNss, createDocuments(collectionSize));

    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls = MultipleCollectionAccessor(coll, {}, false);

    // Request a sample larger than the collection.
    SamplingEstimatorForTesting estimator(operationContext(),
                                          colls,
                                          kTestNss,
                                          PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                          collectionSize * 2,
                                          SamplingCEMethodEnum::kRandom,
                                          boost::none,
                                          makeCardinalityEstimate(collectionSize),
                                          /*customerQueryExpCtx=*/nullptr,
                                          SamplingSourceEnum::kOnTheFlySample);
    estimator.generateSample(ce::NoProjection{});
    ASSERT_EQUALS(estimator.getSample().size(), static_cast<size_t>(collectionSize));

    const auto filter = fromjson("{a: 1}");
    const auto matchExpr = parse(filter);
    CardinalityEstimate est = estimator.estimateCardinality(matchExpr.get());
    ASSERT_EQUALS(est.source(), cost_based_ranker::EstimationSource::Code);
}

// When a persistent sample's size >= collCard the estimate must NOT be authoritative, because the
// collection may have changed since the sample was collected.
// Inject directly through setSampleForTesting.
TEST_F(SamplingEstimatorTest, PersistentFullSampleIsNotAuthoritative) {
    const int collCard = 3;
    // collCard * 2 > collCard so createSamplingEstimatorForTesting takes the full collscan path
    // and _wasSamplePersisted is left false — we then override both sample and persisted flag.
    auto estimator = createSamplingEstimatorForTesting(collCard, collCard * 2, ce::NoProjection{});

    // Inject 4 docs (> collCard) and mark as persistent.
    std::vector<BSONObj> docs{BSON("a" << 1), BSON("a" << 1), BSON("a" << 1), BSON("a" << 1)};
    estimator.setSampleForTesting(std::move(docs), /*wasPersisted=*/true);

    const auto filter = fromjson("{a: 1}");
    const auto matchExpr = parse(filter);
    CardinalityEstimate est = estimator.estimateCardinality(matchExpr.get());
    ASSERT_EQUALS(est.source(), cost_based_ranker::EstimationSource::Sampling);
}

TEST_F(SamplingEstimatorTest, KeystringFailuresSkipSubsequentExtraction) {
    // Set an artificially low max keystring to easily force a failure.
    QueryKnobGuardForTest guard{
        operationContext(), "internalQuerySamplingCEMaxKeystringsPerDocument", 2};
    createIndex(BSON("name" << "wildcard" << "key" << BSON("$**" << 1) << "v" << 2));
    createIndex(BSON("name" << "otherWildcard" << "key" << BSON("a.$**" << 1) << "v" << 2));
    createIndex(BSON("name" << "hashed" << "key" << BSON("a" << "hashed") << "v" << 2));
    auto coll = acquireCollection(operationContext(), kTestNss);
    auto colls = MultipleCollectionAccessor(coll, {}, false);

    auto indexA = makeIndexEntry(operationContext(), coll.getCollectionPtr(), "wildcard");
    indexA.keyPattern = BSON("$_path" << 1 << "a" << 1);
    indexA.identifier.disambiguator = "a";
    auto indexB = indexA;
    indexB.keyPattern = BSON("$_path" << 1 << "b" << 1);
    indexB.identifier.disambiguator = "b";
    auto otherIndex = makeIndexEntry(operationContext(), coll.getCollectionPtr(), "otherWildcard");
    otherIndex.keyPattern = BSON("$_path" << 1 << "a" << 1);
    otherIndex.identifier.disambiguator = "a";
    const auto bounds = makePointIntervalBounds("a", "$_path");
    auto hashedIndex = makeIndexEntry(operationContext(), coll.getCollectionPtr(), "hashed");

    const auto makeEstimator = [&]() {
        return SamplingEstimatorForTesting(operationContext(),
                                           colls,
                                           kTestNss,
                                           PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                           1,
                                           SamplingCEMethodEnum::kRandom,
                                           boost::none,
                                           makeCardinalityEstimate(100),
                                           /*customerQueryExpCtx=*/nullptr);
    };

    // Each entry point into keystring sampling must remember extraction failures. Use a fresh
    // estimator each time to also check that the failed-index set is scoped to one query.
    for (int method = 0; method < 3; ++method) {
        SamplingEstimatorForTesting estimator = makeEstimator();
        const auto estimate = [&](const IndexEntry& index) {
            switch (method) {
                case 0:
                    return estimator.estimateKeysScanned(bounds, index);
                case 1:
                    return estimator.estimateRIDs(bounds, nullptr, index);
                case 2:
                    return estimator.estimateNDV({{"$_path"}}, boost::none, &index);
                default:
                    MONGO_UNREACHABLE;
            }
        };
        // This passes because each doc individually is within the two keystrings limit.
        estimator.setSampleForTesting({BSON("a" << 1 << "b" << 2), BSON("a" << 1 << "b" << 2)});
        ASSERT_GT(estimate(indexA).toDouble(), 0);
        // This fails because a single doc produces too many keystrings.
        estimator.setSampleForTesting({BSON("a" << 1 << "b" << 2 << "c" << 3)});
        ASSERT_THROWS(estimate(indexA), KeystringExtractionException);

        // Extraction would now succeed, so an exception proves that the remembered failure
        // prevents another attempt, including for a different expansion of the same index.
        estimator.setSampleForTesting({BSON("a" << 1 << "b" << 2)});
        ASSERT_THROWS(estimate(indexA), KeystringExtractionException);
        ASSERT_THROWS(estimate(indexB), KeystringExtractionException);
        // Remembered failure is scoped to a single index.
        ASSERT_GT(estimate(otherIndex).toDouble(), 0);
    }

    // Test single-key NDV as well.
    SamplingEstimatorForTesting estimator = makeEstimator();

    // Negative control
    estimator.setSampleForTesting({BSON("_id" << 0 << "a" << 1)});
    ASSERT_GT(estimator.estimateNDV({{"a"}}, boost::none, &hashedIndex).toDouble(), 0);

    // A persisted sample can predate the hashed index, which cannot index arrays.
    estimator.setSampleForTesting({BSON("_id" << 0 << "a" << BSON_ARRAY(1 << 2))},
                                  /*wasPersisted=*/true);
    ASSERT_THROWS(estimator.estimateNDV({{"a"}}, boost::none, &hashedIndex),
                  KeystringExtractionException);

    // Another attempt at NDV key extraction must still fail (without regenerating any keys).
    estimator.setSampleForTesting({BSON("_id" << 0 << "a" << 1)});
    ASSERT_THROWS(estimator.estimateNDV({{"a"}}, boost::none, &hashedIndex),
                  KeystringExtractionException);
}

namespace {
// Total size of about 10KB.
constexpr int kNumMemoryLimitDocs = 10;

SamplingEstimatorImpl makeOnTheFlyEstimator(OperationContext* opCtx,
                                            const MultipleCollectionAccessor& colls,
                                            const NamespaceString& nss) {
    return SamplingEstimatorImpl(opCtx,
                                 colls,
                                 nss,
                                 PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                 kNumMemoryLimitDocs,
                                 SamplingCEMethodEnum::kRandom,
                                 /*numChunks=*/boost::none,
                                 /*numRecords=*/kNumMemoryLimitDocs,
                                 nullptr /*customerQueryExpCtx*/,
                                 SamplingSourceEnum::kOnTheFlySample);
}
}  // namespace

TEST_F(SamplingEstimatorTest, ChargesItsSampleUntilItIsDestroyed) {
    insertDocuments(_kTestNss, makeMemoryLimitDocs(kNumMemoryLimitDocs));
    auto coll = acquireCollectionForSampling(operationContext(), _kTestNss);
    MultipleCollectionAccessor colls(std::move(coll));
    OperationMemoryUsageTracker* opTracker =
        OperationMemoryUsageTracker::getOperationMemoryUsageTracker(operationContext());
    const int64_t before = opTracker->inUseTrackedMemoryBytes();
    {
        SamplingEstimatorImpl estimator =
            makeOnTheFlyEstimator(operationContext(), colls, _kTestNss);
        estimator.generateSample(NoProjection{});
        const Sample sample =
            Sample::makeOnTheFly(estimator.getSample(), SamplingTechniqueEnum::kRandom);
        ASSERT_GREATER_THAN(sample.memoryBytes(), 0);
        ASSERT_EQUALS(opTracker->inUseTrackedMemoryBytes() - before, sample.memoryBytes());
    }
    ASSERT_EQUALS(opTracker->inUseTrackedMemoryBytes(), before);
}

TEST_F(SamplingEstimatorTest, EstimatorsLogWhenTheirSamplesExceedTheMemoryLimitTogether) {
    // Lower the memory usage limit such that one ~10KB sample fits, but not two.
    unittest::ServerParameterGuard limit{"internalQueryMaxMemoryUsageBytesPerOperation", 15000};
    insertDocuments(_kTestNss, makeMemoryLimitDocs(kNumMemoryLimitDocs));
    auto coll = acquireCollectionForSampling(operationContext(), _kTestNss);
    MultipleCollectionAccessor colls(std::move(coll));
    unittest::LogCaptureGuard logs;
    {
        SamplingEstimatorImpl first = makeOnTheFlyEstimator(operationContext(), colls, _kTestNss);
        first.generateSample(NoProjection{});
        ASSERT_EQUALS(logs.countBSONContainingSubset(BSON("id" << 13839302)), 0);
        SamplingEstimatorImpl second = makeOnTheFlyEstimator(operationContext(), colls, _kTestNss);
        second.generateSample(NoProjection{});
        ASSERT_EQUALS(second.getSampleSize(), static_cast<size_t>(kNumMemoryLimitDocs));
        ASSERT_EQUALS(logs.countBSONContainingSubset(BSON("id" << 13839302)), 1);
    }
    // Destroying the estimators released their samples' charges, so another sample fits.
    SamplingEstimatorImpl third = makeOnTheFlyEstimator(operationContext(), colls, _kTestNss);
    third.generateSample(NoProjection{});
    ASSERT_EQUALS(third.getSampleSize(), static_cast<size_t>(kNumMemoryLimitDocs));
    ASSERT_EQUALS(logs.countBSONContainingSubset(BSON("id" << 13839302)), 1);
}

}  // namespace mongo::ce
