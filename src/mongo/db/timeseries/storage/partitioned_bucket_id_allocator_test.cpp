// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/timeseries/storage/partitioned_bucket_id_allocator.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/uuid.h"

#include <cstdint>

namespace mongo::timeseries::storage {
namespace {

TEST(PartitionedBucketIdAllocatorTest, FirstMetadataIndexIsZero) {
    PartitionedBucketIdAllocator allocator;
    EXPECT_EQ(allocator.getMetadataIndex(UUID::gen(), 0, BSON("a" << 1)), 0u);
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

}  // namespace
}  // namespace mongo::timeseries::storage
