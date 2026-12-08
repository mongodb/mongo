// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/timeseries/bucket_catalog/bucket_state_registry.h"

#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/oid.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/timeseries/bucket_catalog/bucket.h"
#include "mongo/db/timeseries/bucket_catalog/bucket_catalog.h"
#include "mongo/db/timeseries/bucket_catalog/bucket_catalog_internal.h"
#include "mongo/db/timeseries/bucket_catalog/bucket_identifiers.h"
#include "mongo/db/timeseries/bucket_catalog/bucket_metadata.h"
#include "mongo/db/timeseries/bucket_catalog/execution_stats.h"
#include "mongo/db/timeseries/bucket_catalog/global_bucket_catalog.h"
#include "mongo/db/timeseries/bucket_catalog/rollover.h"
#include "mongo/db/timeseries/bucket_catalog/write_batch.h"
#include "mongo/db/timeseries/timeseries_gen.h"
#include "mongo/db/timeseries/timeseries_test_fixture.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/concurrency/with_lock.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/time_support.h"

#include <chrono>
#include <exception>
#include <future>
#include <mutex>
#include <string_view>
#include <thread>

#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>

namespace mongo::timeseries::bucket_catalog {
namespace {

class BucketStateRegistryTest : public GlobalBucketCatalog, public TimeseriesTestFixture {
public:
    BucketStateRegistryTest() {}

    // Only call when no other thread is modifying the registry, so the reported stats
    // and registry contents can be compared exactly.
    void assertStatsMatchRegistry() {
        BSONObjBuilder builder;
        appendStats(bucketStateRegistry, builder);
        const auto result = builder.obj();
        const auto stats = result.getObjectField("stateManagement");

        std::lock_guard lk{bucketStateRegistry.mutex};
        ASSERT_EQ(stats["bucketsManaged"].safeNumberLong(),
                  bucketStateRegistry.bucketStates.size());
        ASSERT_EQ(stats["currentEra"].safeNumberLong(), bucketStateRegistry.currentEra);
        ASSERT_EQ(stats["erasWithRemainingBuckets"].safeNumberLong(),
                  bucketStateRegistry.bucketsPerEra.size());
        ASSERT_EQ(stats["trackedClearOperations"].safeNumberLong(),
                  bucketStateRegistry.clearedSets.size());
    }

    void tearDown() override {
        assertStatsMatchRegistry();
        TimeseriesTestFixture::tearDown();
    }

    void clearById(const UUID& uuid, const OID& oid, std::uint8_t stripeNumber = 0) {
        directWriteStart(bucketStateRegistry, BucketId{uuid, oid, stripeNumber});
        directWriteFinish(bucketStateRegistry, BucketId{uuid, oid, stripeNumber});
    }

    bool hasBeenCleared(Bucket& bucket) {
        auto state = materializeAndGetBucketState(bucketStateRegistry, &bucket);
        if (!state.has_value()) {
            return false;
        }

        return visit(OverloadedVisitor{[](BucketState bucketState) {
                                           return bucketState == BucketState::kCleared ||
                                               bucketState == BucketState::kPreparedAndCleared;
                                       },
                                       [](DirectWriteCounter dwcount) {
                                           return false;
                                       }},
                     *state);
    }

    ExecutionStatsController& stats(Bucket& bucket) {
        if (bucket.bucketId.collectionUUID == uuid1)
            return info1.stats;
        else if (bucket.bucketId.collectionUUID == uuid2)
            return info2.stats;
        else if (bucket.bucketId.collectionUUID == uuid3)
            return info3.stats;
        else {
            MONGO_UNREACHABLE;
        }
    }

    Bucket& createBucket(BatchedInsertContext& info, Date_t time) {
        auto ptr = &internal::allocateBucket(*this,
                                             *stripes[info.stripeNumber],
                                             withLock,
                                             info.key,
                                             info.options,
                                             time,
                                             nullptr,
                                             info.stats);
        EXPECT_FALSE(hasBeenCleared(*ptr));
        return *ptr;
    }

    bool cannotAccessBucket(Bucket& bucket) {
        if (hasBeenCleared(bucket)) {
            internal::removeBucket(*this,
                                   *stripes[internal::getStripeNumber(*this, bucket.key)],
                                   withLock,
                                   bucket,
                                   stats(bucket));
            return true;
        } else {
            return false;
        }
    }

    void checkAndRemoveClearedBucket(Bucket& bucket) {
        auto a = internal::findBucket(bucketStateRegistry,
                                      *stripes[internal::getStripeNumber(*this, bucket.key)],
                                      withLock,
                                      bucket.bucketId,
                                      internal::IgnoreBucketState::kYes);
        ASSERT(a == &bucket);
        auto b = internal::findBucket(bucketStateRegistry,
                                      *stripes[internal::getStripeNumber(*this, bucket.key)],
                                      withLock,
                                      bucket.bucketId,
                                      internal::IgnoreBucketState::kNo);
        ASSERT(b == nullptr);
        internal::removeBucket(*this,
                               *stripes[internal::getStripeNumber(*this, bucket.key)],
                               withLock,
                               bucket,
                               stats(bucket));
    }

