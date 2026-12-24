// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/sampling/sample_manager.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/memory_tracking/operation_memory_usage_tracker.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/compiler/ce/persistence/persistent_stats_config_gen.h"
#include "mongo/db/query/compiler/ce/persistence/psame_queue.h"
#include "mongo/db/query/compiler/ce/sampling/persistent_sample_gen.h"
#include "mongo/db/query/compiler/ce/sampling/persistent_sample_loader.h"
#include "mongo/db/query/compiler/ce/sampling/sample_spec.h"
#include "mongo/db/query/compiler/ce/sampling/sampling_test_utils.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/unittest/log_capture.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"

#include <algorithm>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace mongo::ce {
namespace {

size_t countSamplesCollDocs(OperationContext* opCtx, const NamespaceString& samplesNss) {
    DBDirectClient client(opCtx);
    return static_cast<size_t>(client.count(samplesNss));
}

std::set<std::string> samplesCollIds(OperationContext* opCtx, const NamespaceString& samplesNss) {
    DBDirectClient client(opCtx);
    FindCommandRequest findCmd(samplesNss);
    findCmd.setProjection(BSON("_id" << 1));
    std::set<std::string> ids;
    auto cursor = client.find(std::move(findCmd));
    while (cursor->more()) {
        ids.insert(cursor->next()["_id"].str());
    }
    return ids;
}

UUID collectionUuid(OperationContext* opCtx, const NamespaceString& nss) {
    return acquireCollectionForSampling(opCtx, nss).getCollectionPtr()->uuid();
}

// Returns the ids of every doc across all pages of `pages` in order.
std::vector<int> collectPagedDocIds(const std::vector<BSONObj>& pages) {
    std::vector<int> ids;
    for (const auto& page : pages) {
        auto swParsed = parsePersistentSample(page);
        ASSERT_OK(swParsed.getStatus());
        const std::vector<int> pageIds = idsOf(swParsed.getValue().getDocs());
        ids.insert(ids.end(), pageIds.begin(), pageIds.end());
    }
    return ids;
}

// Returns the `_id`s of the docs of every persisted sample page in `samplesNss`, in page order.
std::vector<int> persistedSampleDocIds(OperationContext* opCtx, const NamespaceString& samplesNss) {
    DBDirectClient client(opCtx);
    FindCommandRequest findCmd(samplesNss);
    findCmd.setSort(BSON("_id" << 1));
    std::vector<BSONObj> pages;
    auto cursor = client.find(std::move(findCmd));
    while (cursor->more()) {
        pages.push_back(cursor->next());
    }
    return collectPagedDocIds(pages);
}

StatusWith<PersistedSampleSummary> refreshRandomSample(OperationContext* opCtx,
                                                       const NamespaceString& nss,
                                                       size_t sampleSize) {
    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(opCtx->getServiceContext()));
    return manager.refresh(
        opCtx, makePersistentSampleRequestSpec(nss, collectionUuid(opCtx, nss), sampleSize));
}

}  // namespace

TEST_F(SamplingEstimatorTest, SampleManagerGeneratesOnTheFlyWhenNoPersistedSample) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(_kTestNss,
                    {BSON("_id" << 1 << "tag" << "live"),
                     BSON("_id" << 2 << "tag" << "live"),
                     BSON("_id" << 3 << "tag" << "live"),
                     BSON("_id" << 4 << "tag" << "live")});

    auto coll = acquireCollectionForSampling(operationContext(), _kTestNss);
    MultipleCollectionAccessor colls(std::move(coll));
    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    // The collection holds more documents than the requested sample size, so this samples
    // randomly rather than scanning the whole collection.
    auto sample = manager.load(operationContext(), colls, makeSpec(_kTestNss, 3));
    ASSERT_EQUALS(sample.size(), 3u);
    for (const auto& doc : sample.docs()) {
        ASSERT_EQUALS(doc.getStringField("tag"), "live");
    }
    ASSERT_FALSE(sample.isPersisted());
    ASSERT_FALSE(sample.numPagesInFullSample().has_value());
    ASSERT_TRUE(sample.technique() == SamplingTechniqueEnum::kRandom);
}

TEST_F(SamplingEstimatorTest, SampleManagerGeneratesChunkSample) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(_kTestNss,
                    {BSON("_id" << 1),
                     BSON("_id" << 2),
                     BSON("_id" << 3),
                     BSON("_id" << 4),
                     BSON("_id" << 5),
                     BSON("_id" << 6),
                     BSON("_id" << 7),
                     BSON("_id" << 8)});

    auto coll = acquireCollectionForSampling(operationContext(), _kTestNss);
    MultipleCollectionAccessor colls(std::move(coll));
    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    auto sample = manager.load(
        operationContext(),
        colls,
        makeSpec(
            _kTestNss, 4, SamplingCEMethodEnum::kChunk, SamplingSourceEnum::kPersistentSample, 2));
    // A chunk starting at the last document of the collection cannot fill its whole chunk, so the
    // sample may be smaller than requested.
    ASSERT_GTE(sample.size(), 2u);
    ASSERT_LTE(sample.size(), 4u);
    ASSERT_TRUE(sample.technique() == SamplingTechniqueEnum::kChunk);
}

TEST_F(SamplingEstimatorTest, SampleManagerProjectedSampleOwnsFields) {
    insertDocuments(_kTestNss,
                    {BSON("_id" << 1 << "a" << 10 << "included" << true << "other" << 1),
                     BSON("_id" << 2 << "a" << 20 << "other" << 2)});
    auto coll = acquireCollectionForSampling(operationContext(), _kTestNss);
    MultipleCollectionAccessor colls(std::move(coll));
    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          /*customerQueryExpCtx=*/nullptr,
                          PSAMEQueue::get(getServiceContext()));
    auto sample = [&] {
        auto spec = makeSpec(
            _kTestNss, 10, SamplingCEMethodEnum::kRandom, SamplingSourceEnum::kOnTheFlySample);
        spec.topLevelSampleFieldNames = {"_id", "a", "included"};
        return manager.load(operationContext(), colls, spec);
    }();
    ASSERT_EQ(sample.topLevelFieldNames(), (StringSet{"_id", "a", "included"}));
}

TEST_F(SamplingEstimatorTest, SampleManagerMoreChunksThanSampleSize) {
    insertDocuments(_kTestNss, {BSON("_id" << 1), BSON("_id" << 2)});

    auto coll = acquireCollectionForSampling(operationContext(), _kTestNss);
    MultipleCollectionAccessor colls(std::move(coll));
    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          /*customerQueryExpCtx=*/nullptr,
                          PSAMEQueue::get(getServiceContext()));
    auto sample = manager.load(operationContext(),
                               colls,
                               makeSpec(_kTestNss,
                                        /*sampleSize=*/1,
                                        SamplingCEMethodEnum::kChunk,
                                        SamplingSourceEnum::kOnTheFlySample,
                                        /*numChunks=*/1000));

    ASSERT_TRUE(sample.technique() == SamplingTechniqueEnum::kChunk);
    ASSERT_EQ(sample.size(), 1u);
    ASSERT_EQ(sample.numChunks().value_or(0), 1000);
}

TEST_F(SamplingEstimatorTest, SampleManagerLimitsSamplesWhenChunkSizeRoundsUp) {
    insertDocuments(_kTestNss,
                    {BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3), BSON("_id" << 4)});

    auto coll = acquireCollectionForSampling(operationContext(), _kTestNss);
    MultipleCollectionAccessor colls(std::move(coll));
    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    auto sample = manager.load(operationContext(),
                               colls,
                               makeSpec(_kTestNss,
                                        /*sampleSize=*/3,
                                        SamplingCEMethodEnum::kChunk,
                                        SamplingSourceEnum::kOnTheFlySample,
                                        /*numChunks=*/2));

    ASSERT_TRUE(sample.technique() == SamplingTechniqueEnum::kChunk);
    ASSERT_EQ(sample.numChunks().value_or(0), 2);
    // A chunk starting at the last document can yield only one document, so
    // both chunks starting at the last document give only 2 samples.
    const bool bothStartAtLastDoc =
        sample.docs()[0].getIntField("_id") == 4 && sample.docs()[1].getIntField("_id") == 4;
    // Most importantly we have numChunks <= num docs in the sample <= sampleSize
    ASSERT_EQ(sample.size(), bothStartAtLastDoc ? 2u : 3u);
}

TEST_F(SamplingEstimatorTest, SampleManagerLoadsPersistedSample) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(_kTestNss,
                    {BSON("_id" << 1 << "tag" << "live"),
                     BSON("_id" << 2 << "tag" << "live"),
                     BSON("_id" << 3 << "tag" << "live")});
    persistSampleForTest(operationContext(),
                         _kTestNss,
                         SamplingTechniqueEnum::kRandom,
                         /*requestedSampleSize=*/2,
                         /*numDocs=*/2);

    auto coll = acquireCollectionForSampling(operationContext(), _kTestNss);
    MultipleCollectionAccessor colls(std::move(coll));
    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    auto sample = manager.load(operationContext(), colls, makeSpec(_kTestNss, 2));
    assertIsPersistedPrefix(sample, 2);
    ASSERT_EQUALS(sample.numPagesInFullSample().value_or(0), 1u);
    ASSERT_TRUE(sample.technique() == SamplingTechniqueEnum::kRandom);
}

// Regression test that loading a persisted sample never allocates memory based on its
// requestedSampleSize rather than the number of docs it actually holds.
TEST_F(SamplingEstimatorTest, SampleManagerLoadsPersistedSampleWithAnInflatedRequestedSampleSize) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(_kTestNss,
                    {BSON("_id" << 1 << "tag" << "live"),
                     BSON("_id" << 2 << "tag" << "live"),
                     BSON("_id" << 3 << "tag" << "live")});
    persistSampleForTest(operationContext(),
                         _kTestNss,
                         SamplingTechniqueEnum::kRandom,
                         /*requestedSampleSize=*/1'000'000'000'000,
                         /*numDocs=*/2);

    auto coll = acquireCollectionForSampling(operationContext(), _kTestNss);
    MultipleCollectionAccessor colls(std::move(coll));
    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    auto sample = manager.load(operationContext(), colls, makeSpec(_kTestNss, 2));
    assertIsPersistedPrefix(sample, 2);
}

