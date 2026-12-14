// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#include "mongo/db/change_stream_pre_images_truncate_markers_sampling_strategy/equal_step_sampling_strategy.h"

#include "mongo/db/change_stream_pre_image_test_helpers.h"
#include "mongo/db/change_stream_pre_images_truncate_markers.h"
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

BSONObj recordIdToBSON(const RecordId& rid) {
    BSONObjBuilder bob;
    record_id_helpers::appendToBSONAs(rid, &bob, "");
    return bob.obj();
}

/**
 * Tests components of pre-image truncate marker initialization across a pre-image collection.
 */
class EqualStepSamplingStrategyTest : public CatalogTestFixture,
                                      public ChangeStreamPreImageTestConstants {
public:
    void assertEqualRangeSampleForNsUUIDContainsExactPreimages(
        uint64_t numSamples, const std::vector<ChangeStreamPreImage>& expectedPreImages) {
        auto preImagesCollection = acquirePreImagesCollectionForRead(operationContext());

        const auto nsUUIDLastRecords =
            sampleLastRecordPerNsUUID(operationContext(), preImagesCollection);

        // Sampling last records should have produced exactly one entry for kNsUUID.
        ASSERT_EQ(1, nsUUIDLastRecords.size());
        ASSERT_TRUE(nsUUIDLastRecords.contains(kNsUUID));
        const auto& lastRidAndWall = nsUUIDLastRecords.find(kNsUUID)->second;

        EqualStepSamplingStrategy samplingStrategy(numSamples, 1);
        auto samples = samplingStrategy.sampleNSUUIDRangeEqually(
            operationContext(), preImagesCollection, kNsUUID, lastRidAndWall, numSamples);

        ASSERT_EQ(expectedPreImages.size(), samples.size());

        int i = 0;
        for (const auto& expectedPreImage : expectedPreImages) {
            ASSERT_EQ(extractRecordIdAndWallTime(expectedPreImage).id, samples[i].id)
                << "\nexpected count: " << samples.size() << "\ni: " << i
                << "\nexpected: " << expectedPreImage.toBSON()
                << "\nactual: " << recordIdToBSON(samples[i].id);
            i++;
        }
    }
};

using EqualStepSamplingStrategyDeathTest = EqualStepSamplingStrategyTest;

/**
 * Test for sampling an empty collection.
 */
TEST_F(EqualStepSamplingStrategyTest, PopulateMapWithEmptyCollection) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    // Populate by sampling an empty collection using the "equal step" sampling method.
    MarkersMap mapBySamples;
    auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);
    EqualStepSamplingStrategy samplingStrategy(CollectionTruncateMarkers::kRandomSamplesPerMarker,
                                               1);
    ASSERT_TRUE(samplingStrategy.performSampling(opCtx, preImagesCollection, mapBySamples));
    const auto mapSnapshot = mapBySamples.getUnderlyingSnapshot();
    ASSERT_EQ(0, mapSnapshot->size());
}

/**
 * Tests for 'sampleNSUUIDRangeEqually'.
 */
DEATH_TEST_REGEX_F(EqualStepSamplingStrategyDeathTest,
                   SampleNSUUIDRangeEquallySampleSize0,
                   "Tripwire assertion.*11423700") {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);
    insertDirectlyToPreImagesCollection(opCtx, kPreImage1);

    auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);

    const auto nsUUIDLastRecords = sampleLastRecordPerNsUUID(opCtx, preImagesCollection);

    // Sampling last records should have produced exactly one entry for kNsUUID.
    ASSERT_EQ(1, nsUUIDLastRecords.size());
    ASSERT_TRUE(nsUUIDLastRecords.contains(kNsUUID));
    const auto& lastRidAndWall = nsUUIDLastRecords.find(kNsUUID)->second;

    EqualStepSamplingStrategy samplingStrategy(1, 1);
    samplingStrategy.sampleNSUUIDRangeEqually(
        opCtx, preImagesCollection, kNsUUID, lastRidAndWall, /*numSamples=*/0);
}