    bool doesBucketStateMatch(const BucketId& bucketId,
                              boost::optional<BucketState> expectedBucketState) {
        auto state = getBucketState(bucketStateRegistry, bucketId);
        if (!state.has_value()) {
            // We don't expect the bucket to be tracked within the BucketStateRegistry.
            return !expectedBucketState.has_value();
        } else if (holds_alternative<DirectWriteCounter>(*state)) {
            // If the state is tracked by a direct write counter, then the states are not equal.
            return false;
        }

        // Interpret the variant value as BucketState and check it against the expected value.
        auto bucketState = std::get<BucketState>(*state);
        return bucketState == expectedBucketState.value();
    }

    bool doesBucketHaveDirectWrite(const BucketId& bucketId) {
        auto state = getBucketState(bucketStateRegistry, bucketId);
        return state.has_value() && holds_alternative<DirectWriteCounter>(*state);
    }

    WithLock withLock = WithLock::withoutLock();
    UUID uuid1 = UUID::gen();
    UUID uuid2 = UUID::gen();
    UUID uuid3 = UUID::gen();
    BSONElement elem;
    tracking::Context trackingContext;
    BucketMetadata bucketMetadata{trackingContext, elem, boost::none};
    BucketKey bucketKey1{uuid1, bucketMetadata};
    BucketKey bucketKey2{uuid2, bucketMetadata};
    BucketKey bucketKey3{uuid3, bucketMetadata};
    Date_t date = Date_t::now();
    TimeseriesOptions options;
    ExecutionStatsController stats1 = internal::getOrInitializeExecutionStats(*this, uuid1);
    ExecutionStatsController stats2 = internal::getOrInitializeExecutionStats(*this, uuid1);
    ExecutionStatsController stats3 = internal::getOrInitializeExecutionStats(*this, uuid1);
    std::vector<BatchedInsertTuple> measurementsTimesAndIndices1;
    std::vector<BatchedInsertTuple> measurementsTimesAndIndices2;
    std::vector<BatchedInsertTuple> measurementsTimesAndIndices3;
    BatchedInsertContext info1{bucketKey1,
                               internal::getStripeNumber(*this, bucketKey1),
                               options,
                               stats1,
                               measurementsTimesAndIndices1};
    BatchedInsertContext info2{bucketKey2,
                               internal::getStripeNumber(*this, bucketKey2),
                               options,
                               stats2,
                               measurementsTimesAndIndices2};
    BatchedInsertContext info3{bucketKey3,
                               internal::getStripeNumber(*this, bucketKey3),
                               options,
                               stats3,
                               measurementsTimesAndIndices3};
};


TEST_F(BucketStateRegistryTest, StatsDoNotWaitForRegistryMutex) {
    // Populate all four fields so this also checks the values published before taking the lock.
    createBucket(info1, date);
    clear(*this, uuid2);

    std::promise<BSONObj> result;
    auto future = result.get_future();
    {
        std::unique_lock lk{bucketStateRegistry.mutex};
        std::thread reader([&] {
            try {
                BSONObjBuilder builder;
                appendStats(bucketStateRegistry, builder);
                result.set_value(builder.obj());
            } catch (...) {
                result.set_exception(std::current_exception());
            }
        });
        // Unlock before joining on both success and failure, so a regression fails rather than
        // deadlocking during cleanup.
        ScopeGuard cleanup([&] {
            lk.unlock();
            reader.join();
        });
        const auto status = future.wait_for(std::chrono::seconds{30});
        ASSERT_TRUE(status == std::future_status::ready)
            << "appendStats did not complete within 30 seconds while the registry mutex was held";
    }

    const auto resultObj = future.get();
    const auto stats = resultObj.getObjectField("stateManagement");
    ASSERT_EQ(stats["bucketsManaged"].safeNumberLong(), 1);
    ASSERT_EQ(stats["currentEra"].safeNumberLong(), 1);
    ASSERT_EQ(stats["erasWithRemainingBuckets"].safeNumberLong(), 1);
    ASSERT_EQ(stats["trackedClearOperations"].safeNumberLong(), 1);
}

TEST_F(BucketStateRegistryTest, StatsTrackRegistryMutations) {
    assertStatsMatchRegistry();
    auto& bucket = createBucket(info1, date);
    const auto bucketId = bucket.bucketId;
    assertStatsMatchRegistry();

    clear(*this, uuid2);
    clear(*this, uuid3);
    assertStatsMatchRegistry();

    // Materializing rehomes the bucket's era and removes both obsolete clear operations.
    ASSERT_FALSE(hasBeenCleared(bucket));
    ASSERT_EQ(getClearedSetsCount(bucketStateRegistry), 0);
    assertStatsMatchRegistry();

    const BucketId directWriteId{uuid2, OID::gen(), 0};
    addDirectWrite(bucketStateRegistry, directWriteId);
    assertStatsMatchRegistry();
    removeDirectWrite(bucketStateRegistry, directWriteId);
    assertStatsMatchRegistry();

    freezeBucket(bucketStateRegistry, directWriteId);
    assertStatsMatchRegistry();
    stopTrackingBucketState(bucketStateRegistry, directWriteId);
    assertStatsMatchRegistry();
    stopTrackingBucketState(bucketStateRegistry, bucketId);
    assertStatsMatchRegistry();
}

TEST_F(BucketStateRegistryTest, TransitionsFromUntrackedState) {
    // Start with an untracked bucket in the registry.
    auto& bucket = createBucket(info1, date);
    stopTrackingBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, boost::none));

