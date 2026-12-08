// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/timeseries/storage/partitioned_bucket_id_allocator.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/timeseries/storage/partitioned_bucket_id.h"
#include "mongo/stdx/unordered_set.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"

#include <cstdint>

namespace mongo::timeseries::storage {
namespace {

TEST(PartitionedBucketIdAllocatorTest, FirstMetadataIndexIsZero) {
    PartitionedBucketIdAllocator allocator;
    EXPECT_EQ(allocator.getMetadataIndex(UUID::gen(), 0, BSON("a" << 1)), 0u);
}

constexpr int64_t kMillisPerHour = 60 * 60 * 1000;
constexpr int64_t kMillisPerWeek = 168 * kMillisPerHour;

// A timestamp in the given time partition (week) and time index (hour of that week).
Date_t timestampAt(int64_t timePartition, int64_t timeIndex) {
    return Date_t::fromMillisSinceEpoch(timePartition * kMillisPerWeek +
                                        timeIndex * kMillisPerHour + 1234);
}

TEST(PartitionedBucketIdAllocatorTest, SameMetadataReturnsSameIndex) {
    PartitionedBucketIdAllocator allocator;
    const auto uuid = UUID::gen();
    const auto first = allocator.getMetadataIndex(uuid, 7, BSON("a" << 1));
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 7, BSON("a" << 1)), first);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 7, BSON("a" << 1)), first);
}

TEST(PartitionedBucketIdAllocatorTest, DistinctMetadataGetsSequentialIndexes) {
    PartitionedBucketIdAllocator allocator;
    const auto uuid = UUID::gen();
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSON("a" << 1)), 0u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSON("a" << 2)), 1u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSON("b" << 1)), 2u);

    // Earlier values keep their original index after later allocations.
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSON("a" << 1)), 0u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSON("a" << 2)), 1u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSON("b" << 1)), 2u);
}

TEST(PartitionedBucketIdAllocatorTest, IndexesAreIndependentPerTimePartition) {
    PartitionedBucketIdAllocator allocator;
    const auto uuid = UUID::gen();
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 1, BSON("a" << 1)), 0u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 1, BSON("a" << 2)), 1u);

    // A different partition starts its own index space, so the same metadata can map to a
    // different index and a new value starts at zero again.
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 2, BSON("a" << 2)), 0u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 2, BSON("a" << 1)), 1u);
}

TEST(PartitionedBucketIdAllocatorTest, IndexesAreIndependentPerCollection) {
    PartitionedBucketIdAllocator allocator;
    const auto uuid1 = UUID::gen();
    const auto uuid2 = UUID::gen();
    EXPECT_EQ(allocator.getMetadataIndex(uuid1, 0, BSON("a" << 1)), 0u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid1, 0, BSON("a" << 2)), 1u);

    EXPECT_EQ(allocator.getMetadataIndex(uuid2, 0, BSON("a" << 2)), 0u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid2, 0, BSON("a" << 1)), 1u);
}

TEST(PartitionedBucketIdAllocatorTest, EmptyMetadataIsAValidKey) {
    PartitionedBucketIdAllocator allocator;
    const auto uuid = UUID::gen();
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSONObj()), 0u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSON("a" << 1)), 1u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSONObj()), 0u);
}

TEST(PartitionedBucketIdAllocatorTest, DifferentBsonTypesGetDistinctIndexes) {
    PartitionedBucketIdAllocator allocator;
    const auto uuid = UUID::gen();

    // Numerically equal values of different BSON types are different series, matching how
    // BucketMetadata compares metadata. Sharing an index would make the stored metadata come back
    // with the wrong type for one of them.
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSON("a" << 1)), 0u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSON("a" << 1LL)), 1u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSON("a" << 1.0)), 2u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSON("a" << "1")), 3u);

    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSON("a" << 1)), 0u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSON("a" << 1LL)), 1u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSON("a" << 1.0)), 2u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSON("a" << "1")), 3u);
}

TEST(PartitionedBucketIdAllocatorTest, NestedMetadataIsKeyedByWholeObject) {
    PartitionedBucketIdAllocator allocator;
    const auto uuid = UUID::gen();

    const auto device = [](int cpu, int id) {
        return BSON("device" << BSON("cpu" << cpu << "id" << id));
    };
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, device(1, 1)), 0u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, device(1, 2)), 1u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, device(2, 1)), 2u);

    // A different value in a nested field is a different series.
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, device(3, 3)), 3u);

    // An equal nested object returns the original index.
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, device(1, 1)), 0u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, device(1, 2)), 1u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, device(2, 1)), 2u);
}