// Tests for sample size 1, which has a few special cases.
TEST_F(EqualStepSamplingStrategyTest, SampleNSUUIDRangeEquallySampleSize1) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    constexpr uint64_t kNumSamples = 1;

    // Collection contains a single entry for 'kNsUUID', and we expect it to be sampled.
    insertDirectlyToPreImagesCollection(opCtx, kPreImage1);
    assertEqualRangeSampleForNsUUIDContainsExactPreimages(
        kNumSamples, std::vector<ChangeStreamPreImage>{kPreImage1});

    // Collection contains two entries for 'kNsUUID', but we expect 'kPreImage2' to be the only
    // document sampled.
    insertDirectlyToPreImagesCollection(opCtx, kPreImage2);
    assertEqualRangeSampleForNsUUIDContainsExactPreimages(
        kNumSamples, std::vector<ChangeStreamPreImage>{kPreImage2});

    // Collection contains three entries for 'kNsUUID', but we expect 'kPreImage3' to be the only
    // document sampled.
    insertDirectlyToPreImagesCollection(opCtx, kPreImage3);
    assertEqualRangeSampleForNsUUIDContainsExactPreimages(
        kNumSamples, std::vector<ChangeStreamPreImage>{kPreImage3});
}

// Tests for sample size 2, which has a few special cases.
TEST_F(EqualStepSamplingStrategyTest, SampleNSUUIDRangeEquallySampleSize2) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    constexpr uint64_t kNumSamples = 2;

    // Collection contains a single entry for 'kNsUUID'.
    insertDirectlyToPreImagesCollection(opCtx, kPreImage1);
    assertEqualRangeSampleForNsUUIDContainsExactPreimages(
        kNumSamples, std::vector<ChangeStreamPreImage>{kPreImage1});

    // Collection contains two entries for 'kNsUUID', and we expect both to be contained in the
    // sample.
    insertDirectlyToPreImagesCollection(opCtx, kPreImage2);
    assertEqualRangeSampleForNsUUIDContainsExactPreimages(
        kNumSamples, std::vector<ChangeStreamPreImage>{kPreImage1, kPreImage2});

    // Collection contains three entries for 'kNsUUID', and we 'kPreImage1' and 'kPreImage3' to be
    // sampled.
    insertDirectlyToPreImagesCollection(opCtx, kPreImage3);
    assertEqualRangeSampleForNsUUIDContainsExactPreimages(
        kNumSamples, std::vector<ChangeStreamPreImage>{kPreImage1, kPreImage3});
}

// Tests for a sample size larger than the number of documents in the collection.
TEST_F(EqualStepSamplingStrategyTest, SampleNSUUIDRangeEquallySampleSizeLargerThanCollection) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    constexpr uint64_t kNumSamples = 20;

    // Collection contains a single entry for 'kNsUUID'.
    insertDirectlyToPreImagesCollection(opCtx, kPreImage1);
    assertEqualRangeSampleForNsUUIDContainsExactPreimages(
        kNumSamples, std::vector<ChangeStreamPreImage>{kPreImage1});

    // Collection contains two entries for 'kNsUUID', and we expect both to be contained in the
    // sample.
    insertDirectlyToPreImagesCollection(opCtx, kPreImage2);
    assertEqualRangeSampleForNsUUIDContainsExactPreimages(
        kNumSamples, std::vector<ChangeStreamPreImage>{kPreImage1, kPreImage2});

    // Collection contains three entries for 'kNsUUID', and we expect them all to be sampled.
    insertDirectlyToPreImagesCollection(opCtx, kPreImage3);
    assertEqualRangeSampleForNsUUIDContainsExactPreimages(
        kNumSamples, std::vector<ChangeStreamPreImage>{kPreImage1, kPreImage2, kPreImage3});
}