    // We expect a no-op when attempting to stop tracking an already untracked bucket.
    stopTrackingBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, boost::none));

    // We expect a no-op when clearing an untracked bucket.
    clearBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, boost::none));

    // We expect transition to 'kNormal' to succeed.
    ASSERT_OK(initializeBucketState(bucketStateRegistry, bucket.bucketId));
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kNormal));
    // Reset the state.
    stopTrackingBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, boost::none));

    // We expect direct writes to succeed on untracked buckets.
    addDirectWrite(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketHaveDirectWrite(bucket.bucketId));
    // Reset the state.
    removeDirectWrite(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, boost::none));

    // We expect transition to 'kFrozen' to succeed.
    freezeBucket(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kFrozen));
}

using BucketStateRegistryTestDeathTest = BucketStateRegistryTest;
DEATH_TEST_F(BucketStateRegistryTestDeathTest, CannotPrepareAnUntrackedBucket, "invariant") {
    // Start with an untracked bucket in the registry.
    auto& bucket = createBucket(info1, date);
    stopTrackingBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, boost::none));

    // We expect to invariant when attempting to prepare an untracked bucket.
    EXPECT_TRUE(prepareBucketState(bucketStateRegistry, bucket.bucketId) ==
                StateChangeSuccessful::kNo);
}

DEATH_TEST_F(BucketStateRegistryTestDeathTest, CannotInitializeAnUnclearedBucket, "invariant") {
    // Start with a 'kNormal' bucket in the registry.
    auto& bucket = createBucket(info1, date);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kNormal));

    // We expect initialize to invariant.
    ASSERT_OK(initializeBucketState(bucketStateRegistry, bucket.bucketId));
}

TEST_F(BucketStateRegistryTest, TransitionsFromNormalState) {
    // Start with a 'kNormal' bucket in the registry.
    auto& bucket = createBucket(info1, date);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kNormal));

    // We can stop tracking a 'kNormal' bucket.
    stopTrackingBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, boost::none));
    // Reset the state.
    ASSERT_OK(initializeBucketState(bucketStateRegistry, bucket.bucketId));

    // We expect transition to 'kPrepared' to succeed.
    (void)prepareBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kPrepared));
    // Reset the state.
    (void)unprepareBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kNormal));

    // We expect transition to 'kClear' to succeed.
    clearBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kCleared));
    // Reset the state.
    stopTrackingBucketState(bucketStateRegistry, bucket.bucketId);
    ASSERT_OK(initializeBucketState(bucketStateRegistry, bucket.bucketId));
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kNormal));

    // We expect direct writes to succeed on 'kNormal' buckets.
    addDirectWrite(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketHaveDirectWrite(bucket.bucketId));
    // Reset the state.
    removeDirectWrite(bucketStateRegistry, bucket.bucketId);
    stopTrackingBucketState(bucketStateRegistry, bucket.bucketId);
    ASSERT_OK(initializeBucketState(bucketStateRegistry, bucket.bucketId));
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kNormal));

    // We expect transition to 'kFrozen' to succeed.
    freezeBucket(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kFrozen));
}

TEST_F(BucketStateRegistryTest, TransitionsFromClearedState) {
    // Start with a 'kCleared' bucket in the registry.
    auto& bucket = createBucket(info1, date);
    clearBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kCleared));

    // We expect transition to 'kCleared' to succeed.
    clearBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kCleared));

    // We can stop tracking a 'kCleared' bucket.
    stopTrackingBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, boost::none));
    // Reset the state.
    ASSERT_OK(initializeBucketState(bucketStateRegistry, bucket.bucketId));
    clearBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kCleared));

    // We expect transition to 'kNormal' to succeed.
    ASSERT_OK(initializeBucketState(bucketStateRegistry, bucket.bucketId).code());
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kNormal));
    // Reset the state.
    clearBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kCleared));

    // We expect transition to 'kPrepared' to fail.
    EXPECT_TRUE(prepareBucketState(bucketStateRegistry, bucket.bucketId) ==
                StateChangeSuccessful::kNo);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kCleared));

    // We expect direct writes to succeed on 'kCleared' buckets.
    addDirectWrite(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketHaveDirectWrite(bucket.bucketId));
    // Reset the state.
    removeDirectWrite(bucketStateRegistry, bucket.bucketId);
    clearBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kCleared));

    // We expect transition to 'kFrozen' to succeed.
    freezeBucket(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kFrozen));
}

