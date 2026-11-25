// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/timeseries/storage/partitioned_bucket_id.h"

#include "mongo/unittest/unittest.h"

#include <cstdint>
#include <limits>

namespace mongo::timeseries::storage {
namespace {

static_assert(sizeof(PartitionedBucketId) == sizeof(uint64_t));

TEST(PartitionedBucketIdTest, ZeroComponents) {
    const PartitionedBucketId id(0, 0, 0, 0);

    ASSERT_EQ(id.getValue(), 0ULL);
    ASSERT_EQ(id.getTimePartition(), 0u);
    ASSERT_EQ(id.getMetaIndex(), 0u);
    ASSERT_EQ(id.getTimeIndex(), 0u);
    ASSERT_EQ(id.getCounter(), 0u);
    ASSERT_EQ(id.toString(), "{timePartition: 0, metaIndex: 0, timeIndex: 0, counter: 0}");
}

TEST(PartitionedBucketIdTest, DistinctComponents) {
    const PartitionedBucketId id(0x1234, 0x89ABCDEF, 0x56, 0x78);

    ASSERT_EQ(id.getValue(), 0x123489ABCDEF5678ULL);
    ASSERT_EQ(id.getTimePartition(), 0x1234u);
    ASSERT_EQ(id.getMetaIndex(), 0x89ABCDEFu);
    ASSERT_EQ(id.getTimeIndex(), 0x56u);
    ASSERT_EQ(id.getCounter(), 0x78u);
    ASSERT_EQ(id.toString(),
              "{timePartition: 4660, metaIndex: 2309737967, timeIndex: 86, counter: 120}");
}

TEST(PartitionedBucketIdTest, MaximumComponents) {
    const PartitionedBucketId id(std::numeric_limits<uint16_t>::max(),
                                 std::numeric_limits<uint32_t>::max(),
                                 std::numeric_limits<uint8_t>::max(),
                                 std::numeric_limits<uint8_t>::max());

    ASSERT_EQ(id.getValue(), std::numeric_limits<uint64_t>::max());
    ASSERT_EQ(id.getTimePartition(), std::numeric_limits<uint16_t>::max());
    ASSERT_EQ(id.getMetaIndex(), std::numeric_limits<uint32_t>::max());
    ASSERT_EQ(id.getTimeIndex(), std::numeric_limits<uint8_t>::max());
    ASSERT_EQ(id.getCounter(), std::numeric_limits<uint8_t>::max());
    ASSERT_EQ(id.toString(),
              "{timePartition: 65535, metaIndex: 4294967295, timeIndex: 255, counter: 255}");
}

TEST(PartitionedBucketIdTest, ComponentFieldsDoNotOverlap) {
    const PartitionedBucketId partitionOnly(std::numeric_limits<uint16_t>::max(), 0, 0, 0);
    ASSERT_EQ(partitionOnly.getValue(), 0xFFFF000000000000ULL);
    ASSERT_EQ(partitionOnly.getMetaIndex(), 0u);
    ASSERT_EQ(partitionOnly.getTimeIndex(), 0u);
    ASSERT_EQ(partitionOnly.getCounter(), 0u);
    ASSERT_EQ(partitionOnly.toString(),
              "{timePartition: 65535, metaIndex: 0, timeIndex: 0, counter: 0}");

    const PartitionedBucketId metaOnly(0, std::numeric_limits<uint32_t>::max(), 0, 0);
    ASSERT_EQ(metaOnly.getValue(), 0x0000FFFFFFFF0000ULL);
    ASSERT_EQ(metaOnly.getTimePartition(), 0u);
    ASSERT_EQ(metaOnly.getTimeIndex(), 0u);
    ASSERT_EQ(metaOnly.getCounter(), 0u);
    ASSERT_EQ(metaOnly.toString(),
              "{timePartition: 0, metaIndex: 4294967295, timeIndex: 0, counter: 0}");

    const PartitionedBucketId timeOnly(0, 0, std::numeric_limits<uint8_t>::max(), 0);
    ASSERT_EQ(timeOnly.getValue(), 0x000000000000FF00ULL);
    ASSERT_EQ(timeOnly.getTimePartition(), 0u);
    ASSERT_EQ(timeOnly.getMetaIndex(), 0u);
    ASSERT_EQ(timeOnly.getCounter(), 0u);
    ASSERT_EQ(timeOnly.toString(), "{timePartition: 0, metaIndex: 0, timeIndex: 255, counter: 0}");

    const PartitionedBucketId counterOnly(0, 0, 0, std::numeric_limits<uint8_t>::max());
    ASSERT_EQ(counterOnly.getValue(), 0x00000000000000FFULL);
    ASSERT_EQ(counterOnly.getTimePartition(), 0u);
    ASSERT_EQ(counterOnly.getMetaIndex(), 0u);
    ASSERT_EQ(counterOnly.getTimeIndex(), 0u);
    ASSERT_EQ(counterOnly.toString(),
              "{timePartition: 0, metaIndex: 0, timeIndex: 0, counter: 255}");
}

TEST(PartitionedBucketIdTest, PackedValuePreservesComponentOrder) {
    ASSERT_LT(PartitionedBucketId(0, 0, 0, 0).getValue(),
              PartitionedBucketId(0, 0, 0, 1).getValue());
    ASSERT_LT(PartitionedBucketId(0, 0, 0, 0xFF).getValue(),
              PartitionedBucketId(0, 0, 1, 0).getValue());
    ASSERT_LT(PartitionedBucketId(0, 0, 0xFF, 0xFF).getValue(),
              PartitionedBucketId(0, 1, 0, 0).getValue());
    ASSERT_LT(PartitionedBucketId(0x7FFF, 0xFFFFFFFF, 0xFF, 0xFF).getValue(),
              PartitionedBucketId(0x8000, 0, 0, 0).getValue());
}

}  // namespace
}  // namespace mongo::timeseries::storage
