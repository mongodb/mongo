// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/timeseries/storage/partitioned_bucket_id.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/oid.h"
#include "mongo/unittest/unittest.h"

#include <array>
#include <cstdint>
#include <limits>
#include <unordered_set>
#include <vector>

#include <absl/hash/hash.h>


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

TEST(PartitionedBucketIdTest, BSONRoundTrip) {
    const std::vector<PartitionedBucketId> testIds = {
        PartitionedBucketId(0, 0, 0, 0),
        PartitionedBucketId(0, 0, 0, 1),
        PartitionedBucketId(0x1234, 0x89ABCDEF, 0x56, 0x78),
        PartitionedBucketId(0x7FFF, 0xFFFFFFFF, 0xFF, 0xFF),  // maps to -1
        PartitionedBucketId(0x8000, 0, 0, 0),                 // maps to 0
        PartitionedBucketId(0x8000, 0, 0, 1),                 // maps to 1
        PartitionedBucketId(std::numeric_limits<uint16_t>::max(),
                            std::numeric_limits<uint32_t>::max(),
                            std::numeric_limits<uint8_t>::max(),
                            std::numeric_limits<uint8_t>::max()),
    };

    for (const auto& id : testIds) {
        BSONObjBuilder bob;
        id.appendToBuilder(&bob, "_id");
        const BSONObj docFromBuilder = bob.obj();
        const BSONObj docFromMacro = BSON("_id" << id);

        ASSERT_BSONOBJ_EQ(docFromBuilder, docFromMacro);

        const BSONElement elem = docFromBuilder["_id"];
        ASSERT_EQ(elem.type(), BSONType::numberLong);

        const auto parsed = PartitionedBucketId::parse(elem);
        ASSERT_OK(parsed);
        ASSERT_EQ(parsed.getValue(), id);
        ASSERT_EQ(parsed.getValue().getValue(), id.getValue());
    }
}

TEST(PartitionedBucketIdTest, BSONEncodingPreservesOrder) {
    const std::vector<PartitionedBucketId> orderedIds = {
        PartitionedBucketId(0, 0, 0, 0),
        PartitionedBucketId(0, 0, 0, 1),
        PartitionedBucketId(0, 0, 0, 0xFF),
        PartitionedBucketId(0, 0, 1, 0),
        PartitionedBucketId(0, 0, 0xFF, 0xFF),
        PartitionedBucketId(0, 1, 0, 0),
        PartitionedBucketId(0x1234, 0x89ABCDEF, 0x56, 0x78),
        PartitionedBucketId(0x7FFF, 0xFFFFFFFF, 0xFF, 0xFF),
        PartitionedBucketId(0x8000, 0, 0, 0),
        PartitionedBucketId(0x8000, 0, 0, 1),
        PartitionedBucketId(0xFFFF, 0xFFFFFFFF, 0xFF, 0xFE),
        PartitionedBucketId(0xFFFF, 0xFFFFFFFF, 0xFF, 0xFF),
    };

    std::vector<BSONObj> docs;
    docs.reserve(orderedIds.size());
    for (const auto& id : orderedIds) {
        docs.push_back(BSON("_id" << id));
    }

    for (size_t i = 0; i < orderedIds.size(); ++i) {
        for (size_t j = 0; j < orderedIds.size(); ++j) {
            const int elemCmp = docs[i]["_id"].woCompare(docs[j]["_id"]);
            const int docCmp = docs[i].woCompare(docs[j]);
            if (i < j) {
                ASSERT_LT(orderedIds[i], orderedIds[j]);
                ASSERT_LT(elemCmp, 0);
                ASSERT_LT(docCmp, 0);
            } else if (i == j) {
                ASSERT_EQ(orderedIds[i], orderedIds[j]);
                ASSERT_EQ(elemCmp, 0);
                ASSERT_EQ(docCmp, 0);
            } else {
                ASSERT_GT(orderedIds[i], orderedIds[j]);
                ASSERT_GT(elemCmp, 0);
                ASSERT_GT(docCmp, 0);
            }
        }
    }
}

TEST(PartitionedBucketIdTest, BSONParseRejectsInvalidTypes) {
    ASSERT_EQ(PartitionedBucketId::parse(BSONElement{}).getStatus().code(),
              ErrorCodes::TypeMismatch);

    const std::array<uint8_t, 8> rawBytes{};
    const std::vector<BSONObj> invalidDocs = {
        BSONObj{},
        BSON("_id" << 0),
        BSON("_id" << 1.5),
        BSON("_id" << OID::gen()),
        BSON("_id" << "not-a-bucket-id"),
        BSON("_id" << BSONBinData(rawBytes.data(), rawBytes.size(), BinDataType::BinDataGeneral)),
        BSON("_id" << BSONNULL),
        BSON("_id" << BSON("nested" << 1LL)),
    };

    for (const auto& doc : invalidDocs) {
        const auto status = PartitionedBucketId::parse(doc["_id"]).getStatus();
        ASSERT_EQ(status.code(), ErrorCodes::TypeMismatch);
    }
}

TEST(PartitionedBucketIdTest, EqualityComparesAllComponents) {
    const PartitionedBucketId id(1, 2, 3, 4);

    EXPECT_EQ(id, PartitionedBucketId(1, 2, 3, 4));
    EXPECT_NE(id, PartitionedBucketId(0, 2, 3, 4));
    EXPECT_NE(id, PartitionedBucketId(1, 0, 3, 4));
    EXPECT_NE(id, PartitionedBucketId(1, 2, 0, 4));
    EXPECT_NE(id, PartitionedBucketId(1, 2, 3, 0));
}

TEST(PartitionedBucketIdTest, HashingSupportsLookupAndDeduplication) {
    const PartitionedBucketId id(1, 2, 3, 4);
    EXPECT_EQ(absl::Hash<PartitionedBucketId>{}(id),
              absl::Hash<PartitionedBucketId>{}(PartitionedBucketId(1, 2, 3, 4)));

    const std::unordered_set<PartitionedBucketId, absl::Hash<PartitionedBucketId>> ids{
        id,
        PartitionedBucketId(1, 2, 3, 4),
        PartitionedBucketId(0, 2, 3, 4),
        PartitionedBucketId(1, 0, 3, 4),
        PartitionedBucketId(1, 2, 0, 4),
        PartitionedBucketId(1, 2, 3, 0)};

    EXPECT_EQ(ids.size(), 5u);
    EXPECT_TRUE(ids.contains(PartitionedBucketId(1, 2, 3, 4)));
    EXPECT_TRUE(ids.contains(PartitionedBucketId(0, 2, 3, 4)));
    EXPECT_TRUE(ids.contains(PartitionedBucketId(1, 0, 3, 4)));
    EXPECT_TRUE(ids.contains(PartitionedBucketId(1, 2, 0, 4)));
    EXPECT_TRUE(ids.contains(PartitionedBucketId(1, 2, 3, 0)));
    EXPECT_FALSE(ids.contains(PartitionedBucketId(0, 0, 0, 0)));
}

}  // namespace
}  // namespace mongo::timeseries::storage