TEST_F(BucketStateRegistryTest, TransitionsFromFrozenState) {
    // Start with a 'kFrozen' bucket in the registry.
    auto& bucket = createBucket(info1, date);
    freezeBucket(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kFrozen));

    // We expect transition to 'kCleared' to fail.
    clearBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kFrozen));

    // We expect transition to 'kPrepared' to fail.
    EXPECT_TRUE(prepareBucketState(bucketStateRegistry, bucket.bucketId) ==
                StateChangeSuccessful::kNo);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kFrozen));

    // We expect direct writes leave the state as 'kFrozen'.
    addDirectWrite(bucketStateRegistry, bucket.bucketId);
    EXPECT_FALSE(doesBucketHaveDirectWrite(bucket.bucketId));
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kFrozen));

    // We cannot untrack a 'kFrozen' bucket.
    stopTrackingBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kFrozen));

    // We cannot initialize bucket state for a bucket that is already frozen.
    auto status = initializeBucketState(bucketStateRegistry, bucket.bucketId);
    ASSERT_NOT_OK(status);
    EXPECT_EQ(status.code(), ErrorCodes::TimeseriesBucketFrozen);
}

TEST_F(BucketStateRegistryTest, TransitionsFromPreparedState) {
    // Start with a 'kPrepared' bucket in the registry.
    auto& bucket = createBucket(info1, date);
    (void)prepareBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kPrepared));

    // We expect direct writes to fail and leave the state as 'kPrepared'.
    (void)addDirectWrite(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kPrepared));

    // We expect unpreparing bucket will transition the bucket state to 'kNormal'.
    unprepareBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kNormal));
    // Reset the state.
    (void)prepareBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kPrepared));

    // We expect transition to 'kCleared' to succeed and update the state as 'kPreparedAndCleared'.
    clearBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kPreparedAndCleared));
    // Reset the state.
    stopTrackingBucketState(bucketStateRegistry, bucket.bucketId);
    ASSERT_OK(initializeBucketState(bucketStateRegistry, bucket.bucketId));
    (void)prepareBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kPrepared));

    // We can untrack a 'kPrepared' bucket
    stopTrackingBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, boost::none));
    // Reset the state.
    ASSERT_OK(initializeBucketState(bucketStateRegistry, bucket.bucketId));
    (void)prepareBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kPrepared));

    // We expect transition to 'kFrozen' to succeed.
    freezeBucket(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kPreparedAndFrozen));
}

DEATH_TEST_F(BucketStateRegistryTestDeathTest, CannotInitializeAPreparedBucket, "invariant") {
    // Start with a 'kPrepared' bucket in the registry.
    auto& bucket = createBucket(info1, date);
    ASSERT_OK(initializeBucketState(bucketStateRegistry, bucket.bucketId));
    (void)prepareBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kPrepared));

    // We expect to invariant when attempting to prepare an 'kPrepared' bucket.
    ASSERT_OK(initializeBucketState(bucketStateRegistry, bucket.bucketId));
}

DEATH_TEST_F(BucketStateRegistryTestDeathTest, CannotPrepareAnAlreadyPreparedBucket, "invariant") {
    // Start with a 'kPrepared' bucket in the registry.
    auto& bucket = createBucket(info1, date);
    ASSERT_OK(initializeBucketState(bucketStateRegistry, bucket.bucketId));
    (void)prepareBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kPrepared));
    // We expect to invariant when attempting to prepare an untracked bucket.
    (void)prepareBucketState(bucketStateRegistry, bucket.bucketId);
}

TEST_F(BucketStateRegistryTest, TransitionsFromPreparedAndClearedState) {
    // Start with a 'kPreparedAndCleared' bucket in the registry.
    auto& bucket = createBucket(info1, date);
    (void)prepareBucketState(bucketStateRegistry, bucket.bucketId);
    clearBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kPreparedAndCleared));

    // We expect transition to 'kPrepared' to fail.
    EXPECT_TRUE(prepareBucketState(bucketStateRegistry, bucket.bucketId) ==
                StateChangeSuccessful::kNo);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kPreparedAndCleared));

    // We expect direct writes to fail and leave the state as 'kPreparedAndCleared'.
    (void)addDirectWrite(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kPreparedAndCleared));

    // We expect clearing the bucket state will not affect the state.
    clearBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kPreparedAndCleared));

    // We expect untracking 'kPreparedAndCleared' buckets to remove the state.
    stopTrackingBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, boost::none));
    // Reset the state.
    ASSERT_OK(initializeBucketState(bucketStateRegistry, bucket.bucketId));
    EXPECT_TRUE(prepareBucketState(bucketStateRegistry, bucket.bucketId) ==
                StateChangeSuccessful::kYes);
    clearBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kPreparedAndCleared));

    // We expect unpreparing 'kPreparedAndCleared' buckets to transition to 'kCleared'.
    unprepareBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kCleared));
    // Reset the state.
    stopTrackingBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, boost::none));
    ASSERT_OK(initializeBucketState(bucketStateRegistry, bucket.bucketId));
    EXPECT_TRUE(prepareBucketState(bucketStateRegistry, bucket.bucketId) ==
                StateChangeSuccessful::kYes);
    clearBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kPreparedAndCleared));

    // We expect transition to 'kFrozen' to succeed.
    freezeBucket(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kPreparedAndFrozen));
}