// Test sampling when the document timestamps in the collection are almost equally distributed.
TEST_F(EqualStepSamplingStrategyTest,
       SampleNSUUIDRangeEquallyCollectionWithEquallyDistancedEntries) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    const long long baseTime =
        dateFromISOString("2024-01-01T00:00:01.000Z").getValue().toMillisSinceEpoch() / 1'000;

    auto buildPreImage = [](UUID uuid,
                            Timestamp ts,
                            int64_t applyOpsIndex,
                            const BSONObj& data) -> ChangeStreamPreImage {
        return {ChangeStreamPreImageId{uuid, ts, applyOpsIndex}, Date_t{}, data};
    };

    // Insert 100 documents with increasing timestamp values.
    for (int i = 0; i < 100; ++i) {
        auto preImage =
            buildPreImage(kNsUUID, Timestamp(Seconds(baseTime + i), 0), 0, BSON("x" << i));
        insertDirectlyToPreImagesCollection(opCtx, preImage);
    }

    auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);

    const auto nsUUIDLastRecords = sampleLastRecordPerNsUUID(opCtx, preImagesCollection);

    // Sampling last records should have produced exactly one entry for kNsUUID.
    ASSERT_EQ(1, nsUUIDLastRecords.size());
    ASSERT_TRUE(nsUUIDLastRecords.contains(kNsUUID));

    // For a sample size of 10, expect documents with the following timestamps to be sampled.
    std::vector<ChangeStreamPreImage> expectedPreImages;
    for (int i : {0, 11, 22, 33, 44, 55, 66, 77, 88, 99}) {
        expectedPreImages.push_back(
            buildPreImage(kNsUUID, Timestamp(Seconds(baseTime + i), 0), 0, BSON("x" << i)));
    }

    constexpr uint64_t kNumSamples = 10;
    assertEqualRangeSampleForNsUUIDContainsExactPreimages(kNumSamples, expectedPreImages);
}

// Test sampling when the document timestamps in the collection are unevenly distributed.
TEST_F(EqualStepSamplingStrategyTest,
       SampleNSUUIDRangeEquallyCollectionWithUnevenlyDistancedEntries) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    const long long baseTime =
        dateFromISOString("2024-01-01T00:00:01.000Z").getValue().toMillisSinceEpoch() / 1'000;

    auto buildPreImage = [](UUID uuid,
                            Timestamp ts,
                            int64_t applyOpsIndex,
                            const BSONObj& data) -> ChangeStreamPreImage {
        return {ChangeStreamPreImageId{uuid, ts, applyOpsIndex}, Date_t{}, data};
    };

    // Insert 50 documents with geometrically increasing timestamp values.
    for (int i = 0; i < 50; ++i) {
        auto preImage =
            buildPreImage(kNsUUID, Timestamp(Seconds(baseTime + i * i), 0), 0, BSON("x" << i));
        insertDirectlyToPreImagesCollection(opCtx, preImage);
    }

    auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);

    const auto nsUUIDLastRecords = sampleLastRecordPerNsUUID(opCtx, preImagesCollection);

    // Sampling last records should have produced exactly one entry for kNsUUID.
    ASSERT_EQ(1, nsUUIDLastRecords.size());
    ASSERT_TRUE(nsUUIDLastRecords.contains(kNsUUID));

    // For a sample size of 15, expect documents with the following timestamps to be sampled.
    // Note that due to the skewed distribution, we'll actually get less than the requested number
    // of samples (13 instead of 15).
    std::vector<ChangeStreamPreImage> expectedPreImages;
    for (int i : {0, 196, 400, 576, 784, 961, 1156, 1369, 1600, 1849, 2025, 2209, 2401}) {
        expectedPreImages.push_back(
            buildPreImage(kNsUUID, Timestamp(Seconds(baseTime + i), 0), 0, BSON("x" << i)));
    }

    constexpr uint64_t kNumSamples = 15;
    assertEqualRangeSampleForNsUUIDContainsExactPreimages(kNumSamples, expectedPreImages);
}