TEST_F(SamplingEstimatorTest, PersistedFullCollScanSampleReportsFullCollScan) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(_kTestNss, {BSON("_id" << 1 << "tag" << "live")});
    persistSampleForTest(operationContext(),
                         _kTestNss,
                         SamplingTechniqueEnum::kRandom,
                         /*requestedSampleSize=*/2,
                         /*numDocs=*/2,
                         /*overrides=*/
                         BSON(PersistentSampleDoc::kSamplingMethodFieldName
                              << idlSerialize(SamplingTechniqueEnum::kFullCollScan)));

    auto coll = acquireCollectionForSampling(operationContext(), _kTestNss);
    MultipleCollectionAccessor colls(std::move(coll));
    // The source collection is smaller than the requested sample size, so a full coll scan sample
    // is taken.
    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    auto sample = manager.load(
        operationContext(),
        colls,
        makeSpec(
            _kTestNss, 2, SamplingCEMethodEnum::kRandom, SamplingSourceEnum::kPersistentSample));
    assertIsPersistedPrefix(sample, 2);
    ASSERT_TRUE(sample.technique() == SamplingTechniqueEnum::kFullCollScan);
}

TEST_F(SamplingEstimatorTest, SampleManagerSkipsPersistedSampleForOnTheFlySource) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(_kTestNss, {BSON("_id" << 1 << "tag" << "live")});
    persistSampleForTest(operationContext(),
                         _kTestNss,
                         SamplingTechniqueEnum::kRandom,
                         /*requestedSampleSize=*/1,
                         /*numDocs=*/1);

    auto coll = acquireCollectionForSampling(operationContext(), _kTestNss);
    MultipleCollectionAccessor colls(std::move(coll));
    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    auto sample = manager.load(
        operationContext(),
        colls,
        makeSpec(_kTestNss, 1, SamplingCEMethodEnum::kRandom, SamplingSourceEnum::kOnTheFlySample));
    ASSERT_EQUALS(sample.size(), 1u);
    ASSERT_EQUALS(sample.docs()[0].getStringField("tag"), "live");
    ASSERT_FALSE(sample.isPersisted());
}

TEST_F(SamplingEstimatorTest, SampleManagerLoadIsReusable) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(_kTestNss,
                    {BSON("_id" << 1 << "tag" << "live"), BSON("_id" << 2 << "tag" << "live")});
    const UUID uuid = [&] {
        auto srcColl = acquireCollectionForSampling(operationContext(), _kTestNss);
        return srcColl.getCollectionPtr()->uuid();
    }();
    // Create the samples collection up front without a sample for this collection; the sample is
    // inserted only after the first tryLoad(), which must miss.
    const NamespaceString samplesNss =
        NamespaceStringUtil::deserialize(_kTestNss.dbName(), kSamplesCollectionName);
    createCollAndInsertDocuments(operationContext(),
                                 samplesNss,
                                 {buildPage(UUID::gen(),
                                            {.requestedSampleSize = 2,
                                             .numPages = 1,
                                             .docs = {BSON("_id" << 100 << "tag" << "other")}})},
                                 /*clustered=*/true);

    auto coll = acquireCollectionForSampling(operationContext(), _kTestNss);
    MultipleCollectionAccessor colls(std::move(coll));
    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    const auto spec = makeSpec(_kTestNss, 2);
    auto first = manager.load(operationContext(), colls, spec);
    ASSERT_FALSE(first.isPersisted());

    // Persist a sample for the collection, then load again. The second load finds the newly
    // persisted one.
    insertDocuments(samplesNss,
                    {buildPage(uuid,
                               {.requestedSampleSize = 2,
                                .numPages = 1,
                                .docs = {BSON("_id" << 0 << "tag" << "persisted"),
                                         BSON("_id" << 1 << "tag" << "persisted")}})});
    auto second = manager.load(operationContext(), colls, spec);
    assertIsPersistedPrefix(second, 2);
}

TEST_F(SamplingEstimatorTest, SampleManagerUsesFullCollScanWhenSampleSizeCoversCollection) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(_kTestNss,
                    {BSON("_id" << 1 << "tag" << "live"), BSON("_id" << 2 << "tag" << "live")});

    auto coll = acquireCollectionForSampling(operationContext(), _kTestNss);
    MultipleCollectionAccessor colls(std::move(coll));
    // Requesting more documents than the collection holds makes a full collection scan the
    // cheapest way to produce the sample.
    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    auto sample = manager.load(
        operationContext(),
        colls,
        makeSpec(
            _kTestNss, 5, SamplingCEMethodEnum::kRandom, SamplingSourceEnum::kPersistentSample));
    ASSERT_EQUALS(sample.size(), 2u);
    ASSERT_TRUE(sample.technique() == SamplingTechniqueEnum::kFullCollScan);
}

TEST_F(SamplingEstimatorTest, SampleManagerRefreshGeneratesAndPersistsSample) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(_kTestNss,
                    {BSON("_id" << 1 << "tag" << "live"),
                     BSON("_id" << 2 << "tag" << "live"),
                     BSON("_id" << 3 << "tag" << "live"),
                     BSON("_id" << 4 << "tag" << "live")});

    // refresh() acquires the source collection itself, so the caller does not need one.
    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    const auto summary =
        manager.refresh(operationContext(),
                        makePersistentSampleRequestSpec(
                            _kTestNss, collectionUuid(operationContext(), _kTestNss), 2));
    ASSERT_OK(summary);
    ASSERT_EQUALS(summary.getValue().docsPersisted, 2u);
    ASSERT_EQUALS(summary.getValue().pagesPersisted, 1u);
    ASSERT_GREATER_THAN(summary.getValue().bytesPersisted, 0u);
    ASSERT_TRUE(summary.getValue().samplingMethod == SamplingTechniqueEnum::kRandom);

    // The persisted sample can be read back through the persistent loader.
    auto coll = acquireCollectionForSampling(operationContext(), _kTestNss);
    MultipleCollectionAccessor colls(std::move(coll));
    PersistentSampleLoader loader(operationContext(),
                                  colls,
                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                  nullptr /*customerQueryExpCtx*/);
    auto loaded = loader.tryLoad(makeSpec(_kTestNss, 2));
    ASSERT_OK(loaded.getStatus());
    ASSERT_EQUALS(loaded.getValue().size(), 2u);
    ASSERT_TRUE(loaded.getValue().isPersisted());
}

// Total size of about 10KB
constexpr int kNumMemoryLimitDocs = 10;

TEST_F(SamplingEstimatorTest, SampleManagerRefreshLogsWhenTheSampleExceedsTheMemoryLimit) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    // Lower the memory usage limit
    unittest::ServerParameterGuard limit{"internalQueryMaxMemoryUsageBytesPerOperation", 5000};
    insertDocuments(_kTestNss, makeMemoryLimitDocs(kNumMemoryLimitDocs));

    unittest::LogCaptureGuard logs;
    const auto summary = refreshRandomSample(operationContext(), _kTestNss, kNumMemoryLimitDocs);
    ASSERT_OK(summary);
    ASSERT_EQUALS(summary.getValue().docsPersisted, static_cast<size_t>(kNumMemoryLimitDocs));
    ASSERT_EQUALS(logs.countBSONContainingSubset(BSON("id" << 13839302)), 1);
}

TEST_F(SamplingEstimatorTest,
       SampleManagerRefreshLogsWhenTheSampleAndItsPagesExceedTheMemoryLimit) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    // Lower the memory usage limit such that the ~10KB sample fits, but not along with the ~10KB of
    // pages persisting it builds.
    unittest::ServerParameterGuard limit{"internalQueryMaxMemoryUsageBytesPerOperation", 15000};
    insertDocuments(_kTestNss, makeMemoryLimitDocs(kNumMemoryLimitDocs));

    unittest::LogCaptureGuard logs;
    {
        auto coll = acquireCollectionForSampling(operationContext(), _kTestNss);
        MultipleCollectionAccessor colls(std::move(coll));
        SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                              nullptr /*customerQueryExpCtx*/,
                              PSAMEQueue::get(getServiceContext()));
        const Sample sample = manager.load(operationContext(),
                                           colls,
                                           makeSpec(_kTestNss,
                                                    kNumMemoryLimitDocs,
                                                    SamplingCEMethodEnum::kRandom,
                                                    SamplingSourceEnum::kOnTheFlySample));
        ASSERT_EQUALS(sample.size(), static_cast<size_t>(kNumMemoryLimitDocs));
        // The sample alone fits under the limit.
        ASSERT_EQUALS(logs.countBSONContainingSubset(BSON("id" << 13839302)), 0);
    }

    const auto summary = refreshRandomSample(operationContext(), _kTestNss, kNumMemoryLimitDocs);
    ASSERT_OK(summary);
    ASSERT_EQUALS(summary.getValue().docsPersisted, static_cast<size_t>(kNumMemoryLimitDocs));
    // Persisting the pages exceeds the limit.
    ASSERT_EQUALS(logs.countBSONContainingSubset(BSON("id" << 13839302)), 1);
}

TEST_F(SamplingEstimatorTest, SampleManagerLoadLogsWhenThePersistedSampleExceedsTheMemoryLimit) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    // Lower the memory usage limit such that a 2-doc on-the-fly sample fits, but not the ~4KB page
    // of the persisted sample.
    unittest::ServerParameterGuard limit{"internalQueryMaxMemoryUsageBytesPerOperation", 1024};
    insertDocuments(_kTestNss,
                    {BSON("_id" << 1 << "tag" << "live"),
                     BSON("_id" << 2 << "tag" << "live"),
                     BSON("_id" << 3 << "tag" << "live")});
    persistSampleForTest(operationContext(),
                         _kTestNss,
                         SamplingTechniqueEnum::kRandom,
                         /*requestedSampleSize=*/200,
                         /*numDocs=*/200);

    auto coll = acquireCollectionForSampling(operationContext(), _kTestNss);
    MultipleCollectionAccessor colls(std::move(coll));
    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    unittest::LogCaptureGuard logs;
    // The on-the-fly sample fits under the limit, so the log below comes from the persisted page.
    ASSERT_EQUALS(manager
                      .load(operationContext(),
                            colls,
                            makeSpec(_kTestNss,
                                     2,
                                     SamplingCEMethodEnum::kRandom,
                                     SamplingSourceEnum::kOnTheFlySample))
                      .size(),
                  2u);
    ASSERT_EQUALS(logs.countBSONContainingSubset(BSON("id" << 13839302)), 0);

    const Sample persisted = manager.load(operationContext(), colls, makeSpec(_kTestNss, 2));
    ASSERT_TRUE(persisted.isPersisted());
    ASSERT_EQUALS(persisted.size(), 2u);
    ASSERT_EQUALS(logs.countBSONContainingSubset(BSON("id" << 13839302)), 1);
}