TEST(PartitionedBucketIdAllocatorTest, MissingNullAndEmptyObjectAreDistinct) {
    PartitionedBucketIdAllocator allocator;
    const auto uuid = UUID::gen();

    // 'device' omitted, 'device: null' and 'device: {}' must never share an index.
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSONObj()), 0u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSON("device" << BSONNULL)), 1u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSON("device" << BSONObj())), 2u);

    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSONObj()), 0u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSON("device" << BSONNULL)), 1u);
    EXPECT_EQ(allocator.getMetadataIndex(uuid, 0, BSON("device" << BSONObj())), 2u);
}

TEST(PartitionedBucketIdAllocatorTest, BucketCounterStartsAtZero) {
    PartitionedBucketIdAllocator allocator;
    EXPECT_EQ(allocator.getBucketCounter(UUID::gen(), 1, 2, 3), 0u);
}

TEST(PartitionedBucketIdAllocatorTest, GetBucketCounterDoesNotAdvance) {
    PartitionedBucketIdAllocator allocator;
    const auto uuid = UUID::gen();
    EXPECT_EQ(allocator.getBucketCounter(uuid, 1, 2, 3), 0u);
    EXPECT_EQ(allocator.getBucketCounter(uuid, 1, 2, 3), 0u);
}

TEST(PartitionedBucketIdAllocatorTest, NoteBucketUsedAdvancesCounter) {
    PartitionedBucketIdAllocator allocator;
    const auto uuid = UUID::gen();
    const auto meta = allocator.getMetadataIndex(uuid, 1, BSON("a" << 1));
    allocator.noteBucketUsed(uuid, PartitionedBucketId(1, meta, 3, 0));
    EXPECT_EQ(allocator.getBucketCounter(uuid, 1, meta, 3), 1u);
    allocator.noteBucketUsed(uuid, PartitionedBucketId(1, meta, 3, 1));
    EXPECT_EQ(allocator.getBucketCounter(uuid, 1, meta, 3), 2u);
}

TEST(PartitionedBucketIdAllocatorTest, NoteBucketUsedSkipsAheadAndNeverMovesBack) {
    PartitionedBucketIdAllocator allocator;
    const auto uuid = UUID::gen();
    const auto meta = allocator.getMetadataIndex(uuid, 1, BSON("a" << 1));
    allocator.noteBucketUsed(uuid, PartitionedBucketId(1, meta, 3, 5));
    EXPECT_EQ(allocator.getBucketCounter(uuid, 1, meta, 3), 6u);

    // Noting a lower or equal counter must not move the next counter backwards.
    allocator.noteBucketUsed(uuid, PartitionedBucketId(1, meta, 3, 2));
    EXPECT_EQ(allocator.getBucketCounter(uuid, 1, meta, 3), 6u);
    allocator.noteBucketUsed(uuid, PartitionedBucketId(1, meta, 3, 5));
    EXPECT_EQ(allocator.getBucketCounter(uuid, 1, meta, 3), 6u);
}

TEST(PartitionedBucketIdAllocatorTest, BucketCountersAreIndependentPerSeriesAndWindow) {
    PartitionedBucketIdAllocator allocator;
    const auto uuid = UUID::gen();
    const auto meta1 = allocator.getMetadataIndex(uuid, 1, BSON("a" << 1));
    const auto meta2 = allocator.getMetadataIndex(uuid, 1, BSON("a" << 2));
    allocator.noteBucketUsed(uuid, PartitionedBucketId(1, meta1, 3, 0));

    // A different partition, metadata index, or time index has its own counter.
    EXPECT_EQ(allocator.getBucketCounter(uuid, 9, meta1, 3), 0u);
    EXPECT_EQ(allocator.getBucketCounter(uuid, 1, meta2, 3), 0u);
    EXPECT_EQ(allocator.getBucketCounter(uuid, 1, meta1, 9), 0u);
    EXPECT_EQ(allocator.getBucketCounter(uuid, 1, meta1, 3), 1u);
}

TEST(PartitionedBucketIdAllocatorTest, BucketCountersAreIndependentPerCollection) {
    PartitionedBucketIdAllocator allocator;
    const auto uuid1 = UUID::gen();
    const auto uuid2 = UUID::gen();
    const auto meta = allocator.getMetadataIndex(uuid1, 1, BSON("a" << 1));
    allocator.noteBucketUsed(uuid1, PartitionedBucketId(1, meta, 3, 0));
    EXPECT_EQ(allocator.getBucketCounter(uuid1, 1, meta, 3), 1u);
    EXPECT_EQ(allocator.getBucketCounter(uuid2, 1, meta, 3), 0u);
}