TEST_F(BucketStateRegistryTest, TransitionsFromPreparedAndFrozenState) {
    // Start with a 'kPreparedAndFrozen' bucket in the registry.
    auto& bucket = createBucket(info1, date);
    (void)prepareBucketState(bucketStateRegistry, bucket.bucketId);
    freezeBucket(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kPreparedAndFrozen));
    auto& bucket2 = createBucket(info2, date);
    (void)prepareBucketState(bucketStateRegistry, bucket2.bucketId);
    freezeBucket(bucketStateRegistry, bucket2.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket2.bucketId, BucketState::kPreparedAndFrozen));

    // We expect transition to 'kPrepared' to fail.
    EXPECT_TRUE(prepareBucketState(bucketStateRegistry, bucket.bucketId) ==
                StateChangeSuccessful::kNo);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kPreparedAndFrozen));

    // We expect direct writes to fail and leave the state as 'kPreparedAndCleared'.
    (void)addDirectWrite(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kPreparedAndFrozen));

    // We expect clearing the bucket state will not affect the state.
    clearBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kPreparedAndFrozen));

    // We expect untracking 'kPreparedAndFrozen' buckets to transition the state to 'kFrozen'.
    stopTrackingBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kFrozen));

    // We expect unpreparing 'kPreparedAndCleared' buckets to transition to 'kFrozen'.
    unprepareBucketState(bucketStateRegistry, bucket2.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket2.bucketId, BucketState::kFrozen));
}

TEST_F(BucketStateRegistryTest, TransitionsFromDirectWriteState) {
    // Start with a bucket with a direct write in the registry.
    auto& bucket = createBucket(info1, date);
    auto bucketState = addDirectWrite(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketHaveDirectWrite(bucket.bucketId));
    auto originalDirectWriteCount = std::get<DirectWriteCounter>(bucketState);

    // We expect future direct writes to add-on.
    bucketState = addDirectWrite(bucketStateRegistry, bucket.bucketId);
    auto newDirectWriteCount = std::get<DirectWriteCounter>(bucketState);
    EXPECT_GT(newDirectWriteCount, originalDirectWriteCount);

    // We expect untracking to leave the state unaffected.
    stopTrackingBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketHaveDirectWrite(bucket.bucketId));

    // We expect transition to 'kNormal' to return a WriteConflict.
    EXPECT_EQ(initializeBucketState(bucketStateRegistry, bucket.bucketId),
              ErrorCodes::WriteConflict);
    EXPECT_TRUE(doesBucketHaveDirectWrite(bucket.bucketId));

    // We expect transition to 'kCleared' to leave the state unaffected.
    clearBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketHaveDirectWrite(bucket.bucketId));

    // We expect transition to 'kPrepared' to leave the state unaffected.
    (void)prepareBucketState(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketHaveDirectWrite(bucket.bucketId));

    // We expect transition to 'kFrozen' to succeed.
    freezeBucket(bucketStateRegistry, bucket.bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucket.bucketId, BucketState::kFrozen));
}

TEST_F(BucketStateRegistryTest, EraAdvancesAsExpected) {
    // When allocating new buckets, we expect their era value to match the BucketCatalog's era.
    EXPECT_EQ(getCurrentEra(bucketStateRegistry), 0);
    auto& bucket1 = createBucket(info1, date);
    EXPECT_EQ(getCurrentEra(bucketStateRegistry), 0);
    EXPECT_EQ(bucket1.lastChecked, 0);

    // When clearing buckets, we expect the BucketCatalog's era value to increase while the cleared
    // bucket era values should remain unchanged.
    clear(*this, uuid1);
    EXPECT_EQ(getCurrentEra(bucketStateRegistry), 1);
    EXPECT_EQ(bucket1.lastChecked, 0);

    // When clearing buckets of one namespace, we expect the era of buckets of any other namespace
    // to not change.
    auto& bucket2 = createBucket(info1, date);
    auto& bucket3 = createBucket(info2, date);
    EXPECT_EQ(getCurrentEra(bucketStateRegistry), 1);
    EXPECT_EQ(bucket2.lastChecked, 1);
    EXPECT_EQ(bucket3.lastChecked, 1);
    clear(*this, uuid1);
    EXPECT_EQ(getCurrentEra(bucketStateRegistry), 2);
    EXPECT_EQ(bucket3.lastChecked, 1);
    EXPECT_EQ(bucket1.lastChecked, 0);
    EXPECT_EQ(bucket2.lastChecked, 1);

    // Era also advances when clearing by OID
    clearById(uuid1, OID());
    EXPECT_EQ(getCurrentEra(bucketStateRegistry), 4);
}