TEST(Sample, MemoryBytesSumsTheDocSizes) {
    // 14 and 21 bytes.
    const Sample sample = Sample::makeOnTheFly({BSON("_id" << 1), BSON("_id" << 2 << "a" << 3)},
                                               SamplingTechniqueEnum::kRandom);
    ASSERT_EQUALS(sample.memoryBytes(), 14 + 21);
}

TEST_F(SamplingEstimatorTest, SampleManagerSamplesChargeTheirMemoryUntilDestroyed) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(_kTestNss, makeMemoryLimitDocs(kNumMemoryLimitDocs));
    persistSampleForTest(operationContext(),
                         _kTestNss,
                         SamplingTechniqueEnum::kRandom,
                         /*requestedSampleSize=*/200,
                         /*numDocs=*/200);
    auto coll = acquireCollectionForSampling(operationContext(), _kTestNss);
    MultipleCollectionAccessor colls(std::move(coll));
    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    OperationMemoryUsageTracker* opTracker =
        OperationMemoryUsageTracker::getOperationMemoryUsageTracker(operationContext());
    const int64_t before = opTracker->inUseTrackedMemoryBytes();
    const int64_t peakBefore = opTracker->peakTrackedMemoryBytes();
    {
        const Sample persisted = manager.load(operationContext(), colls, makeSpec(_kTestNss, 2));
        ASSERT_TRUE(persisted.isPersisted());
        ASSERT_GREATER_THAN(opTracker->peakTrackedMemoryBytes(), peakBefore);
        ASSERT_GREATER_THAN(opTracker->peakTrackedMemoryBytes(), before + persisted.memoryBytes());
        ASSERT_EQUALS(opTracker->inUseTrackedMemoryBytes() - before, persisted.memoryBytes());

        const Sample onTheFly = manager.load(operationContext(),
                                             colls,
                                             makeSpec(_kTestNss,
                                                      kNumMemoryLimitDocs,
                                                      SamplingCEMethodEnum::kRandom,
                                                      SamplingSourceEnum::kOnTheFlySample));
        ASSERT_FALSE(onTheFly.isPersisted());
        ASSERT_EQUALS(opTracker->inUseTrackedMemoryBytes() - before,
                      persisted.memoryBytes() + onTheFly.memoryBytes());
    }
    // Destroying the samples releases their charges.
    ASSERT_EQUALS(opTracker->inUseTrackedMemoryBytes(), before);
}

TEST_F(SamplingEstimatorTest, SampleManagerRefreshShufflesFullCollScanSample) {
    // TODO SERVER-135439: Remove once featureFlagPersistentStats is enabled by default.
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    constexpr int kNumDocs = 50;
    std::vector<BSONObj> docs;
    std::vector<int> collectionOrderIds;
    for (int i = 0; i < kNumDocs; ++i) {
        docs.push_back(BSON("_id" << i));
        collectionOrderIds.push_back(i);
    }
    insertDocuments(_kTestNss, docs);

    // The requested size covers the collection, so the whole collection is sampled.
    const auto summary = refreshRandomSample(operationContext(), _kTestNss, 100);
    ASSERT_OK(summary);
    ASSERT_TRUE(summary.getValue().samplingMethod == SamplingTechniqueEnum::kFullCollScan);

    const auto ids = persistedSampleDocIds(
        operationContext(),
        NamespaceStringUtil::deserialize(_kTestNss.dbName(), kSamplesCollectionName));
    ASSERT_NE(ids, collectionOrderIds);
    ASSERT_TRUE(std::is_permutation(ids.begin(), ids.end(), collectionOrderIds.begin()));
}

TEST_F(SamplingEstimatorTest, SampleManagerRefreshFailsIfCollectionDoesNotExist) {
    const auto noSuchNss = NamespaceString::createNamespaceString_forTest("TestDB", "NoSuchColl");
    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    ASSERT_THROWS_CODE(manager.refresh(operationContext(),
                                       makePersistentSampleRequestSpec(noSuchNss, UUID::gen(), 10)),
                       DBException,
                       ErrorCodes::CollectionUUIDMismatch);
}

TEST_F(SamplingEstimatorTest, SampleManagerRefreshFailsIfCollectionWasRecreated) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(_kTestNss, {BSON("_id" << 1), BSON("_id" << 2)});
    const UUID originalUuid = collectionUuid(operationContext(), _kTestNss);

    {
        repl::UnreplicatedWritesBlock noRepl(operationContext());
        ASSERT_OK(storageInterface()->dropCollection(operationContext(), _kTestNss));
        ASSERT_OK(storageInterface()->createCollection(
            operationContext(), _kTestNss, CollectionOptions()));
    }
    insertDocuments(_kTestNss, {BSON("_id" << 1), BSON("_id" << 2)});

    const UUID replacementUuid = collectionUuid(operationContext(), _kTestNss);
    ASSERT_NE(originalUuid, replacementUuid);

    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));

    ASSERT_THROWS_CODE(manager.refresh(operationContext(),
                                       makePersistentSampleRequestSpec(_kTestNss, originalUuid, 2)),
                       DBException,
                       ErrorCodes::CollectionUUIDMismatch);
    ASSERT_OK(manager.refresh(operationContext(),
                              makePersistentSampleRequestSpec(_kTestNss, replacementUuid, 2)));
}

TEST_F(SamplingEstimatorTest, SampleManagerRefreshFailsOnTimeseriesCollection) {
    const auto timeseriesNss =
        NamespaceString::createNamespaceString_forTest("TestDB", "TimeseriesColl");
    CollectionOptions options;
    options.timeseries = TimeseriesOptions(/*timeField=*/"time");
    ASSERT_OK(storageInterface()->createCollection(operationContext(), timeseriesNss, options));

    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    ASSERT_THROWS_CODE(
        manager.refresh(operationContext(),
                        makePersistentSampleRequestSpec(
                            timeseriesNss, collectionUuid(operationContext(), timeseriesNss), 10)),
        DBException,
        ErrorCodes::IllegalOperation);
}

TEST_F(SamplingEstimatorTest, SampleManagerRefreshFailsOnUnreplicatedCollection) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    const auto localNss = NamespaceString::createNamespaceString_forTest("local", "LocalColl");
    ASSERT_FALSE(localNss.isReplicated());
    ASSERT_OK(storageInterface()->createCollection(operationContext(), localNss, {}));
    insertDocuments(localNss, {BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)});

    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    ASSERT_THROWS_CODE(
        manager.refresh(operationContext(),
                        makePersistentSampleRequestSpec(
                            localNss, collectionUuid(operationContext(), localNss), 2)),
        DBException,
        ErrorCodes::IllegalOperation);

    // Nothing was persisted, so the samples collection was never created.
    const auto samplesNss =
        NamespaceStringUtil::deserialize(localNss.dbName(), kSamplesCollectionName);
    ASSERT_EQUALS(countSamplesCollDocs(operationContext(), samplesNss), 0u);
}

TEST_F(SamplingEstimatorTest, SampleManagerRefreshReplacesMatchingSample) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(_kTestNss,
                    {BSON("_id" << 1 << "tag" << "first"),
                     BSON("_id" << 2 << "tag" << "first"),
                     BSON("_id" << 3 << "tag" << "first")});
    const NamespaceString samplesNss =
        NamespaceStringUtil::deserialize(_kTestNss.dbName(), kSamplesCollectionName);

    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    const SampleSpec spec = makePersistentSampleRequestSpec(
        _kTestNss, collectionUuid(operationContext(), _kTestNss), 2);
    const auto summary = manager.refresh(operationContext(), spec);
    ASSERT_OK(summary);
    ASSERT_EQUALS(summary.getValue().docsPersisted, 2u);
    ASSERT_EQUALS(summary.getValue().pagesPersisted, 1u);
    ASSERT_GREATER_THAN(summary.getValue().bytesPersisted, 0u);
    ASSERT_TRUE(summary.getValue().samplingMethod == SamplingTechniqueEnum::kRandom);
    ASSERT_EQUALS(countSamplesCollDocs(operationContext(), samplesNss), 1u);

    // Collect a different sample with the same identity and persist it: it must replace the
    // existing pages, not add to them (a clustered collection would reject a duplicate _id).
    DBDirectClient client(operationContext());
    client.remove(_kTestNss, BSONObj());
    insertDocuments(_kTestNss,
                    {BSON("_id" << 4 << "tag" << "second"),
                     BSON("_id" << 5 << "tag" << "second"),
                     BSON("_id" << 6 << "tag" << "second")});
    ASSERT_OK(manager.refresh(operationContext(), spec));
    ASSERT_EQUALS(countSamplesCollDocs(operationContext(), samplesNss), 1u);

    // Read the sample back through the persistent loader.
    auto coll = acquireCollectionForSampling(operationContext(), _kTestNss);
    MultipleCollectionAccessor colls(std::move(coll));
    PersistentSampleLoader loader(operationContext(),
                                  colls,
                                  PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                                  nullptr /*customerQueryExpCtx*/);
    auto loaded = loader.tryLoad(makeSpec(_kTestNss, 2));
    ASSERT_OK(loaded.getStatus());
    ASSERT_EQUALS(loaded.getValue().size(), 2u);
    for (const auto& doc : loaded.getValue().docs()) {
        ASSERT_EQUALS(doc.getStringField("tag"), "second");
    }
}