TEST(PartitionedBucketIdAllocatorTest, BucketCounterExhaustionThrows) {
    PartitionedBucketIdAllocator allocator;
    const auto uuid = UUID::gen();
    const auto meta = allocator.getMetadataIndex(uuid, 1, BSON("a" << 1));

    // Counter 254 is used, so 255 is still available.
    allocator.noteBucketUsed(uuid, PartitionedBucketId(1, meta, 3, 254));
    EXPECT_EQ(allocator.getBucketCounter(uuid, 1, meta, 3), 255u);

    // Once the last counter is used there is no next value that fits in the ID, and wrapping to
    // zero would reuse an existing bucket ID.
    allocator.noteBucketUsed(uuid, PartitionedBucketId(1, meta, 3, 255));
    ASSERT_THROWS_WHAT(allocator.getBucketCounter(uuid, 1, meta, 3),
                       DBException,
                       "Exhausted the bucket counters for a series and time window");

    // Other series and windows are unaffected.
    EXPECT_EQ(allocator.getBucketCounter(uuid, 1, meta, 4), 0u);
}

TEST(PartitionedBucketIdAllocatorTest, NoteBucketUsedRequiresAnAllocatedMetadataIndex) {
    PartitionedBucketIdAllocator allocator;
    const auto uuid = UUID::gen();

    // Unknown collection.
    ASSERT_TASSERT_CODE(allocator.noteBucketUsed(uuid, PartitionedBucketId(1, 0, 3, 0)), 14050501);

    // Known collection, but the partition has no metadata indexes.
    const auto meta = allocator.getMetadataIndex(uuid, 1, BSON("a" << 1));
    ASSERT_TASSERT_CODE(allocator.noteBucketUsed(uuid, PartitionedBucketId(2, meta, 3, 0)),
                        14050501);

    // Known partition, but the index was never handed out.
    ASSERT_TASSERT_CODE(allocator.noteBucketUsed(uuid, PartitionedBucketId(1, meta + 1, 3, 0)),
                        14050501);

    // The failed calls did not record anything.
    EXPECT_EQ(allocator.getBucketCounter(uuid, 1, meta + 1, 3), 0u);
    EXPECT_EQ(allocator.getBucketCounter(uuid, 2, meta, 3), 0u);

    // An allocated index is accepted.
    allocator.noteBucketUsed(uuid, PartitionedBucketId(1, meta, 3, 0));
    EXPECT_EQ(allocator.getBucketCounter(uuid, 1, meta, 3), 1u);
}

TEST(PartitionedBucketIdAllocatorTest, AllocateBucketIdDerivesComponents) {
    PartitionedBucketIdAllocator allocator;
    const auto uuid = UUID::gen();

    const auto id = allocator.allocateBucketId(uuid, timestampAt(3, 5), BSON("a" << 1));
    EXPECT_EQ(id.getTimePartition(), 3u);
    EXPECT_EQ(id.getMetaIndex(), 0u);
    EXPECT_EQ(id.getTimeIndex(), 5u);
    EXPECT_EQ(id.getCounter(), 0u);
}

TEST(PartitionedBucketIdAllocatorTest, AllocateBucketIdAdvancesOnlyWhenBucketIsNoted) {
    PartitionedBucketIdAllocator allocator;
    const auto uuid = UUID::gen();
    const auto timestamp = timestampAt(3, 5);

    // The ID is only a candidate until it is noted as used.
    const auto first = allocator.allocateBucketId(uuid, timestamp, BSON("a" << 1));
    EXPECT_EQ(allocator.allocateBucketId(uuid, timestamp, BSON("a" << 1)).getValue(),
              first.getValue());

    allocator.noteBucketUsed(uuid, first);
    const auto second = allocator.allocateBucketId(uuid, timestamp, BSON("a" << 1));
    EXPECT_EQ(second.getCounter(), 1u);
    EXPECT_EQ(second.getTimePartition(), first.getTimePartition());
    EXPECT_EQ(second.getMetaIndex(), first.getMetaIndex());
    EXPECT_EQ(second.getTimeIndex(), first.getTimeIndex());
}