// Test sampling when the document timestamps in the collection have the same Timestamp 't' value,
// but different Timestamp 'i' values.
TEST_F(EqualStepSamplingStrategyTest,
       SampleNSUUIDRangeEquallyCollectionWithTimestampsDifferingOnlyByIncrements) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    const long long baseTime =
        dateFromISOString("2024-01-01T00:00:01.000Z").getValue().toMillisSinceEpoch() / 1'000;

    auto buildPreImage = [](UUID uuid,
                            Timestamp ts,
                            int64_t applyOpsIndex,
                            const BSONObj& data) -> ChangeStreamPreImage {
        return {ChangeStreamPreImageId{uuid, ts, applyOpsIndex}, Date_t{}, data};
    };

    // Insert 100 documents with increasing timestamp values (Timestamp 't' values are identical
    // here, only the 'i' values are different).
    for (int i = 0; i < 100; ++i) {
        auto preImage = buildPreImage(kNsUUID, Timestamp(Seconds(baseTime), i), 0, BSON("x" << i));
        insertDirectlyToPreImagesCollection(opCtx, preImage);
    }

    auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);

    const auto nsUUIDLastRecords = sampleLastRecordPerNsUUID(opCtx, preImagesCollection);

    // Sampling last records should have produced exactly one entry for kNsUUID.
    ASSERT_EQ(1, nsUUIDLastRecords.size());
    ASSERT_TRUE(nsUUIDLastRecords.contains(kNsUUID));

    // For a sample size of 10, expect documents with the following timestamps to be sampled.
    std::vector<ChangeStreamPreImage> expectedPreImages;
    for (int i : {0, 11, 22, 33, 44, 55, 66, 77, 88, 99}) {
        expectedPreImages.push_back(
            buildPreImage(kNsUUID, Timestamp(Seconds(baseTime), i), 0, BSON("x" << i)));
    }

    constexpr uint64_t kNumSamples = 10;
    assertEqualRangeSampleForNsUUIDContainsExactPreimages(kNumSamples, expectedPreImages);
}

// Test for sampling documents that have the same Timestamp value, but different 'applyOpsIndex'
// values.
TEST_F(EqualStepSamplingStrategyTest, SampleNSUUIDRangeEquallySameTimestampDifferentApplyOpsIndex) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    const long long baseTime =
        dateFromISOString("2024-01-01T00:00:01.000Z").getValue().toMillisSinceEpoch() / 1'000;

    auto buildPreImage = [](UUID uuid,
                            Timestamp ts,
                            int64_t applyOpsIndex,
                            const BSONObj& data) -> ChangeStreamPreImage {
        return {ChangeStreamPreImageId{uuid, ts, applyOpsIndex}, Date_t{}, data};
    };

    // Insert 50 documents with same timestamp, but different 'applyOpsIndex' values.
    for (int i = 0; i < 50; ++i) {
        auto preImage = buildPreImage(
            kNsUUID, Timestamp(Seconds(baseTime), 0), /*applyOpsIndex=*/i, BSON("x" << i));
        insertDirectlyToPreImagesCollection(opCtx, preImage);
    }

    auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);

    const auto nsUUIDLastRecords = sampleLastRecordPerNsUUID(opCtx, preImagesCollection);

    // Sampling last records should have produced exactly one entry for kNsUUID.
    ASSERT_EQ(1, nsUUIDLastRecords.size());
    ASSERT_TRUE(nsUUIDLastRecords.contains(kNsUUID));

    // The different 'applyOpsIndex' values here are not perfectly distributed because the step size
    // used for sampling is calculated using integer division, which leads to cumulative rounding
    // errors when adding the (rounded-down) step size multiple times.
    std::vector<ChangeStreamPreImage> expectedPreImages;
    for (int i : {0, 5, 10, 15, 20, 25, 30, 35, 40, 49}) {
        expectedPreImages.push_back(buildPreImage(
            kNsUUID, Timestamp(Seconds(baseTime), 0), /*applyOpsIndex=*/i, BSON("x" << i)));
    }

    constexpr uint64_t kNumSamples = 10;
    assertEqualRangeSampleForNsUUIDContainsExactPreimages(kNumSamples, expectedPreImages);
}

/**
 * Tests for overriding server parameter 'changeStreamPreImagesSamplePointsPerUUID'.
 */