TEST_F(SamplingEstimatorTest, SampleManagerFirstRefreshWritesGenerationOne) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(_kTestNss, {BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)});
    const UUID uuid =
        acquireCollectionForSampling(operationContext(), _kTestNss).getCollectionPtr()->uuid();
    const auto samplesNss =
        NamespaceStringUtil::deserialize(_kTestNss.dbName(), kSamplesCollectionName);
    const auto summary = refreshRandomSample(operationContext(), _kTestNss, /*sampleSize=*/2);
    ASSERT_OK(summary);
    ASSERT_EQ(summary.getValue().genId, 1u);
    ASSERT_EQ(samplesCollIds(operationContext(), samplesNss),
              std::set<std::string>{makePersistentSampleId(uuid, /*pageNo=*/0, /*genId=*/1)});
}

TEST_F(SamplingEstimatorTest, SampleManagerRefreshWritesTheNextGenerationAndDeletesThePreviousOne) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(_kTestNss, {BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)});
    const UUID uuid =
        acquireCollectionForSampling(operationContext(), _kTestNss).getCollectionPtr()->uuid();
    const auto samplesNss =
        NamespaceStringUtil::deserialize(_kTestNss.dbName(), kSamplesCollectionName);
    for (uint64_t expectedGenId = 1; expectedGenId <= 3; ++expectedGenId) {
        const auto summary = refreshRandomSample(operationContext(), _kTestNss, /*sampleSize=*/2);
        ASSERT_OK(summary);
        ASSERT_EQ(summary.getValue().genId, expectedGenId);
        ASSERT_EQ(samplesCollIds(operationContext(), samplesNss),
                  std::set<std::string>{makePersistentSampleId(uuid, /*pageNo=*/0, expectedGenId)});
    }
}

TEST_F(SamplingEstimatorTest, SampleManagerRefreshComparesGenIdsAsNumbers) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(_kTestNss, {BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)});
    const UUID uuid =
        acquireCollectionForSampling(operationContext(), _kTestNss).getCollectionPtr()->uuid();
    const auto samplesNss =
        NamespaceStringUtil::deserialize(_kTestNss.dbName(), kSamplesCollectionName);
    createCollAndInsertDocuments(operationContext(),
                                 samplesNss,
                                 {buildPage(uuid, {.genId = 9}), buildPage(uuid, {.genId = 10})},
                                 /*clustered=*/true);

    const auto summary = refreshRandomSample(operationContext(), _kTestNss, /*sampleSize=*/2);
    ASSERT_OK(summary);
    ASSERT_EQ(summary.getValue().genId, 11u);
    ASSERT_EQ(samplesCollIds(operationContext(), samplesNss),
              std::set<std::string>{makePersistentSampleId(uuid, /*pageNo=*/0, 11)});
}

TEST_F(SamplingEstimatorTest, SampleManagerRefreshReplacesEveryExistingGeneration) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(_kTestNss, {BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)});
    const UUID uuid =
        acquireCollectionForSampling(operationContext(), _kTestNss).getCollectionPtr()->uuid();
    const auto samplesNss =
        NamespaceStringUtil::deserialize(_kTestNss.dbName(), kSamplesCollectionName);
    createCollAndInsertDocuments(operationContext(),
                                 samplesNss,
                                 {buildPage(uuid),
                                  buildPage(uuid, {.genId = 4, .numPages = 2}),
                                  buildPage(uuid, {.genId = 9}),
                                  buildPage(uuid, {.genId = 99})},
                                 /*clustered=*/true);

    const auto summary = refreshRandomSample(operationContext(), _kTestNss, /*sampleSize=*/2);
    ASSERT_OK(summary);
    ASSERT_EQ(summary.getValue().genId, 100u);
    ASSERT_EQ(samplesCollIds(operationContext(), samplesNss),
              std::set<std::string>{makePersistentSampleId(uuid, /*pageNo=*/0, 100)});
}

TEST_F(SamplingEstimatorTest, SampleManagerRefreshLeavesOtherCollectionsSamplesUntouched) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(_kTestNss, {BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)});
    const UUID uuid =
        acquireCollectionForSampling(operationContext(), _kTestNss).getCollectionPtr()->uuid();
    const auto samplesNss =
        NamespaceStringUtil::deserialize(_kTestNss.dbName(), kSamplesCollectionName);
    const UUID otherUuid = UUID::gen();
    createCollAndInsertDocuments(
        operationContext(),
        samplesNss,
        {buildPage(uuid, {.genId = 5}), buildPage(otherUuid, {.genId = 7})},
        /*clustered=*/true);

    const auto summary = refreshRandomSample(operationContext(), _kTestNss, /*sampleSize=*/2);
    ASSERT_OK(summary);
    ASSERT_EQ(summary.getValue().genId, 6u);
    ASSERT_EQ(samplesCollIds(operationContext(), samplesNss),
              (std::set<std::string>{makePersistentSampleId(uuid, /*pageNo=*/0, 6),
                                     makePersistentSampleId(otherUuid, /*pageNo=*/0, 7)}));
}

TEST_F(SamplingEstimatorTest, SampleManagerRefreshDeletesPageWithoutGenId) {
    // TODO SERVER-135439: Remove once featureFlagPersistentStats is enabled by default.
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(_kTestNss, {BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)});
    const UUID uuid =
        acquireCollectionForSampling(operationContext(), _kTestNss).getCollectionPtr()->uuid();
    const auto samplesNss =
        NamespaceStringUtil::deserialize(_kTestNss.dbName(), kSamplesCollectionName);
    const std::string genIdlessId = makePersistentSampleAllGenerationsIdRange(uuid).first +
        std::string(kPersistentSamplePageNoWidth, '0');
    createCollAndInsertDocuments(
        operationContext(),
        samplesNss,
        {buildPersistentSampleDoc(uuid,
                                  SamplingTechniqueEnum::kRandom,
                                  /*requestedSampleSize=*/2,
                                  /*docs=*/{},
                                  kPersistentSampleSchemaVersion,
                                  /*overrides=*/BSON("_id" << genIdlessId))},
        /*clustered=*/true);

    // Refreshing over the page without a gen_id fires a tassertedNoThrow tripwire. The guard checks
    // it fires exactly once and excuses it so the test binary doesn't abort at exit.
    unittest::TassertGuard tassertGuard(1);
    const auto summary = refreshRandomSample(operationContext(), _kTestNss, /*sampleSize=*/2);
    ASSERT_OK(summary);
    ASSERT_EQ(summary.getValue().genId, 1u);
    ASSERT_EQ(samplesCollIds(operationContext(), samplesNss),
              std::set<std::string>{makePersistentSampleId(uuid, /*pageNo=*/0, /*genId=*/1)});
}

TEST_F(SamplingEstimatorTest, SampleManagerFallsBackToOnTheFlyWhenNoGenerationIsComplete) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(_kTestNss,
                    {BSON("_id" << 1 << "tag" << "live"),
                     BSON("_id" << 2 << "tag" << "live"),
                     BSON("_id" << 3 << "tag" << "live")});
    const UUID uuid = [&] {
        auto srcColl = acquireCollectionForSampling(operationContext(), _kTestNss);
        return srcColl.getCollectionPtr()->uuid();
    }();
    createCollAndInsertDocuments(
        operationContext(),
        NamespaceStringUtil::deserialize(_kTestNss.dbName(), kSamplesCollectionName),
        {buildPage(uuid, {.requestedSampleSize = 2, .genId = 1, .pageNo = 1, .numPages = 2}),
         buildPage(uuid, {.requestedSampleSize = 2, .genId = 2, .pageNo = 0, .numPages = 2})},
        /*clustered=*/true);

    auto coll = acquireCollectionForSampling(operationContext(), _kTestNss);
    MultipleCollectionAccessor colls(std::move(coll));
    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    auto sample = manager.load(operationContext(), colls, makeSpec(_kTestNss, 2));
    ASSERT_FALSE(sample.isPersisted());
    for (const auto& doc : sample.docs()) {
        ASSERT_EQUALS(doc.getStringField("tag"), "live");
    }
}

TEST_F(SamplingEstimatorTest, SampleManagerRefreshReplacesSampleOfDifferentSize) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    std::vector<BSONObj> sourceDocs;
    for (int i = 0; i < 20; ++i) {
        sourceDocs.push_back(BSON("_id" << i));
    }
    insertDocuments(_kTestNss, sourceDocs);
    const NamespaceString samplesNss =
        NamespaceStringUtil::deserialize(_kTestNss.dbName(), kSamplesCollectionName);

    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    ASSERT_OK(manager.refresh(operationContext(),
                              makePersistentSampleRequestSpec(
                                  _kTestNss, collectionUuid(operationContext(), _kTestNss), 2)));
    ASSERT_EQUALS(countSamplesCollDocs(operationContext(), samplesNss), 1u);

    // A refresh with a different size replaces the existing sample
    ASSERT_OK(manager.refresh(operationContext(),
                              makePersistentSampleRequestSpec(
                                  _kTestNss, collectionUuid(operationContext(), _kTestNss), 10)));
    ASSERT_EQUALS(countSamplesCollDocs(operationContext(), samplesNss), 1u);

    auto coll = acquireCollectionForSampling(operationContext(), _kTestNss);
    MultipleCollectionAccessor colls(std::move(coll));
    auto loaded = manager.load(operationContext(), colls, makeSpec(_kTestNss, 10));
    ASSERT_TRUE(loaded.isPersisted());
    ASSERT_TRUE(loaded.technique() == SamplingTechniqueEnum::kRandom);
    ASSERT_EQ(loaded.size(), 10u);
}

TEST_F(SamplingEstimatorTest, SampleManagerRefreshesAllSamplesForColl) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(_kTestNss,
                    {BSON("_id" << 1 << "tag" << "after"), BSON("_id" << 2 << "tag" << "after")});
    const UUID uuid = collectionUuid(operationContext(), _kTestNss);
    const NamespaceString samplesNss =
        NamespaceStringUtil::deserialize(_kTestNss.dbName(), kSamplesCollectionName);
    // A sample taken before the documents changed, and a spurious one like the incomplete
    // generation an interrupted refresh leaves behind.
    createCollAndInsertDocuments(operationContext(),
                                 samplesNss,
                                 {buildPage(uuid,
                                            {.docs = {BSON("_id" << 1 << "tag" << "before"),
                                                      BSON("_id" << 2 << "tag" << "before")}}),
                                  buildPage(uuid, {.genId = 2, .numPages = 2})},
                                 /*clustered=*/true);

    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    ASSERT_OK(manager.refreshAllStatsForColl(operationContext(),
                                             NamespaceStringOrUUID(_kTestNss.dbName(), uuid)));

    ASSERT_EQ(samplesCollIds(operationContext(), samplesNss),
              std::set<std::string>{makePersistentSampleId(uuid, /*pageNo=*/0, /*genId=*/3)});
    const auto pages =
        PersistentSampleLoader::loadRawPersistentSamplePages(operationContext(), _kTestNss);
    ASSERT_OK(pages);
    size_t sampleDocCount = 0;
    for (const auto& page : pages.getValue()) {
        const auto parsed = parsePersistentSample(page);
        ASSERT_OK(parsed);
        for (const auto& doc : parsed.getValue().getDocs()) {
            ++sampleDocCount;
            ASSERT_EQ(doc.getStringField("tag"), "after");
        }
    }
    ASSERT_EQ(sampleDocCount, 2u);
}