TEST(PartitionedBucketIdAllocatorTest, AllocateBucketIdDiffersBySeriesWindowAndPartition) {
    PartitionedBucketIdAllocator allocator;
    const auto uuid = UUID::gen();

    const auto base = allocator.allocateBucketId(uuid, timestampAt(3, 5), BSON("a" << 1));
    allocator.noteBucketUsed(uuid, base);

    // Different metadata is a different series with its own counter.
    const auto otherSeries = allocator.allocateBucketId(uuid, timestampAt(3, 5), BSON("a" << 2));
    EXPECT_EQ(otherSeries.getMetaIndex(), 1u);
    EXPECT_EQ(otherSeries.getCounter(), 0u);

    // A different hour is a different window for the same series.
    const auto otherWindow = allocator.allocateBucketId(uuid, timestampAt(3, 6), BSON("a" << 1));
    EXPECT_EQ(otherWindow.getMetaIndex(), base.getMetaIndex());
    EXPECT_EQ(otherWindow.getTimeIndex(), 6u);
    EXPECT_EQ(otherWindow.getCounter(), 0u);

    // A different week is a different partition, which has its own metadata indexes.
    const auto otherPartition = allocator.allocateBucketId(uuid, timestampAt(4, 5), BSON("a" << 2));
    EXPECT_EQ(otherPartition.getTimePartition(), 4u);
    EXPECT_EQ(otherPartition.getMetaIndex(), 0u);
    EXPECT_EQ(otherPartition.getCounter(), 0u);
}

TEST(PartitionedBucketIdAllocatorTest, AllocateBucketIdWithEmptyMetadata) {
    PartitionedBucketIdAllocator allocator;
    const auto uuid = UUID::gen();
    const auto timestamp = timestampAt(3, 5);

    // A collection without a metaField has no metadata to key on, so every measurement is the same
    // series.
    const auto first = allocator.allocateBucketId(uuid, timestamp, BSONObj());
    EXPECT_EQ(first.getMetaIndex(), 0u);
    EXPECT_EQ(first.getCounter(), 0u);

    allocator.noteBucketUsed(uuid, first);
    const auto second = allocator.allocateBucketId(uuid, timestamp, BSONObj());
    EXPECT_EQ(second.getMetaIndex(), 0u);
    EXPECT_EQ(second.getCounter(), 1u);
}

TEST(PartitionedBucketIdAllocatorTest, AllocateAndNoteEveryCounterGivesUniqueIds) {
    PartitionedBucketIdAllocator allocator;
    const auto uuid = UUID::gen();
    const auto timestamp = timestampAt(3, 5);

    stdx::unordered_set<uint64_t> seen;
    for (uint32_t counter = 0; counter <= 255; ++counter) {
        const auto id = allocator.allocateBucketId(uuid, timestamp, BSON("a" << 1));
        EXPECT_EQ(id.getCounter(), counter);
        EXPECT_TRUE(seen.insert(id.getValue()).second) << "duplicate bucket id at " << counter;
        allocator.noteBucketUsed(uuid, id);
    }
    EXPECT_EQ(seen.size(), 256u);

    // Every counter for the series and window is used, and wrapping would reuse an ID.
    ASSERT_THROWS_WHAT(allocator.allocateBucketId(uuid, timestamp, BSON("a" << 1)),
                       DBException,
                       "Exhausted the bucket counters for a series and time window");
}

TEST(PartitionedBucketIdAllocatorTest, AllocateBucketIdRoundTripsLargestTimeComponents) {
    PartitionedBucketIdAllocator allocator;
    const auto uuid = UUID::gen();

    // The last week and the last hour of the week are the widest values the ID can hold for the
    // time partition and time index.
    const auto timestamp = timestampAt(65535, 167);
    const auto metadata = BSON("a" << 1);
    allocator.noteBucketUsed(
        uuid, allocator.allocateBucketId(uuid, timestamp, metadata));  // counter 0 used.
    allocator.noteBucketUsed(uuid, PartitionedBucketId(65535, 0, 167, 199));

    const auto id = allocator.allocateBucketId(uuid, timestamp, metadata);
    EXPECT_EQ(id.getTimePartition(), 65535u);
    EXPECT_EQ(id.getMetaIndex(), 0u);
    EXPECT_EQ(id.getTimeIndex(), 167u);
    EXPECT_EQ(id.getCounter(), 200u);

    // The neighbouring hour and week do not collide with it.
    EXPECT_NE(allocator.allocateBucketId(uuid, timestampAt(65535, 166), metadata).getValue(),
              id.getValue());
    EXPECT_NE(allocator.allocateBucketId(uuid, timestampAt(65534, 167), metadata).getValue(),
              id.getValue());
}

}  // namespace
}  // namespace mongo::timeseries::storage