TEST_F(EqualStepSamplingStrategyTest, SampleSizeOneDefinedByServerParameter) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    insertDirectlyToPreImagesCollection(opCtx, kPreImage1);

    // Set the number of samples per nsUUID via server parameter, and sample with the "official"
    // process that selects the sampling strategy. This will select the "equal step" sampling
    // strategy.
    unittest::ServerParameterGuard featureFlagController(
        "featureFlagUseReplicatedTruncatesForDeletions", true);
    unittest::ServerParameterGuard sampleSizeController{"changeStreamPreImagesSamplePointsPerUUID",
                                                        1};

    auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);

    PreImagesTruncateMarkers truncateMarkers(opCtx, preImagesCollection);
    const auto markersSnapshot = truncateMarkers.getMarkersMap_forTest().getUnderlyingSnapshot();

    ASSERT_TRUE(markersSnapshot->contains(kNsUUID));

    const auto& truncateMarkersForNsUUID = markersSnapshot->at(kNsUUID);
    const auto& markers = truncateMarkersForNsUUID->getMarkers_forTest();
    ASSERT_EQ(1, markers.size());
    ASSERT_EQ(32768, markers[0].records);
}

TEST_F(EqualStepSamplingStrategyTest, SampleSizeTwentyDefinedByServerParameter) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    const long long baseTime =
        dateFromISOString("2024-01-01T00:00:01.000Z").getValue().toMillisSinceEpoch() / 1'000;

    auto buildPreImage = [](UUID uuid,
                            Timestamp ts,
                            int64_t applyOpsIndex,
                            const BSONObj& data) -> ChangeStreamPreImage {
        return {ChangeStreamPreImageId{uuid, ts, applyOpsIndex}, Date_t{}, data};
    };

    // Insert 100 documents with increasing timestamp values.
    for (int i = 0; i < 100; ++i) {
        auto preImage =
            buildPreImage(kNsUUID, Timestamp(Seconds(baseTime + i), 0), 0, BSON("x" << i));
        insertDirectlyToPreImagesCollection(opCtx, preImage);
    }

    // Set the number of samples per nsUUID via server parameter, and sample with the "official"
    // process that selects the sampling strategy. This will select the "equal step" sampling
    // strategy.
    unittest::ServerParameterGuard featureFlagController(
        "featureFlagUseReplicatedTruncatesForDeletions", true);
    unittest::ServerParameterGuard sampleSizeController{"changeStreamPreImagesSamplePointsPerUUID",
                                                        20};

    auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);

    PreImagesTruncateMarkers truncateMarkers(opCtx, preImagesCollection);
    const auto markersSnapshot = truncateMarkers.getMarkersMap_forTest().getUnderlyingSnapshot();

    ASSERT_TRUE(markersSnapshot->contains(kNsUUID));

    const auto& truncateMarkersForNsUUID = markersSnapshot->at(kNsUUID);
    const auto& markers = truncateMarkersForNsUUID->getMarkers_forTest();
    ASSERT_EQ(18, markers.size());
    ASSERT_EQ(32768, markers[0].records);
}

// The equal-step strategy is used with replicated truncates. A malformed record must not affect
// the samples it produces.
TEST_F(EqualStepSamplingStrategyTest, IgnoresMalformedRecord) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    insertDirectlyToPreImagesCollection(opCtx, makeMalformedPreImageDoc(kNsUUID));
    insertDirectlyToPreImagesCollection(opCtx, kPreImage1);
    insertDirectlyToPreImagesCollection(opCtx, kPreImage2);

    unittest::ServerParameterGuard featureFlagController(
        "featureFlagUseReplicatedTruncatesForDeletions", true);
    unittest::ServerParameterGuard sampleSizeController{"changeStreamPreImagesSamplePointsPerUUID",
                                                        1};

    auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);
    PreImagesTruncateMarkers truncateMarkers(opCtx, preImagesCollection);
    const auto markersSnapshot = truncateMarkers.getMarkersMap_forTest().getUnderlyingSnapshot();

    ASSERT_EQ(1, markersSnapshot->size());
    ASSERT_TRUE(markersSnapshot->contains(kNsUUID));
    const auto& markers = markersSnapshot->at(kNsUUID)->getMarkers_forTest();
    ASSERT_EQ(1, markers.size());
    ASSERT_EQ(extractRecordIdAndWallTime(kPreImage2).id, markers.front().lastRecord);
}

