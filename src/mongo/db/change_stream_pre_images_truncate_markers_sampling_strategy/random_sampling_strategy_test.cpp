// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#include "mongo/db/change_stream_pre_images_truncate_markers_sampling_strategy/random_sampling_strategy.h"

#include "mongo/db/change_stream_pre_image_id_util.h"
#include "mongo/db/change_stream_pre_image_test_helpers.h"
#include "mongo/db/pipeline/change_stream_preimage_gen.h"
#include "mongo/db/record_id_helpers.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/logv2/log.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/uuid.h"

#include <cstdint>
#include <vector>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest

namespace mongo {
namespace {
using namespace change_stream_pre_image_test_helper;
using namespace pre_image_marker_initialization_internal;

/**
 * Tests components of pre-image truncate marker initialization across a pre-image collection.
 */
class RandomSamplingStrategyTest : public CatalogTestFixture,
                                   public ChangeStreamPreImageTestConstants {};

BSONObj makePreImageWithOperationTime(const UUID& nsUUID,
                                      const Timestamp& ts,
                                      const BSONElement& operationTime) {
    BSONObjBuilder builder;
    builder.append(ChangeStreamPreImage::kIdFieldName,
                   BSON(ChangeStreamPreImageId::kNsUUIDFieldName
                        << nsUUID << ChangeStreamPreImageId::kTsFieldName << ts
                        << ChangeStreamPreImageId::kApplyOpsIndexFieldName << 0));
    builder.appendAs(operationTime, ChangeStreamPreImage::kOperationTimeFieldName);
    builder.append("preImage", BSON("x" << 1));
    return builder.obj();
}

TEST_F(RandomSamplingStrategyTest, PopulateMapWithEmptyCollection) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    {
        // Populate by sampling an empty collection where the initial 'totalRecords' and
        // 'totalBytes' estimates are accurate.
        MarkersMap mapBySamples;
        auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);

        RandomSamplingStrategy samplingStrategy(CollectionTruncateMarkers::kRandomSamplesPerMarker,
                                                gPreImagesCollectionTruncateMarkersMinBytes);
        ASSERT_FALSE(samplingStrategy.performSampling(opCtx, preImagesCollection, mapBySamples));
        const auto mapSnapshot = mapBySamples.getUnderlyingSnapshot();
        ASSERT_EQ(0, mapSnapshot->size());
    }

    {
        // Populate by sampling an empty collection where the initial 'totalRecords' and
        // 'totalBytes' estimates aren't accurate. The size tracked in-memory can be inaccurate
        // after unclean shutdowns.
        MarkersMap mapBySamples;
        auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);
        RandomSamplingStrategy samplingStrategy(CollectionTruncateMarkers::kRandomSamplesPerMarker,
                                                gPreImagesCollectionTruncateMarkersMinBytes);
        ASSERT_FALSE(samplingStrategy.performSampling(opCtx, preImagesCollection, mapBySamples));
        const auto mapSnapshot = mapBySamples.getUnderlyingSnapshot();
        ASSERT_EQ(0, mapSnapshot->size());
    }
}

/**
 * Tests for 'collectPreImageSamples'.
 */
TEST_F(RandomSamplingStrategyTest, PreImageSamplesFromEmptyCollection) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    const auto preImagesRAII = acquirePreImagesCollectionForRead(opCtx);

    std::vector<uint64_t> targetSampleOptions{0, 1, 2, 100};
    for (const auto& targetNumSamples : targetSampleOptions) {
        LOGV2(9528901,
              "Running test case to retrieve pre-image samples on an empty collection",
              "targetNumSamples"_attr = targetNumSamples);
        RandomSamplingStrategy samplingStrategy(targetNumSamples, 1);
        const auto samples =
            samplingStrategy.collectPreImageSamples(opCtx, preImagesRAII, targetNumSamples);
        ASSERT_EQ(0, samples.size());
    }
}