TEST_F(BucketStateRegistryTest, EraCountMapUpdatedCorrectly) {
    // Creating a bucket in a new era should add a counter for that era to the map.
    auto& bucket1 = createBucket(info1, date);
    EXPECT_EQ(bucket1.lastChecked, 0);
    EXPECT_EQ(getBucketCountForEra(bucketStateRegistry, 0), 1);
    clear(*this, uuid1);
    checkAndRemoveClearedBucket(bucket1);

    // When the last bucket in an era is destructed, the counter in the map should be removed.
    EXPECT_EQ(getBucketCountForEra(bucketStateRegistry, 0), 0);

    // If there are still buckets in the era, however, the counter should still exist in the
    // map.
    auto& bucket2 = createBucket(info1, date);
    auto& bucket3 = createBucket(info2, date);
    EXPECT_EQ(bucket2.lastChecked, 1);
    EXPECT_EQ(bucket3.lastChecked, 1);
    EXPECT_EQ(getBucketCountForEra(bucketStateRegistry, 1), 2);
    clear(*this, uuid2);
    checkAndRemoveClearedBucket(bucket3);
    EXPECT_EQ(getBucketCountForEra(bucketStateRegistry, 1), 1);

    // A bucket in one era being destroyed and the counter decrementing should not affect a
    // different era's counter.
    auto& bucket4 = createBucket(info2, date);
    EXPECT_EQ(bucket4.lastChecked, 2);
    EXPECT_EQ(getBucketCountForEra(bucketStateRegistry, 2), 1);
    clear(*this, uuid2);
    checkAndRemoveClearedBucket(bucket4);
    EXPECT_EQ(getBucketCountForEra(bucketStateRegistry, 2), 0);
    EXPECT_EQ(getBucketCountForEra(bucketStateRegistry, 1), 1);
}

TEST_F(BucketStateRegistryTest, HasBeenClearedFunctionReturnsAsExpected) {
    auto& bucket1 = createBucket(info1, date);
    auto& bucket2 = createBucket(info2, date);
    EXPECT_EQ(bucket1.lastChecked, 0);
    EXPECT_EQ(bucket2.lastChecked, 0);

    // After a clear operation, _isMemberOfClearedSet returns whether a particular bucket was
    // cleared or not. It also advances the bucket's era up to the most recent era.
    EXPECT_FALSE(cannotAccessBucket(bucket1));
    EXPECT_FALSE(cannotAccessBucket(bucket2));
    EXPECT_EQ(getBucketCountForEra(bucketStateRegistry, 0), 2);
    clear(*this, uuid2);
    EXPECT_FALSE(cannotAccessBucket(bucket1));
    EXPECT_EQ(getBucketCountForEra(bucketStateRegistry, 0), 1);
    EXPECT_EQ(bucket1.lastChecked, 1);
    ASSERT(cannotAccessBucket(bucket2));

    // Sanity check that all this still works with multiple buckets in a namespace being cleared.
    auto& bucket3 = createBucket(info2, date);
    bucket3.rolloverReason =
        RolloverReason::kTimeBackward;  // Rollover before opening another bucket
    auto& bucket4 = createBucket(info2, date);
    EXPECT_EQ(bucket3.lastChecked, 1);
    EXPECT_EQ(bucket4.lastChecked, 1);
    clear(*this, uuid2);
    ASSERT(cannotAccessBucket(bucket3));
    ASSERT(cannotAccessBucket(bucket4));
    auto& bucket5 = createBucket(info2, date);
    EXPECT_EQ(bucket5.lastChecked, 2);
    clear(*this, uuid2);
    ASSERT(cannotAccessBucket(bucket5));
    // _isMemberOfClearedSet should be able to advance a bucket by multiple eras.
    EXPECT_EQ(bucket1.lastChecked, 1);
    EXPECT_EQ(getBucketCountForEra(bucketStateRegistry, 1), 1);
    EXPECT_EQ(getBucketCountForEra(bucketStateRegistry, 3), 0);
    EXPECT_FALSE(cannotAccessBucket(bucket1));
    EXPECT_EQ(bucket1.lastChecked, 3);
    EXPECT_EQ(getBucketCountForEra(bucketStateRegistry, 1), 0);
    EXPECT_EQ(getBucketCountForEra(bucketStateRegistry, 3), 1);

    // _isMemberOfClearedSet works even if the bucket wasn't cleared in the most recent clear.
    clear(*this, uuid1);
    auto& bucket6 = createBucket(info2, date);
    EXPECT_EQ(bucket6.lastChecked, 4);
    clear(*this, uuid2);
    EXPECT_EQ(getBucketCountForEra(bucketStateRegistry, 3), 1);
    EXPECT_EQ(getBucketCountForEra(bucketStateRegistry, 4), 1);
    ASSERT(cannotAccessBucket(bucket1));
    ASSERT(cannotAccessBucket(bucket6));
    EXPECT_EQ(getBucketCountForEra(bucketStateRegistry, 3), 0);
    EXPECT_EQ(getBucketCountForEra(bucketStateRegistry, 4), 0);
}