// A record with a valid timestamp but no 'applyOpsIndex' sorts inside the namespace range, but
// equal-step sampling cannot decode its RecordId. It must not break marker initialization.
TEST_F(EqualStepSamplingStrategyTest, IgnoresRecordWithoutApplyOpsIndex) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    insertDirectlyToPreImagesCollection(opCtx, kPreImage1);
    insertDirectlyToPreImagesCollection(
        opCtx,
        BSON("_id" << BSON(ChangeStreamPreImageId::kNsUUIDFieldName
                           << kNsUUID << ChangeStreamPreImageId::kTsFieldName << Timestamp(2, 0))
                   << ChangeStreamPreImage::kOperationTimeFieldName << Date_t() << "preImage"
                   << BSON("x" << 1)));

    unittest::ServerParameterGuard featureFlagController(
        "featureFlagUseReplicatedTruncatesForDeletions", true);
    unittest::ServerParameterGuard sampleSizeController{"changeStreamPreImagesSamplePointsPerUUID",
                                                        2};

    auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);
    PreImagesTruncateMarkers truncateMarkers(opCtx, preImagesCollection);
    const auto markersSnapshot = truncateMarkers.getMarkersMap_forTest().getUnderlyingSnapshot();

    ASSERT_EQ(1, markersSnapshot->size());
    ASSERT_TRUE(markersSnapshot->contains(kNsUUID));
    const auto& markers = markersSnapshot->at(kNsUUID)->getMarkers_forTest();
    ASSERT_EQ(1, markers.size());
    ASSERT_EQ(extractRecordIdAndWallTime(kPreImage1).id, markers.front().lastRecord);
}

// A negative 'applyOpsIndex' also sorts inside the namespace range, but trips an assertion when
// decoded by equal-step sampling. It must not break marker initialization.
TEST_F(EqualStepSamplingStrategyTest, IgnoresRecordWithNegativeApplyOpsIndex) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    insertDirectlyToPreImagesCollection(opCtx, kPreImage1);
    insertDirectlyToPreImagesCollection(
        opCtx,
        BSON("_id" << BSON(ChangeStreamPreImageId::kNsUUIDFieldName
                           << kNsUUID << ChangeStreamPreImageId::kTsFieldName << Timestamp(2, 0)
                           << ChangeStreamPreImageId::kApplyOpsIndexFieldName << -1)
                   << ChangeStreamPreImage::kOperationTimeFieldName << Date_t() << "preImage"
                   << BSON("x" << 1)));

    unittest::ServerParameterGuard featureFlagController(
        "featureFlagUseReplicatedTruncatesForDeletions", true);
    unittest::ServerParameterGuard sampleSizeController{"changeStreamPreImagesSamplePointsPerUUID",
                                                        2};

    auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);
    PreImagesTruncateMarkers truncateMarkers(opCtx, preImagesCollection);
    const auto markersSnapshot = truncateMarkers.getMarkersMap_forTest().getUnderlyingSnapshot();

    ASSERT_EQ(1, markersSnapshot->size());
    ASSERT_TRUE(markersSnapshot->contains(kNsUUID));
    const auto& markers = markersSnapshot->at(kNsUUID)->getMarkers_forTest();
    ASSERT_EQ(1, markers.size());
    ASSERT_EQ(extractRecordIdAndWallTime(kPreImage1).id, markers.front().lastRecord);
}

// A malformed record between two valid records can be returned while stepping through the range.
// Equal-step sampling must skip it instead of decoding its RecordId.
TEST_F(EqualStepSamplingStrategyTest, IgnoresMidRangeRecordWithoutApplyOpsIndex) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    const auto preImage2 =
        ChangeStreamPreImage{ChangeStreamPreImageId{kNsUUID, Timestamp(2, 0), 0},
                             dateFromISOString("2024-01-01T00:00:02.000Z").getValue(),
                             BSON("x" << 2)};
    const auto preImage4 =
        ChangeStreamPreImage{ChangeStreamPreImageId{kNsUUID, Timestamp(4, 0), 0},
                             dateFromISOString("2024-01-01T00:00:04.000Z").getValue(),
                             BSON("x" << 4)};

    insertDirectlyToPreImagesCollection(opCtx, kPreImage1);
    insertDirectlyToPreImagesCollection(opCtx, preImage2.toBSON());
    insertDirectlyToPreImagesCollection(
        opCtx,
        BSON("_id" << BSON(ChangeStreamPreImageId::kNsUUIDFieldName
                           << kNsUUID << ChangeStreamPreImageId::kTsFieldName << Timestamp(3, 0))
                   << ChangeStreamPreImage::kOperationTimeFieldName << Date_t() << "preImage"
                   << BSON("x" << 3)));
    insertDirectlyToPreImagesCollection(opCtx, preImage4.toBSON());

    assertEqualRangeSampleForNsUUIDContainsExactPreimages(3, {kPreImage1, preImage4});
}