// Tests there is at least 1 sample per nsUUID, even if less samples are requested.
TEST_F(RandomSamplingStrategyTest, PreImageSamplesAlwaysContainLastRecordPerNsUUID) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    RandomSamplingStrategy samplingStrategy(1, 1);

    auto assert1SampleForNsUUID = [](const UUID& nsUUID,
                                     const ChangeStreamPreImage& expectedPreImage,
                                     const SamplesMap& samples) {
        auto it = samples.find(nsUUID);
        ASSERT(it != samples.end());
        auto vec = it->second;
        ASSERT_EQ(1, it->second.size());
        const auto actualSample = it->second[0];
        const auto expectedSample = extractRecordIdAndWallTime(expectedPreImage);
        ASSERT_EQ(expectedSample.id, actualSample.id);
        ASSERT_EQ(expectedSample.wall, actualSample.wall);
    };

    {
        // Test Case: 1 pre-image for 'kNsUUID' in the pre-images collection with 0 samples
        // requested yields 1 sample.
        insertDirectlyToPreImagesCollection(opCtx, kPreImage1);
        auto preImagesRAII = acquirePreImagesCollectionForRead(opCtx);
        const auto samples = samplingStrategy.collectPreImageSamples(opCtx, preImagesRAII, 0);
        assert1SampleForNsUUID(kNsUUID, kPreImage1, samples);
    }

    {
        // Test Case: 2 pre-images for 'kNsUUID' in the pre-images collection with 0 samples
        // requested yields 1 sample.
        insertDirectlyToPreImagesCollection(opCtx, kPreImage2);
        auto preImagesRAII = acquirePreImagesCollectionForRead(opCtx);
        const auto samples = samplingStrategy.collectPreImageSamples(opCtx, preImagesRAII, 0);
        assert1SampleForNsUUID(kNsUUID, kPreImage2, samples);
    }

    {
        // Test Case: 2 pre-images for 'kNsUUID', 1 for 'kNsOtherUUID' in the pre-images collection
        // with 0 samples requested yields 1 sample per nsUUID.
        insertDirectlyToPreImagesCollection(opCtx, kPreImageOther);
        auto preImagesRAII = acquirePreImagesCollectionForRead(opCtx);
        const auto samples = samplingStrategy.collectPreImageSamples(opCtx, preImagesRAII, 0);
        assert1SampleForNsUUID(kNsUUID, kPreImage2, samples);
        assert1SampleForNsUUID(kNsUUIDOther, kPreImageOther, samples);
    }
}

// Demonstrates that pre-image sampling can result in repeated results of the same pre-image on a
// non-empty collection.
TEST_F(RandomSamplingStrategyTest, PreImageSamplesRepeatSamples) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    const Timestamp baseTimestamp = Timestamp(1, 1);
    const Date_t baseDate = dateFromISOString("2024-01-01T00:00:01.000Z").getValue();

    const auto kNsUUID = UUID::gen();
    const auto preImage = makePreImage(kNsUUID, baseTimestamp, baseDate);
    insertDirectlyToPreImagesCollection(opCtx, preImage);

    const auto preImagesRAII = acquirePreImagesCollectionForRead(opCtx);

    std::vector<int64_t> targetSampleOptions{1, 10};
    for (const auto& targetNumSamples : targetSampleOptions) {
        LOGV2(9528902,
              "Running test case to retrieve pre-image samples on an empty collection",
              "targetNumSamples"_attr = targetNumSamples);
        RandomSamplingStrategy samplingStrategy(targetNumSamples, 1);
        const auto samples =
            samplingStrategy.collectPreImageSamples(opCtx, preImagesRAII, targetNumSamples);
        ASSERT_EQ(targetNumSamples, countTotalSamples(samples));
    }
}

// Randomly sampled malformed records must be discarded rather than becoming truncation markers.
TEST_F(RandomSamplingStrategyTest, IgnoresMalformedRecords) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    insertDirectlyToPreImagesCollection(opCtx, makeMalformedPreImageDoc(kNsUUID));
    insertDirectlyToPreImagesCollection(opCtx, kPreImage1);
    insertDirectlyToPreImagesCollection(opCtx, kPreImage2);

    auto preImagesRAII = acquirePreImagesCollectionForRead(opCtx);
    RandomSamplingStrategy samplingStrategy(/*numSamplesPerMarker=*/4, /*minBytesPerMarker=*/1);
    const auto samples = samplingStrategy.collectPreImageSamples(opCtx, preImagesRAII, 4);

    ASSERT_EQ(samples.size(), 1);
    const auto sampleIt = samples.find(kNsUUID);
    ASSERT(sampleIt != samples.end());
    bool foundLastRecord = false;
    for (const auto& sample : sampleIt->second) {
        ASSERT_TRUE(
            change_stream_pre_image_id_util::isPreImageRecordIdInRangeForNs(sample.id, kNsUUID));
        foundLastRecord |= sample.id == extractRecordIdAndWallTime(kPreImage2).id;
    }
    ASSERT_TRUE(foundLastRecord);
}