TEST_F(BucketStateRegistryTest, ClearRegistryGarbageCollection) {
    auto& bucket1 = createBucket(info1, date);
    auto& bucket2 = createBucket(info2, date);
    EXPECT_EQ(bucket1.lastChecked, 0);
    EXPECT_EQ(bucket2.lastChecked, 0);
    EXPECT_EQ(getClearedSetsCount(bucketStateRegistry), 0);
    clear(*this, uuid1);
    checkAndRemoveClearedBucket(bucket1);
    // Era 0 still has non-zero count after this clear because bucket2 is still in era 0.
    EXPECT_EQ(getClearedSetsCount(bucketStateRegistry), 1);
    clear(*this, uuid2);
    checkAndRemoveClearedBucket(bucket2);
    // Bucket2 gets deleted, which makes era 0's count decrease to 0, then clear registry gets
    // cleaned.
    EXPECT_EQ(getClearedSetsCount(bucketStateRegistry), 0);

    auto& bucket3 = createBucket(info1, date);
    auto& bucket4 = createBucket(info2, date);
    EXPECT_EQ(bucket3.lastChecked, 2);
    EXPECT_EQ(bucket4.lastChecked, 2);
    clear(*this, uuid1);
    checkAndRemoveClearedBucket(bucket3);
    // Era 2 still has bucket4 in it, so its count remains non-zero.
    EXPECT_EQ(getClearedSetsCount(bucketStateRegistry), 1);
    auto& bucket5 = createBucket(info1, date);
    bucket4.rolloverReason =
        RolloverReason::kTimeBackward;  // Rollover before opening another bucket
    auto& bucket6 = createBucket(info2, date);
    EXPECT_EQ(bucket5.lastChecked, 3);
    EXPECT_EQ(bucket6.lastChecked, 3);
    clear(*this, uuid1);
    checkAndRemoveClearedBucket(bucket5);

    EXPECT_EQ(bucket4.lastChecked, 2);
    // Eras 2 and 3 still have bucket4 and bucket6 in them respectively, so their counts remain
    // non-zero.
    EXPECT_EQ(getClearedSetsCount(bucketStateRegistry), 2);

    clear(*this, uuid2);
    checkAndRemoveClearedBucket(bucket4);
    checkAndRemoveClearedBucket(bucket6);
    // Eras 2 and 3 have their counts become 0 because bucket4 and bucket6 are cleared. The clear
    // registry is emptied.
    EXPECT_EQ(getClearedSetsCount(bucketStateRegistry), 0);

    auto& bucket7 = createBucket(info1, date);
    auto& bucket8 = createBucket(info3, date);
    EXPECT_EQ(bucket7.lastChecked, 5);
    EXPECT_EQ(bucket8.lastChecked, 5);
    clear(*this, uuid3);
    checkAndRemoveClearedBucket(bucket8);
    // Era 5 still has bucket7 in it so its count remains non-zero.
    EXPECT_EQ(getClearedSetsCount(bucketStateRegistry), 1);
    auto& bucket9 = createBucket(info2, date);
    EXPECT_EQ(bucket9.lastChecked, 6);
    clear(*this, uuid2);
    checkAndRemoveClearedBucket(bucket9);
    // Era 6's count becomes 0. Since era 5 is the smallest era with non-zero count, no clear ops
    // are removed.
    EXPECT_EQ(getClearedSetsCount(bucketStateRegistry), 2);
    auto& bucket10 = createBucket(info3, date);
    EXPECT_EQ(bucket10.lastChecked, 7);
    clear(*this, uuid3);
    checkAndRemoveClearedBucket(bucket10);
    // Era 7's count becomes 0. Since era 5 is the smallest era with non-zero count, no clear ops
    // are removed.
    EXPECT_EQ(getClearedSetsCount(bucketStateRegistry), 3);
    clear(*this, uuid1);
    checkAndRemoveClearedBucket(bucket7);
    // Era 5's count becomes 0. No eras with non-zero counts remain, so all clear ops are removed.
    EXPECT_EQ(getClearedSetsCount(bucketStateRegistry), 0);
}

TEST_F(BucketStateRegistryTest, HasBeenClearedToleratesGapsInRegistry) {
    auto& bucket1 = createBucket(info1, date);
    EXPECT_EQ(bucket1.lastChecked, 0);
    clearById(uuid1, OID());
    EXPECT_EQ(getCurrentEra(bucketStateRegistry), 2);
    clear(*this, uuid1);
    EXPECT_EQ(getCurrentEra(bucketStateRegistry), 3);
    EXPECT_TRUE(hasBeenCleared(bucket1));

    auto& bucket2 = createBucket(info2, date);
    EXPECT_EQ(bucket2.lastChecked, 3);
    clearById(uuid1, OID());
    clearById(uuid1, OID());
    clearById(uuid1, OID());
    EXPECT_EQ(getCurrentEra(bucketStateRegistry), 9);
    EXPECT_TRUE(hasBeenCleared(bucket1));
    EXPECT_FALSE(hasBeenCleared(bucket2));
    clear(*this, uuid2);
    EXPECT_EQ(getCurrentEra(bucketStateRegistry), 10);
    EXPECT_TRUE(hasBeenCleared(bucket1));
    EXPECT_TRUE(hasBeenCleared(bucket2));
}

TEST_F(BucketStateRegistryTest, ArchivingBucketStopsTrackingState) {
    auto& bucket = createBucket(info1, date);
    auto bucketId = bucket.bucketId;

    internal::archiveBucket(
        *this, *stripes[info1.stripeNumber], WithLock::withoutLock(), bucket, stats(bucket));
    auto state = getBucketState(bucketStateRegistry, bucketId);
    EXPECT_EQ(state, boost::none);
}