// The first record found when seeking to a namespace's minimum bound must also have a decodable
// RecordId. Otherwise equal-step sampling tries to decode its missing 'applyOpsIndex'.
TEST_F(EqualStepSamplingStrategyTest, IgnoresLowRecordWithoutApplyOpsIndex) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    insertDirectlyToPreImagesCollection(
        opCtx,
        BSON("_id" << BSON(ChangeStreamPreImageId::kNsUUIDFieldName
                           << kNsUUID << ChangeStreamPreImageId::kTsFieldName << Timestamp(0, 2))
                   << ChangeStreamPreImage::kOperationTimeFieldName << Date_t() << "preImage"
                   << BSON("x" << 1)));
    insertDirectlyToPreImagesCollection(opCtx, kPreImage1);

    unittest::ServerParameterGuard featureFlagController(
        "featureFlagUseReplicatedTruncatesForDeletions", true);
    unittest::ServerParameterGuard sampleSizeController{"changeStreamPreImagesSamplePointsPerUUID",
                                                        2};

    auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);
    PreImagesTruncateMarkers truncateMarkers(opCtx, preImagesCollection);
    const auto markersSnapshot = truncateMarkers.getMarkersMap_forTest().getUnderlyingSnapshot();

    ASSERT_EQ(1, markersSnapshot->size());
    ASSERT_TRUE(markersSnapshot->contains(kNsUUID));
    const auto& markers = markersSnapshot->at(kNsUUID)->getMarkers_forTest();
    ASSERT_EQ(1, markers.size());
    ASSERT_EQ(extractRecordIdAndWallTime(kPreImage1).id, markers.front().lastRecord);
}

// A record equal to the internal upper-bound sentinel has a valid int64 applyOpsIndex and must be
// decoded without 32-bit truncation.
TEST_F(EqualStepSamplingStrategyTest, HandlesRecordAtMaxSentinel) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);
    const auto sentinelPreImage = ChangeStreamPreImage{
        ChangeStreamPreImageId{kNsUUID, Timestamp::max(), std::numeric_limits<int64_t>::max()},
        Date_t(),
        BSON("x" << 1)};

    insertDirectlyToPreImagesCollection(opCtx, kPreImage1);
    insertDirectlyToPreImagesCollection(opCtx, sentinelPreImage.toBSON());

    unittest::ServerParameterGuard featureFlagController(
        "featureFlagUseReplicatedTruncatesForDeletions", true);
    unittest::ServerParameterGuard sampleSizeController{"changeStreamPreImagesSamplePointsPerUUID",
                                                        2};

    auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);
    PreImagesTruncateMarkers truncateMarkers(opCtx, preImagesCollection);
    const auto markersSnapshot = truncateMarkers.getMarkersMap_forTest().getUnderlyingSnapshot();

    ASSERT_EQ(1, markersSnapshot->size());
    ASSERT_TRUE(markersSnapshot->contains(kNsUUID));
    const auto& markers = markersSnapshot->at(kNsUUID)->getMarkers_forTest();
    ASSERT_EQ(2, markers.size());
    ASSERT_EQ(extractRecordIdAndWallTime(kPreImage1).id, markers.front().lastRecord);
    ASSERT_EQ(extractRecordIdAndWallTime(sentinelPreImage).id, markers.back().lastRecord);
}

}  // namespace
}  // namespace mongo