// Malformed records are included in the collection-wide size estimates but must not be distributed
// to the valid namespaces' markers. Sampling must remain usable and account for valid data only.
TEST_F(RandomSamplingStrategyTest, ExcludesMalformedRecordsFromSizeEstimates) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    constexpr int kNumValidRecords = 200;
    int64_t expectedBytes = 0;
    for (int i = 1; i <= kNumValidRecords; ++i) {
        const auto preImage =
            makePreImage(kNsUUID, Timestamp(i, 0), Date_t::fromMillisSinceEpoch(i));
        expectedBytes += preImage.toBSON().objsize();
        insertDirectlyToPreImagesCollection(opCtx, preImage);
    }
    insertDirectlyToPreImagesCollection(opCtx, makeMalformedPreImageDoc(kNsUUIDOther));

    const auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);
    ASSERT_EQ(kNumValidRecords + 1, preImagesCollection.getCollectionPtr()->numRecords(opCtx));
    ASSERT_GT(preImagesCollection.getCollectionPtr()->dataSize(opCtx), expectedBytes);

    // With one estimated marker and one sample per marker, the single valid nsUUID supplies the
    // only sample. The malformed record is therefore never drawn at random.
    const auto minBytesPerMarker = static_cast<int32_t>(expectedBytes);
    RandomSamplingStrategy samplingStrategy(/*numSamplesPerMarker=*/1, minBytesPerMarker);
    MarkersMap markersMap;
    ASSERT_TRUE(samplingStrategy.performSampling(opCtx, preImagesCollection, markersMap));

    const auto mapSnapshot = markersMap.getUnderlyingSnapshot();
    ASSERT_EQ(1, mapSnapshot->size());
    const auto it = mapSnapshot->find(kNsUUID);
    ASSERT(it != mapSnapshot->end());

    const auto markers = it->second->getMarkers_forTest();
    ASSERT_EQ(1, markers.size());
    ASSERT_EQ(kNumValidRecords, markers.front().records);
    ASSERT_EQ(expectedBytes, markers.front().bytes);
    ASSERT_EQ(0, it->second->currentRecords_forTest());
    ASSERT_EQ(0, it->second->currentBytes_forTest());
}

// Records whose 'operationTime' is not a BSON date must not influence truncate markers. A
// non-fixed-size type would make the wall time accessor throw; a Timestamp would be silently
// reinterpreted as a date.
TEST_F(RandomSamplingStrategyTest, IgnoresRecordsWithMalformedOperationTime) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    const auto intOperationTimeDoc = BSON("operationTime" << 123);
    const auto malformedNumber =
        makePreImageWithOperationTime(kNsUUID, Timestamp(3, 0), intOperationTimeDoc.firstElement());
    const auto timestampOperationTimeDoc = BSON("operationTime" << Timestamp(4, 0));
    const auto malformedTimestamp = makePreImageWithOperationTime(
        kNsUUID, Timestamp(4, 0), timestampOperationTimeDoc.firstElement());

    insertDirectlyToPreImagesCollection(opCtx, malformedNumber);
    insertDirectlyToPreImagesCollection(opCtx, kPreImage1);
    insertDirectlyToPreImagesCollection(opCtx, malformedTimestamp);
    insertDirectlyToPreImagesCollection(opCtx, kPreImage2);

    const auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);
    int64_t malformedRecordsCount = 0;
    int64_t malformedBytes = 0;
    const auto lastRecords = sampleLastRecordPerNsUUID(
        opCtx, preImagesCollection, &malformedRecordsCount, &malformedBytes);

    ASSERT_EQ(1, lastRecords.size());
    ASSERT_EQ(extractRecordIdAndWallTime(kPreImage2).id, lastRecords.find(kNsUUID)->second.id);
    ASSERT_EQ(2, malformedRecordsCount);
    ASSERT_EQ(malformedNumber.objsize() + malformedTimestamp.objsize(), malformedBytes);
}

}  // namespace
}  // namespace mongo