TEST_F(SamplingEstimatorTest, SampleManagerDoesNotCreateSampleIfNoneIsPersisted) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    insertDocuments(_kTestNss, {BSON("_id" << 1), BSON("_id" << 2)});
    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));

    ASSERT_OK(manager.refreshAllStatsForColl(
        operationContext(),
        NamespaceStringOrUUID(_kTestNss.dbName(), collectionUuid(operationContext(), _kTestNss))));
    const NamespaceString samplesNss =
        NamespaceStringUtil::deserialize(_kTestNss.dbName(), kSamplesCollectionName);
    ASSERT_EQ(countSamplesCollDocs(operationContext(), samplesNss), 0u);
}

TEST_F(SamplingEstimatorTest, SampleManagerDoesNotCreateSampleIfOnlyOtherCollectionsHaveOne) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    const auto createCollection = [&](const NamespaceString& nss, const UUID& uuid) {
        CollectionOptions options;
        options.uuid = uuid;
        ASSERT_OK(storageInterface()->createCollection(operationContext(), nss, options));
        insertDocuments(nss, {BSON("_id" << 1), BSON("_id" << 2)});
    };
    // Sample page _ids start with the collection UUID, so the pages of the before and after
    // collections sort on both sides of the target's _id range.
    const auto beforeNss = NamespaceString::createNamespaceString_forTest("TestDB", "BeforeColl");
    const auto targetNss = NamespaceString::createNamespaceString_forTest("TestDB", "TargetColl");
    const auto afterNss = NamespaceString::createNamespaceString_forTest("TestDB", "AfterColl");
    const UUID targetUuid = uassertStatusOK(UUID::parse("00000000-0000-0000-0000-000000000002"));
    createCollection(beforeNss,
                     uassertStatusOK(UUID::parse("00000000-0000-0000-0000-000000000001")));
    createCollection(targetNss, targetUuid);
    createCollection(afterNss,
                     uassertStatusOK(UUID::parse("00000000-0000-0000-0000-000000000003")));
    ASSERT_OK(refreshRandomSample(operationContext(), beforeNss, 10));
    ASSERT_OK(refreshRandomSample(operationContext(), afterNss, 10));
    const NamespaceString samplesNss =
        NamespaceStringUtil::deserialize(targetNss.dbName(), kSamplesCollectionName);
    const auto sampledIds = samplesCollIds(operationContext(), samplesNss);
    ASSERT_EQ(sampledIds.size(), 2u);

    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    ASSERT_OK(manager.refreshAllStatsForColl(
        operationContext(), NamespaceStringOrUUID(targetNss.dbName(), targetUuid)));
    ASSERT_EQ(samplesCollIds(operationContext(), samplesNss), sampledIds);
}

TEST_F(SamplingEstimatorTest, SampleManagerIgnoresUnknownCollectionUuid) {
    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));

    ASSERT_OK(manager.refreshAllStatsForColl(
        operationContext(), NamespaceStringOrUUID(_kTestNss.dbName(), UUID::gen())));
}

TEST_F(SamplingEstimatorTest, SampleManagerRefreshAllStatsForCollRequiresAUuid) {
    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));

    ASSERT_TASSERT_CODE(
        manager.refreshAllStatsForColl(operationContext(), NamespaceStringOrUUID(_kTestNss)),
        13542600);
}

TEST_F(SamplingEstimatorTest, SampleManagerRefreshAlwaysRequestsRandomSample) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", true};
    std::vector<BSONObj> sourceDocs;
    for (int i = 0; i < 20; ++i) {
        sourceDocs.push_back(BSON("_id" << i));
    }
    insertDocuments(_kTestNss, sourceDocs);
    const NamespaceString samplesNss =
        NamespaceStringUtil::deserialize(_kTestNss.dbName(), kSamplesCollectionName);

    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    ASSERT_OK(manager.refresh(operationContext(),
                              makePersistentSampleRequestSpec(
                                  _kTestNss, collectionUuid(operationContext(), _kTestNss), 10)));
    ASSERT_EQUALS(countSamplesCollDocs(operationContext(), samplesNss), 1u);

    DBDirectClient client(operationContext());
    auto swParsed = parsePersistentSample(client.findOne(samplesNss, BSONObj{}));
    ASSERT_OK(swParsed.getStatus());
    ASSERT_TRUE(swParsed.getValue().getRequestedSamplingMethod() == SamplingTechniqueEnum::kRandom);
}

TEST(SampleSpecTest, MakePersistentSampleRequestSpec) {
    const auto nss = NamespaceString::createNamespaceString_forTest("TestDB", "TestColl");
    const auto uuid = UUID::gen();
    const SampleSpec spec = makePersistentSampleRequestSpec(nss, uuid, 10);
    ASSERT_EQ(spec.nss, nss);
    ASSERT_EQ(spec.requestedSampleSize, 10u);
    ASSERT_TRUE(spec.sampleGenerationMethod == SamplingCEMethodEnum::kRandom);
    ASSERT_FALSE(spec.numChunks);
    ASSERT_TRUE(spec.samplingSource == SamplingSourceEnum::kOnTheFlySample);
    ASSERT_TRUE(spec.topLevelSampleFieldNames.empty());
    ASSERT_EQ(spec.expectedUuid, uuid);
}

using SampleManagerDeathTest = SamplingEstimatorTest;

DEATH_TEST_F(SampleManagerDeathTest, RefreshRejectsChunkSample, "13097203") {
    SampleManager manager(PlanYieldPolicy::YieldPolicy::YIELD_AUTO,
                          nullptr /*customerQueryExpCtx*/,
                          PSAMEQueue::get(getServiceContext()));
    SampleSpec spec = makePersistentSampleRequestSpec(
        _kTestNss, collectionUuid(operationContext(), _kTestNss), 10);
    spec.sampleGenerationMethod = SamplingCEMethodEnum::kChunk;
    manager.refresh(operationContext(), spec).getStatus().ignore();
}


TEST_F(SamplingEstimatorTest, PersistentSampleSizeServesBothTheCostBasedRankerAndTheJoinOptimizer) {
    {
        unittest::ServerParameterGuard cbrSize{"internalSamplingSizeOverride", 500};
        unittest::ServerParameterGuard joinSize{"internalJoinPlanSamplingSize", 100};
        ASSERT_EQ(defaultPersistentSampleSize(), 500u);
    }
    {
        unittest::ServerParameterGuard cbrSize{"internalSamplingSizeOverride", 100};
        unittest::ServerParameterGuard joinSize{"internalJoinPlanSamplingSize", 500};
        ASSERT_EQ(defaultPersistentSampleSize(), 500u);
    }
}

// ── Requests to PSAME to persist a sample ─────────────────────────────────────────────────────

namespace {

using testing::_;
using testing::Return;
using testing::StrictMock;

UUID getCollectionUuid(OperationContext* opCtx, const NamespaceString& nss) {
    return acquireCollectionForSampling(opCtx, nss).getCollectionPtr()->uuid();
}

/**
 * Loads a sample for 'spec' as the planner does, through a SampleManager that sends its requests to
 * persist samples to 'psameQueue'.
 */
Sample loadSample(OperationContext* opCtx, const SampleSpec& spec, PSAMEQueue& psameQueue) {
    auto coll = acquireCollectionForSampling(opCtx, spec.nss);
    MultipleCollectionAccessor colls(std::move(coll));
    SampleManager manager(
        PlanYieldPolicy::YieldPolicy::YIELD_AUTO, nullptr /*customerQueryExpCtx*/, psameQueue);
    return manager.load(opCtx, colls, spec);
}

}  // namespace

TEST_F(SamplingEstimatorTest, SampleManagerRequestsPersistenceWhenNoSampleIsPersisted) {
    ScopedEnablePSAME psameEnabled;
    insertDocuments(_kTestNss, {BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)});
    StrictMock<MockPSAMEQueue> psameQueue;
    EXPECT_CALL(psameQueue,
                tryPush(IsSamplePersistenceRequest(_kTestNss,
                                                   getCollectionUuid(operationContext(), _kTestNss),
                                                   defaultPersistentSampleSize())))
        .WillOnce(Return(true));

    auto sample = loadSample(operationContext(), makeSpec(_kTestNss, 2), psameQueue);
    ASSERT_FALSE(sample.isPersisted());
    ASSERT_EQ(sample.size(), 2u);
}

TEST_F(SamplingEstimatorTest, SampleManagerSkipsPersistedLoadAndPersistenceRequestWhenDisabled) {
    ScopedEnablePSAME psameEnabled;
    unittest::ServerParameterGuard disabled{"internalQueryDisablePersistentStats", true};
    insertDocuments(_kTestNss,
                    {BSON("_id" << 1 << "tag" << "live"),
                     BSON("_id" << 2 << "tag" << "live"),
                     BSON("_id" << 3 << "tag" << "live")});
    persistSampleForTest(operationContext(),
                         _kTestNss,
                         SamplingTechniqueEnum::kRandom,
                         /*requestedSampleSize=*/2,
                         /*numDocs=*/2);
    StrictMock<MockPSAMEQueue> psameQueue;

    // StrictMock fails if tryPush() is called.
    auto sample = loadSample(operationContext(), makeSpec(_kTestNss, 2), psameQueue);
    ASSERT_FALSE(sample.isPersisted());
    ASSERT_EQ(sample.size(), 2u);
    for (const auto& doc : sample.docs()) {
        ASSERT_EQ(doc.getStringField("tag"), "live");
    }
}