TEST_F(BucketStateRegistryTest, AbortingBatchRemovesBucketState) {
    auto& bucket = createBucket(info1, date);
    auto bucketId = bucket.bucketId;

    auto stats = internal::getOrInitializeExecutionStats(*this, info1.key.collectionUUID);
    TrackingContexts trackingContexts;
    auto batch = std::make_shared<WriteBatch>(
        trackingContexts,
        bucketId,
        info1.key,
        0,
        stats,
        std::string_view{bucket.timeField.data(), bucket.timeField.size()});

    internal::abort(
        *this, *stripes[info1.stripeNumber], WithLock::withoutLock(), batch, Status::OK());
    ASSERT(getBucketState(bucketStateRegistry, bucketId) == boost::none);
}

TEST_F(BucketStateRegistryTest, DirectWriteStartInitializesBucketState) {
    auto bucketId = BucketId{uuid1, OID(), 0};
    directWriteStart(bucketStateRegistry, bucketId);
    EXPECT_TRUE(doesBucketHaveDirectWrite(bucketId));
}

TEST_F(BucketStateRegistryTest, DirectWriteFinishRemovesBucketState) {
    auto bucketId = BucketId{uuid1, OID(), 0};
    directWriteStart(bucketStateRegistry, bucketId);
    EXPECT_TRUE(doesBucketHaveDirectWrite(bucketId));

    directWriteFinish(bucketStateRegistry, bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucketId, boost::none));
}

TEST_F(BucketStateRegistryTest, TestDirectWriteStartCounter) {
    auto& bucket = createBucket(info1, date);
    auto bucketId = bucket.bucketId;

    // Under the hood, the BucketState will contain a counter on the number of ongoing DirectWrites.
    DirectWriteCounter dwCounter = 0;

    // If no direct write has been initiated, the direct write counter should be 0.
    auto state = getBucketState(bucketStateRegistry, bucketId);
    ASSERT_TRUE(state.has_value());
    EXPECT_TRUE(holds_alternative<BucketState>(*state));

    // Start a direct write and ensure the counter is incremented correctly.
    while (dwCounter < 4) {
        directWriteStart(bucketStateRegistry, bucketId);
        dwCounter++;
        EXPECT_TRUE(doesBucketHaveDirectWrite(bucketId));
    }

    while (dwCounter > 1) {
        directWriteFinish(bucketStateRegistry, bucketId);
        dwCounter--;
        EXPECT_TRUE(doesBucketHaveDirectWrite(bucketId));
    }

    // When the number of direct writes reaches 0, we should clear the bucket.
    directWriteFinish(bucketStateRegistry, bucketId);
    EXPECT_FALSE(doesBucketHaveDirectWrite(bucketId));
    EXPECT_TRUE(doesBucketStateMatch(bucketId, BucketState::kCleared));
}

TEST_F(BucketStateRegistryTest, ConflictingDirectWrites) {
    // While two direct writes (e.g. two racing updates) should correctly conflict at the storage
    // engine layer, we expect the directWriteStart/Finish pairs to work successfully.
    BucketId bucketId{uuid1, OID(), 0};
    auto state = getBucketState(bucketStateRegistry, bucketId);
    EXPECT_FALSE(state.has_value());

    // First direct write initializes state as untracked.
    directWriteStart(bucketStateRegistry, bucketId);
    EXPECT_TRUE(doesBucketHaveDirectWrite(bucketId));

    directWriteStart(bucketStateRegistry, bucketId);

    // First finish does not remove the state from the registry.
    directWriteFinish(bucketStateRegistry, bucketId);
    EXPECT_TRUE(doesBucketHaveDirectWrite(bucketId));

    // Second one removes it.
    directWriteFinish(bucketStateRegistry, bucketId);
    EXPECT_TRUE(doesBucketStateMatch(bucketId, boost::none));
}

TEST_F(BucketStateRegistryTest, LargeNumberOfDirectWritesInTransaction) {
    // If a single transaction contains many direct writes to the same bucket, we should handle
    // it gracefully.
    BucketId bucketId{uuid1, OID(), 0};
    auto state = getBucketState(bucketStateRegistry, bucketId);
    EXPECT_FALSE(state.has_value());

    int numDirectWrites = 100'000;

    for (int i = 0; i < numDirectWrites; ++i) {
        directWriteStart(bucketStateRegistry, bucketId);
        EXPECT_TRUE(doesBucketHaveDirectWrite(bucketId));
    }

    for (int i = 0; i < numDirectWrites; ++i) {
        EXPECT_TRUE(doesBucketHaveDirectWrite(bucketId));
        directWriteFinish(bucketStateRegistry, bucketId);
    }

    EXPECT_FALSE(doesBucketHaveDirectWrite(bucketId));
    EXPECT_TRUE(doesBucketStateMatch(bucketId, boost::none));
}

}  // namespace
}  // namespace mongo::timeseries::bucket_catalog
