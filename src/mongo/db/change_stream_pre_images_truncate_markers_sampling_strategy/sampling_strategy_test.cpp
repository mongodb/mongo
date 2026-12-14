// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#include "mongo/db/change_stream_pre_images_truncate_markers_sampling_strategy/sampling_strategy.h"

#include "mongo/db/change_stream_pre_image_test_helpers.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/unittest/unittest.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest

namespace mongo {
namespace {
using namespace change_stream_pre_image_test_helper;
using namespace pre_image_marker_initialization_internal;

/**
 * A stub SamplingStrategy that returns a configurable result and tracks whether it was called.
 */
class StubSamplingStrategy : public SamplingStrategy {
public:
    explicit StubSamplingStrategy(bool returnValue) : _returnValue(returnValue) {}

    [[nodiscard]] bool performSampling(OperationContext* opCtx,
                                       const CollectionAcquisition& preImagesCollection,
                                       MarkersMap& markersMap) override {
        _called = true;
        return _returnValue;
    }

    bool wasCalled() const {
        return _called;
    }

private:
    const bool _returnValue;
    bool _called = false;
};

class PrimaryWithFallbackSamplingStrategyTest : public CatalogTestFixture,
                                                public ChangeStreamPreImageTestConstants {};

TEST_F(PrimaryWithFallbackSamplingStrategyTest, PrimarySucceeds_FallbackNotCalled) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);
    auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);

    auto primary = std::make_unique<StubSamplingStrategy>(true);
    auto fallback = std::make_unique<StubSamplingStrategy>(true);
    auto* primaryPtr = primary.get();
    auto* fallbackPtr = fallback.get();

    PrimaryWithFallbackSamplingStrategy strategy(std::move(primary), std::move(fallback));

    MarkersMap markersMap;
    ASSERT_TRUE(strategy.performSampling(opCtx, preImagesCollection, markersMap));
    ASSERT_TRUE(primaryPtr->wasCalled());
    ASSERT_FALSE(fallbackPtr->wasCalled());
}

TEST_F(PrimaryWithFallbackSamplingStrategyTest, PrimaryFails_FallbackSucceeds) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);
    auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);

    auto primary = std::make_unique<StubSamplingStrategy>(false);
    auto fallback = std::make_unique<StubSamplingStrategy>(true);
    auto* primaryPtr = primary.get();
    auto* fallbackPtr = fallback.get();

    PrimaryWithFallbackSamplingStrategy strategy(std::move(primary), std::move(fallback));

    MarkersMap markersMap;
    ASSERT_TRUE(strategy.performSampling(opCtx, preImagesCollection, markersMap));
    ASSERT_TRUE(primaryPtr->wasCalled());
    ASSERT_TRUE(fallbackPtr->wasCalled());
}

TEST_F(PrimaryWithFallbackSamplingStrategyTest, BothFail_ReturnsFalse) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);
    auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);

    auto primary = std::make_unique<StubSamplingStrategy>(false);
    auto fallback = std::make_unique<StubSamplingStrategy>(false);
    auto* primaryPtr = primary.get();
    auto* fallbackPtr = fallback.get();

    PrimaryWithFallbackSamplingStrategy strategy(std::move(primary), std::move(fallback));

    MarkersMap markersMap;
    ASSERT_FALSE(strategy.performSampling(opCtx, preImagesCollection, markersMap));
    ASSERT_TRUE(primaryPtr->wasCalled());
    ASSERT_TRUE(fallbackPtr->wasCalled());
}

// A record with a numeric 'ts' sorts below the minimum RecordId for its nsUUID. Sampling must not
// consider it as the highest record for that nsUUID.
class SampleLastRecordPerNsUUIDTest : public CatalogTestFixture,
                                      public ChangeStreamPreImageTestConstants {};

TEST_F(SampleLastRecordPerNsUUIDTest, IgnoresMalformedRecords) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    insertDirectlyToPreImagesCollection(opCtx, makeMalformedPreImageDoc(kNsUUID));
    insertDirectlyToPreImagesCollection(opCtx, kPreImage1);
    insertDirectlyToPreImagesCollection(opCtx, kPreImage2);

    const auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);
    const auto lastRecords = sampleLastRecordPerNsUUID(opCtx, preImagesCollection);

    ASSERT_EQ(lastRecords.size(), 1);
    const auto lastRecord = lastRecords.find(kNsUUID);
    ASSERT(lastRecord != lastRecords.end());
    ASSERT_EQ(lastRecord->second.id, extractRecordIdAndWallTime(kPreImage2).id);
}

// Verify that skipping malformed records does not change which record is considered highest for
// each of several nsUUIDs.
TEST_F(SampleLastRecordPerNsUUIDTest, MultipleNsUUIDsWithMalformedRecords) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    insertDirectlyToPreImagesCollection(opCtx, makeMalformedPreImageDoc(kNsUUID));
    insertDirectlyToPreImagesCollection(opCtx, kPreImage1);
    insertDirectlyToPreImagesCollection(opCtx, kPreImage2);

    insertDirectlyToPreImagesCollection(opCtx, makeMalformedPreImageDoc(kNsUUIDOther));
    insertDirectlyToPreImagesCollection(opCtx, kPreImageOtherMin);
    insertDirectlyToPreImagesCollection(opCtx, kPreImageOther);

    const auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);
    const auto lastRecords = sampleLastRecordPerNsUUID(opCtx, preImagesCollection);

    ASSERT_EQ(lastRecords.size(), 2);
    ASSERT_EQ(lastRecords.find(kNsUUID)->second.id, extractRecordIdAndWallTime(kPreImage2).id);
    ASSERT_EQ(lastRecords.find(kNsUUIDOther)->second.id,
              extractRecordIdAndWallTime(kPreImageOther).id);
}

// A malformed record that is the only record for its nsUUID must not produce a sample at all.
TEST_F(SampleLastRecordPerNsUUIDTest, OnlyMalformedRecordsProduceNoSamples) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    insertDirectlyToPreImagesCollection(opCtx, makeMalformedPreImageDoc(kNsUUID));
    insertDirectlyToPreImagesCollection(opCtx, makeMalformedPreImageDoc(kNsUUIDOther));

    const auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);
    const auto lastRecords = sampleLastRecordPerNsUUID(opCtx, preImagesCollection);

    ASSERT_EQ(lastRecords.size(), 0);
}

TEST_F(SampleLastRecordPerNsUUIDTest, IgnoresRecordWithoutNsUUID) {
    auto opCtx = operationContext();
    createPreImagesCollection(opCtx);

    insertDirectlyToPreImagesCollection(
        opCtx,
        BSON("_id" << BSON("ts" << Timestamp(2, 0) << "applyOpsIndex" << 0) << "operationTime"
                   << Date_t() << "preImage" << BSON("x" << 1)));

    const auto preImagesCollection = acquirePreImagesCollectionForRead(opCtx);
    const auto lastRecords = sampleLastRecordPerNsUUID(opCtx, preImagesCollection);
    ASSERT_EQ(lastRecords.size(), 0);
}

}  // namespace
}  // namespace mongo