TEST_F(SamplingEstimatorTest, SampleManagerRequestsPersistenceWhenNoGenerationIsComplete) {
    ScopedEnablePSAME psameEnabled;
    insertDocuments(_kTestNss, {BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)});
    const UUID uuid = getCollectionUuid(operationContext(), _kTestNss);
    // The only generation is missing its second page, as while it is still being written.
    createCollAndInsertDocuments(
        operationContext(),
        NamespaceStringUtil::deserialize(_kTestNss.dbName(), kSamplesCollectionName),
        {buildPage(uuid, {.requestedSampleSize = 2, .pageNo = 0, .numPages = 2})},
        /*clustered=*/true);
    StrictMock<MockPSAMEQueue> psameQueue;
    EXPECT_CALL(psameQueue,
                tryPush(IsSamplePersistenceRequest(_kTestNss, uuid, defaultPersistentSampleSize())))
        .WillOnce(Return(true));

    ASSERT_FALSE(loadSample(operationContext(), makeSpec(_kTestNss, 2), psameQueue).isPersisted());
}

TEST_F(SamplingEstimatorTest, SampleManagerRequestsPersistenceWhenThePersistedSampleIsTooSmall) {
    ScopedEnablePSAME psameEnabled;
    insertDocuments(_kTestNss, {BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)});
    persistSampleForTest(operationContext(),
                         _kTestNss,
                         SamplingTechniqueEnum::kRandom,
                         /*requestedSampleSize=*/1,
                         /*numDocs=*/1);
    StrictMock<MockPSAMEQueue> psameQueue;
    EXPECT_CALL(psameQueue,
                tryPush(IsSamplePersistenceRequest(_kTestNss,
                                                   getCollectionUuid(operationContext(), _kTestNss),
                                                   defaultPersistentSampleSize())))
        .WillOnce(Return(true));

    ASSERT_FALSE(loadSample(operationContext(), makeSpec(_kTestNss, 2), psameQueue).isPersisted());
}

TEST_F(SamplingEstimatorTest, SampleManagerRequestsPersistenceOfWholeDocumentsForAProjectedLoad) {
    ScopedEnablePSAME psameEnabled;
    insertDocuments(_kTestNss,
                    {BSON("_id" << 1 << "a" << 1 << "b" << 1),
                     BSON("_id" << 2 << "a" << 2 << "b" << 2),
                     BSON("_id" << 3 << "a" << 3 << "b" << 3)});
    StrictMock<MockPSAMEQueue> psameQueue;
    EXPECT_CALL(psameQueue,
                tryPush(IsSamplePersistenceRequest(_kTestNss,
                                                   getCollectionUuid(operationContext(), _kTestNss),
                                                   defaultPersistentSampleSize())))
        .WillOnce(Return(true));

    // This load only needs field 'a', but the persisted sample serves every consumer.
    auto spec = makeSpec(_kTestNss, 2);
    spec.topLevelSampleFieldNames = {"a"};
    ASSERT_FALSE(loadSample(operationContext(), spec, psameQueue).isPersisted());
}

TEST_F(SamplingEstimatorTest, SampleManagerRequestsPersistenceOfARandomSampleForAChunkLoad) {
    ScopedEnablePSAME psameEnabled;
    std::vector<BSONObj> docs;
    for (int i = 0; i < 8; ++i) {
        docs.push_back(BSON("_id" << i));
    }
    insertDocuments(_kTestNss, docs);
    StrictMock<MockPSAMEQueue> psameQueue;
    EXPECT_CALL(psameQueue,
                tryPush(IsSamplePersistenceRequest(_kTestNss,
                                                   getCollectionUuid(operationContext(), _kTestNss),
                                                   defaultPersistentSampleSize())))
        .WillOnce(Return(true));

    ASSERT_FALSE(loadSample(operationContext(),
                            makeSpec(_kTestNss,
                                     4,
                                     SamplingCEMethodEnum::kChunk,
                                     SamplingSourceEnum::kPersistentSample,
                                     /*numChunks=*/2),
                            psameQueue)
                     .isPersisted());
}

TEST_F(SamplingEstimatorTest, SampleManagerRequestsPersistenceOfTheDefaultSampleSizeForAnyLoad) {
    ScopedEnablePSAME psameEnabled;
    unittest::ServerParameterGuard cbrSize{"internalSamplingSizeOverride", 10};
    unittest::ServerParameterGuard joinSize{"internalJoinPlanSamplingSize", 20};
    insertDocuments(_kTestNss, {BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)});
    StrictMock<MockPSAMEQueue> psameQueue;
    EXPECT_CALL(psameQueue,
                tryPush(IsSamplePersistenceRequest(_kTestNss,
                                                   getCollectionUuid(operationContext(), _kTestNss),
                                                   /*requestedSampleSize=*/20)))
        .Times(2)
        .WillRepeatedly(Return(true));

    // A load larger than the persistent sample size, as its query settings may ask for, misses
    // even once that sample is persisted, so it doesn't change the size to persist.
    ASSERT_FALSE(loadSample(operationContext(), makeSpec(_kTestNss, 50), psameQueue).isPersisted());
    // Note, not persisted since the queue is not being worked on.
    ASSERT_FALSE(loadSample(operationContext(), makeSpec(_kTestNss, 5), psameQueue).isPersisted());
}

TEST_F(SamplingEstimatorTest, SampleManagerRequestsPersistenceOfTheSizeTheCollectionConfigures) {
    ScopedEnablePSAME psameEnabled;
    unittest::ServerParameterGuard cbrSize{"internalSamplingSizeOverride", 10};
    unittest::ServerParameterGuard joinSize{"internalJoinPlanSamplingSize", 20};
    const auto configuredNss =
        NamespaceString::createNamespaceString_forTest("TestDB", "Configured");
    PersistentStatsSamplesConfig samples;
    samples.setSampleSize(50);
    PersistentStatsConfig config;
    config.setSamples(samples);
    CollectionOptions options;
    options.persistentStatsConfig = config;
    ASSERT_OK(storageInterface()->createCollection(operationContext(), configuredNss, options));
    insertDocuments(configuredNss, {BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)});
    StrictMock<MockPSAMEQueue> psameQueue;
    EXPECT_CALL(
        psameQueue,
        tryPush(IsSamplePersistenceRequest(configuredNss,
                                           getCollectionUuid(operationContext(), configuredNss),
                                           /*requestedSampleSize=*/50)))
        .WillOnce(Return(true));

    ASSERT_FALSE(
        loadSample(operationContext(), makeSpec(configuredNss, 2), psameQueue).isPersisted());
}

TEST_F(SamplingEstimatorTest, SampleManagerDoesNotRequestPersistenceWhenASampleIsPersisted) {
    ScopedEnablePSAME psameEnabled;
    insertDocuments(_kTestNss, {BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)});
    persistSampleForTest(operationContext(),
                         _kTestNss,
                         SamplingTechniqueEnum::kRandom,
                         /*requestedSampleSize=*/2,
                         /*numDocs=*/2);
    StrictMock<MockPSAMEQueue> psameQueue;

    ASSERT_TRUE(loadSample(operationContext(), makeSpec(_kTestNss, 2), psameQueue).isPersisted());
}

TEST_F(SamplingEstimatorTest, SampleManagerDoesNotRequestPersistenceForAnOnTheFlySource) {
    ScopedEnablePSAME psameEnabled;
    insertDocuments(_kTestNss, {BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)});
    StrictMock<MockPSAMEQueue> psameQueue;

    loadSample(
        operationContext(),
        makeSpec(_kTestNss, 2, SamplingCEMethodEnum::kRandom, SamplingSourceEnum::kOnTheFlySample),
        psameQueue);
}

TEST_F(SamplingEstimatorTest, SampleManagerDoesNotRequestPersistenceWhenPSAMEIsDisabled) {
    // Both feature flags are enabled, but the persistentStatsAutomation cluster parameter isn't.
    ScopedEnablePSAME psameDisabled{/*automationEnabled=*/false};
    insertDocuments(_kTestNss, {BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)});
    StrictMock<MockPSAMEQueue> psameQueue;

    ASSERT_FALSE(loadSample(operationContext(), makeSpec(_kTestNss, 2), psameQueue).isPersisted());
}

TEST_F(SamplingEstimatorTest,
       SampleManagerDoesNotRequestPersistenceWhenPersistentStatsAreDisabled) {
    unittest::ServerParameterGuard persistentStatsFlag{"featureFlagPersistentStats", false};
    insertDocuments(_kTestNss, {BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)});
    StrictMock<MockPSAMEQueue> psameQueue;

    ASSERT_FALSE(loadSample(operationContext(), makeSpec(_kTestNss, 2), psameQueue).isPersisted());
}

TEST_F(SamplingEstimatorTest,
       SampleManagerDoesNotRequestPersistenceWhenThePersistedSampleIsMalformed) {
    ScopedEnablePSAME psameEnabled;
    insertDocuments(_kTestNss, {BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)});
    const UUID uuid = getCollectionUuid(operationContext(), _kTestNss);
    createCollAndInsertDocuments(
        operationContext(),
        NamespaceStringUtil::deserialize(_kTestNss.dbName(), kSamplesCollectionName),
        {buildPage(uuid, {.requestedSampleSize = 2, .pageNo = 0, .numPages = 0})},
        /*clustered=*/true);
    StrictMock<MockPSAMEQueue> psameQueue;

    // A sample is persisted, so this is not a miss, even though it cannot be read.
    ASSERT_FALSE(loadSample(operationContext(), makeSpec(_kTestNss, 2), psameQueue).isPersisted());
}

TEST_F(SamplingEstimatorTest, SampleManagerDoesNotRequestPersistenceForAnUnreplicatedCollection) {
    ScopedEnablePSAME psameEnabled;
    const auto localNss = NamespaceString::createNamespaceString_forTest("local", "LocalColl");
    ASSERT_OK(storageInterface()->createCollection(operationContext(), localNss, {}));
    insertDocuments(localNss, {BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)});
    StrictMock<MockPSAMEQueue> psameQueue;

    ASSERT_FALSE(loadSample(operationContext(), makeSpec(localNss, 2), psameQueue).isPersisted());
}

TEST_F(SamplingEstimatorTest, SampleManagerDoesNotRequestPersistenceForATimeseriesCollection) {
    ScopedEnablePSAME psameEnabled;
    const auto timeseriesNss =
        NamespaceString::createNamespaceString_forTest("TestDB", "TimeseriesColl");
    CollectionOptions options;
    options.timeseries = TimeseriesOptions(/*timeField=*/"time");
    ASSERT_OK(storageInterface()->createCollection(operationContext(), timeseriesNss, options));
    StrictMock<MockPSAMEQueue> psameQueue;

    ASSERT_FALSE(
        loadSample(operationContext(), makeSpec(timeseriesNss, 2), psameQueue).isPersisted());
}

TEST_F(SamplingEstimatorTest, SampleManagerSamplesOnTheFlyWhenThePSAMEQueueRejectsTheRequest) {
    ScopedEnablePSAME psameEnabled;
    insertDocuments(_kTestNss, {BSON("_id" << 1), BSON("_id" << 2), BSON("_id" << 3)});
    StrictMock<MockPSAMEQueue> psameQueue;
    // As when the queue is full or closed.
    EXPECT_CALL(psameQueue, tryPush(_)).WillOnce(Return(false));

    // The request is dropped without failing the load.
    auto sample = loadSample(operationContext(), makeSpec(_kTestNss, 2), psameQueue);
    ASSERT_FALSE(sample.isPersisted());
    ASSERT_EQ(sample.size(), 2u);
}

// ── makePersistentSamplePageDocs ──────────────────────────────────────────────────────────────

namespace {


std::vector<BSONObj> makeRandomSamplePageDocs(const std::vector<BSONObj>& sample,
                                              size_t requestedSampleSize) {
    return makePersistentSamplePageDocs(UUID::gen(),
                                        SamplingTechniqueEnum::kRandom,
                                        SamplingTechniqueEnum::kRandom,
                                        requestedSampleSize,
                                        /*genId=*/1,
                                        sample,
                                        Date_t::now());
}

// Builds a sample of `numDocs` small docs with ids [0, numDocs), replacing the docs at
// `oversizedIdxs` with docs too large to ever fit on a page.
std::vector<BSONObj> makeSampleWithOversizedDocs(int numDocs,
                                                 const std::vector<int>& oversizedIdxs) {
    std::vector<BSONObj> sample;
    sample.reserve(numDocs);
    for (int i = 0; i < numDocs; ++i) {
        const bool oversized =
            std::find(oversizedIdxs.begin(), oversizedIdxs.end(), i) != oversizedIdxs.end();
        sample.push_back(makeSizedDoc(i, oversized ? BSONObjMaxUserSize : 1024));
    }
    return sample;
}

void assertOversizedDocsAbsent(const std::vector<BSONObj>& pages,
                               const std::vector<int>& oversizedIdxs) {
    const auto ids = collectPagedDocIds(pages);
    for (int oversizedIdx : oversizedIdxs) {
        ASSERT_TRUE(std::find(ids.begin(), ids.end(), oversizedIdx) == ids.end())
            << "oversized doc " << oversizedIdx << " should have been discarded";
    }
}

TEST(ReassemblePersistentSample, PagesWithMismatchedDiscardCountRejected) {
    const UUID uuid = UUID::gen();
    // page 0 declares numDocsDiscarded 1, page 1 declares numDocsDiscarded 2.
    auto result = reassemblePersistentSample(generationOf({
        buildPage(uuid,
                  {.requestedSampleSize = 4, .pageNo = 0, .numPages = 2, .numDocsDiscarded = 1}),
        buildPage(uuid,
                  {.requestedSampleSize = 4, .pageNo = 1, .numPages = 2, .numDocsDiscarded = 2}),
    }));
    ASSERT_NOT_OK(result.getStatus());
    ASSERT_STRING_CONTAINS(result.getStatus().reason(),
                           "persistent sample pages disagree on their identity fields");
    ASSERT_EQUALS(result.getStatus().code(), ErrorCodes::UnsupportedFormat);
}

// ── makePersistentSamplePageDocs
// ───────────────────────────────────────────────────────────────

TEST(MakePersistentSamplePageDocs, ScatteredDiscardsDoNotAddPages) {
    // Discards spread through the sample must not each force a page boundary: what remains is 27
    // tiny docs, which belong on a single page.
    // 3 out of the 30 docs (<= 10%) will be discarded.
    const auto sample = makeSampleWithOversizedDocs(/*numDocs=*/30, /*oversizedIdxs=*/{1, 14, 27});
    const auto pages = makeRandomSamplePageDocs(sample, sample.size());
    ASSERT_EQ(pages.size(), 1u);
    ASSERT_EQ(collectPagedDocIds(pages).size(), 27u);
    assertOversizedDocsAbsent(pages, {1, 14, 27});

    auto swParsed = parsePersistentSample(pages[0]);
    ASSERT_OK(swParsed.getStatus());
    ASSERT_EQ(swParsed.getValue().getNumDocsDiscarded(), 3);
}

TEST(MakePersistentSamplePageDocs, DiscardsAtExactlyThresholdSucceed) {
    // Exactly 10% of the sample is unpersistable, which is still allowed.
    const auto sample = makeSampleWithOversizedDocs(/*numDocs=*/10, /*oversizedIdxs=*/{3});
    const auto pages = makeRandomSamplePageDocs(sample, sample.size());
    ASSERT_EQ(collectPagedDocIds(pages).size(), 9u);
    assertOversizedDocsAbsent(pages, {3});
}

TEST(MakePersistentSamplePageDocs, DiscardsAboveThresholdFail) {
    // 2 of 10 docs (20%) unpersistable exceeds the 10% budget, so the whole sample fails.
    const auto sample = makeSampleWithOversizedDocs(/*numDocs=*/10, /*oversizedIdxs=*/{3, 8});
    ASSERT_THROWS_CODE(makeRandomSamplePageDocs(sample, sample.size()), DBException, 13106000);
}

TEST(MakePersistentSamplePageDocs, SoleOversizedDocFails) {
    // A single-doc sample has no discard budget at all: 1 of 1 is 100%.
    std::vector<BSONObj> sample{makeSizedDoc(0, BSONObjMaxUserSize)};
    ASSERT_THROWS_CODE(makeRandomSamplePageDocs(sample, sample.size()), DBException, 13106000);
}

TEST(MakePersistentSamplePageDocs, DiscardBudgetIsRelativeToTheSampleNotTheRequestedSampleSize) {
    // Only 5 docs were actually sampled even though 100 were requested, so the budget is 0 docs.
    const auto sample = makeSampleWithOversizedDocs(/*numDocs=*/5, /*oversizedIdxs=*/{2});
    ASSERT_THROWS_CODE(
        makeRandomSamplePageDocs(sample, /*requestedSampleSize=*/100), DBException, 13106000);
}

TEST(MakePersistentSamplePageDocs, DiscardFractionIsControlledByServerParameter) {
    // 2 of 10 docs (20%) are unpersistable: rejected at the 10% default, but allowed once the
    // knob is raised to permit it.
    const auto sample = makeSampleWithOversizedDocs(/*numDocs=*/10, /*oversizedIdxs=*/{3, 8});
    ASSERT_THROWS_CODE(makeRandomSamplePageDocs(sample, sample.size()), DBException, 13106000);

    {
        unittest::ServerParameterGuard guard{"internalQueryMaxPersistentSampleDiscardFraction",
                                             0.2};
        const auto pages = makeRandomSamplePageDocs(sample, sample.size());
        ASSERT_EQ(collectPagedDocIds(pages).size(), 8u);
        assertOversizedDocsAbsent(pages, {3, 8});
    }

    {
        // Lowering the knob to 0 forbids discarding anything at all, even a single doc.
        unittest::ServerParameterGuard guard{"internalQueryMaxPersistentSampleDiscardFraction",
                                             0.0};
        const auto oneOversized =
            makeSampleWithOversizedDocs(/*numDocs=*/10, /*oversizedIdxs=*/{3});
        ASSERT_THROWS_CODE(
            makeRandomSamplePageDocs(oneOversized, oneOversized.size()), DBException, 13106000);
    }
}

TEST(MakePersistentSamplePageDocs, DiscardedDocAtEndOfSampleDoesNotProduceEmptyTrailingPage) {
    // The oversized doc is discarded from a fresh page which then has nothing else to hold; that
    // page must not be persisted.
    std::vector<BSONObj> sample;
    for (int i = 0; i < 20; ++i) {
        sample.push_back(makeSizedDoc(i, 1024));
    }
    sample.push_back(makeSizedDoc(20, BSONObjMaxUserSize));

    const auto pages = makeRandomSamplePageDocs(sample, sample.size());
    ASSERT_EQ(pages.size(), 1u);
    ASSERT_EQ(collectPagedDocIds(pages).size(), 20u);
    assertOversizedDocsAbsent(pages, {20});
}

TEST(MakePersistentSamplePageDocs, DiscardsAcrossMultiplePagesRoundTrip) {
    // Large but persistable docs force several pages; the unpersistable ones among them are
    // discarded without disturbing paging.
    constexpr int kNumDocs = 40;
    std::vector<BSONObj> sample;
    sample.reserve(kNumDocs);
    for (int i = 0; i < kNumDocs; ++i) {
        // ids 11 and 29 (2 of 40 == 5%) will be discarded.
        sample.push_back(
            makeSizedDoc(i, (i == 11 || i == 29) ? BSONObjMaxUserSize : 1 * 1024 * 1024));
    }

    const auto pages = makeRandomSamplePageDocs(sample, kNumDocs);
    ASSERT_GTE(pages.size(), 3u);
    for (size_t pageNo = 0; pageNo < pages.size(); ++pageNo) {
        auto swParsed = parsePersistentSample(pages[pageNo]);
        ASSERT_OK(swParsed.getStatus());
        ASSERT_EQ(swParsed.getValue().getPageNo(), static_cast<int>(pageNo));
        ASSERT_LTE(pages[pageNo].objsize(), BSONObjMaxUserSize);
        ASSERT_GTE(swParsed.getValue().getDocs().size(), 1u);
    }

    auto swReassembled = reassemblePersistentSample(generationOf(pages));
    ASSERT_OK(swReassembled.getStatus());
    ASSERT_EQ(swReassembled.getValue().getDocs().size(), static_cast<size_t>(kNumDocs) - 2);
    ASSERT_EQ(swReassembled.getValue().getNumDocsDiscarded(), 2);

    assertOversizedDocsAbsent(pages, {11, 29});
}

TEST(MakePersistentSamplePageDocs, LargeDocJustUnderMaxFitsOnOwnPage) {
    // A doc just under the BSON size limit should still land on its own page.
    std::vector<BSONObj> sample{makeSizedDoc(0, BSONObjMaxUserSize - 4096)};
    const auto pages = makeRandomSamplePageDocs(sample, sample.size());
    ASSERT_EQ(pages.size(), 1u);
    ASSERT_LT(pages[0].objsize(), BSONObjMaxUserSize);
}

TEST(MakePersistentSamplePageDocs, NumDocsDiscardedFitsOnAPageFilledToTheLastByte) {
    // Begin the sample with one large document, then add some tiny ones until the first page has
    // only a few bytes to spare -- less than numDocsDiscarded needs. Leftovers will spill into a
    // second page.
    std::vector<BSONObj> sample{makeSizedDoc(0, BSONObjMaxUserSize - 2048)};
    for (int i = 1; i <= 200; ++i) {
        sample.push_back(BSON("_id" << i));
    }

    const auto pages = makeRandomSamplePageDocs(sample, sample.size());
    ASSERT_EQ(pages.size(), 2u);

    // We only care about the first page because it's filled as much as possible. We want to be
    // sure that, with numDocsDiscarded appended, the page doesn't exceed the limit but comes close.
    ASSERT_GT(pages[0].objsize(), BSONObjMaxUserSize - 64);
    ASSERT_LTE(pages[0].objsize(), BSONObjMaxUserSize);

    auto swParsed = parsePersistentSample(pages[0]);
    ASSERT_OK(swParsed.getStatus());
    ASSERT_EQ(swParsed.getValue().getNumDocsDiscarded(), 0);
}

TEST(MakePersistentSamplePageDocs, NumDocsDiscardedReservationDefersADocToANewPage) {
    // Begin the sample with one large document and then enough tiny filler documents so that
    // exactly one page is filled as much as possible (including the space reserved for the
    // `numDocsDiscarded` field).
    std::vector<BSONObj> sample{makeSizedDoc(0, BSONObjMaxUserSize - 2080)};
    for (int i = 1; i <= 98; ++i) {
        sample.push_back(BSON("_id" << i));
    }

    // Because space is reserved for the `numDocsDiscarded` field, this document won't fit on the
    // first page.
    const BSONObj deferredDoc = BSON("_id" << 100);
    sample.push_back(deferredDoc);

    const auto pages = makeRandomSamplePageDocs(sample, sample.size());
    ASSERT_EQ(pages.size(), 2u);

    // Make sure the first page is filled as much as possible, so that `deferredDoc` must be on the
    // second page.
    ASSERT_GT(pages[0].objsize(), BSONObjMaxUserSize - 64);
    ASSERT_LTE(pages[0].objsize(), BSONObjMaxUserSize);

    auto swParsed = parsePersistentSample(pages[1]);
    ASSERT_OK(swParsed.getStatus());
    ASSERT_EQ(swParsed.getValue().getDocs().size(), 1u);
    ASSERT_EQ(swParsed.getValue().getDocs()[0]["_id"].numberInt(), 100);
    ASSERT_EQ(swParsed.getValue().getNumDocsDiscarded(), 0);
}

TEST(MakePersistentSamplePageDocs, EmptySampleProducesSingleEmptyPage) {
    const auto pages = makeRandomSamplePageDocs({}, /*requestedSampleSize=*/10);
    ASSERT_EQ(pages.size(), 1u);
    auto swParsed = parsePersistentSample(pages[0]);
    ASSERT_OK(swParsed.getStatus());
    ASSERT_EQ(swParsed.getValue().getDocs().size(), 0u);
    ASSERT_EQ(swParsed.getValue().getNumDocsDiscarded(), 0);
}

TEST(MakePersistentSamplePageDocs, PagesAreNumberedSequentiallyFromZero) {
    constexpr int kNumDocs = 40;
    std::vector<BSONObj> sample;
    for (int i = 0; i < kNumDocs; ++i) {
        sample.push_back(makeSizedDoc(i, 1 * 1024 * 1024));
    }
    const auto pages = makeRandomSamplePageDocs(sample, kNumDocs);
    ASSERT_GTE(pages.size(), 3u);
    std::string previousId;
    for (size_t pageNo = 0; pageNo < pages.size(); ++pageNo) {
        auto swParsed = parsePersistentSample(pages[pageNo]);
        ASSERT_OK(swParsed.getStatus());
        ASSERT_EQ(swParsed.getValue().getPageNo(), static_cast<int>(pageNo));
        // The read path orders pages by `_id` and checks their contiguity with 'pageNo', so
        // ascending 'pageNo' must come with ascending `_id`.
        ASSERT_LT(previousId, swParsed.getValue().get_id());
        previousId = swParsed.getValue().get_id();
        ASSERT_LT(pages[pageNo].objsize(), BSONObjMaxUserSize);
    }
}

TEST(MakePersistentSamplePageDocs, ManySmallDocsStayUnderBsonMax) {
    constexpr int kNumDocs = 30000;
    std::vector<BSONObj> sample;
    sample.reserve(kNumDocs);
    for (int i = 0; i < kNumDocs; ++i) {
        // ~1.1KB each: total ~33MB, forcing multiple pages of ~15k docs each.
        sample.push_back(makeSizedDoc(i, 1152));
    }
    const auto pages = makeRandomSamplePageDocs(sample, kNumDocs);
    ASSERT_GTE(pages.size(), 3u);
    for (const auto& page : pages) {
        ASSERT_LTE(page.objsize(), BSONObjMaxUserSize);
    }
}

TEST(MakePersistentSamplePageDocs, RoundTripsAllDocsAcrossPages) {
    constexpr int kNumDocs = 5000;
    std::vector<BSONObj> sample;
    sample.reserve(kNumDocs);
    for (int i = 0; i < kNumDocs; ++i) {
        sample.push_back(makeSizedDoc(i, 4096));
    }
    const auto pages = makeRandomSamplePageDocs(sample, kNumDocs);
    ASSERT_GTE(pages.size(), 2u);

    auto swReassembled = reassemblePersistentSample(generationOf(pages));
    ASSERT_OK(swReassembled.getStatus());
    ASSERT_EQ(swReassembled.getValue().getDocs().size(), static_cast<size_t>(kNumDocs));
}

TEST(MakePersistentSamplePageDocs, ProducesParseableRandomSampleDoc) {
    const UUID uuid = UUID::gen();
    const Date_t now = Date_t::now();
    std::vector<BSONObj> sample{BSON("a" << 1), BSON("a" << 2)};

    const auto pages = makePersistentSamplePageDocs(uuid,
                                                    SamplingTechniqueEnum::kRandom,
                                                    SamplingTechniqueEnum::kRandom,
                                                    1000,
                                                    /*genId=*/3,
                                                    sample,
                                                    now);
    ASSERT_EQ(pages.size(), 1u);

    auto swParsed = parsePersistentSample(pages[0]);
    ASSERT_OK(swParsed.getStatus());
    const PersistentSampleDoc& parsed = swParsed.getValue();
    ASSERT_EQ(parsed.get_id(), makePersistentSampleId(uuid, /*pageNo=*/0, 3));
    ASSERT_EQ(parsed.getRequestedSampleSize(), 1000);
    ASSERT(parsed.getSamplingMethod() == SamplingTechniqueEnum::kRandom);
    ASSERT_EQ(parsed.getPageNo(), 0);
    ASSERT_EQ(parsed.getDocs().size(), 2u);
    ASSERT_EQ(parsed.getDocs()[0]["a"].numberInt(), 1);
}

TEST(MakePersistentSamplePageDocs, EveryPageReportsSampleWideDiscardCount) {
    constexpr int kNumDocs = 40;
    std::vector<BSONObj> sample;
    sample.reserve(kNumDocs);
    for (int i = 0; i < kNumDocs; ++i) {
        // ids 11 and 29 (2 of 40 == 5%) will be discarded.
        sample.push_back(
            makeSizedDoc(i, (i == 11 || i == 29) ? BSONObjMaxUserSize : 1 * 1024 * 1024));
    }

    const auto pages = makeRandomSamplePageDocs(sample, kNumDocs);
    ASSERT_EQ(pages.size(), 3u);
    for (size_t pageNo = 0; pageNo < pages.size(); ++pageNo) {
        auto swParsed = parsePersistentSample(pages[pageNo]);
        ASSERT_OK(swParsed.getStatus());
        ASSERT_EQ(swParsed.getValue().getNumDocsDiscarded(), 2);
    }
}

TEST(MakePersistentSamplePageDocs, EveryPageDeclaresTheNumberOfPages) {
    constexpr int kNumDocs = 40;
    std::vector<BSONObj> sample;
    sample.reserve(kNumDocs);
    for (int i = 0; i < kNumDocs; ++i) {
        sample.push_back(makeSizedDoc(i, 1 * 1024 * 1024));
    }

    const auto pages = makeRandomSamplePageDocs(sample, kNumDocs);
    ASSERT_GTE(pages.size(), 3u);
    for (const auto& page : pages) {
        auto swParsed = parsePersistentSample(page);
        ASSERT_OK(swParsed.getStatus());
        ASSERT_EQ(swParsed.getValue().getNumPages(), static_cast<int>(pages.size()));
    }
}

TEST(MakePersistentSamplePageDocs, TrailingDiscardedDocDoesNotCountAsAPage) {
    std::vector<BSONObj> sample;
    for (int i = 0; i < 20; ++i) {
        sample.push_back(makeSizedDoc(i, 1024));
    }
    sample.push_back(makeSizedDoc(20, BSONObjMaxUserSize));

    const auto pages = makeRandomSamplePageDocs(sample, sample.size());
    ASSERT_EQ(pages.size(), 1u);
    auto swParsed = parsePersistentSample(pages[0]);
    ASSERT_OK(swParsed.getStatus());
    ASSERT_EQ(swParsed.getValue().getNumPages(), 1);
}

}  // namespace

}  // namespace mongo::ce
