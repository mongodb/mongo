// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/replicated_fast_count/durable_size_metadata_gen.h"
#include "mongo/db/replicated_fast_count/replicated_fast_size_count.h"
#include "mongo/unittest/unittest.h"

#include <limits>

namespace mongo {
namespace {

TEST(CollectionHashTest, ToStringPrintsPositiveHashAsZeroPaddedHex) {
    EXPECT_EQ("0x000000000000002a", CollectionHash{42}.toString());
}

TEST(CollectionHashTest, ToStringPrintsHighBitHashAsUnsignedHex) {
    EXPECT_EQ("0xfffffffffffffffe", CollectionHash{0xffff'ffff'ffff'fffeULL}.toString());
}

TEST(CollectionHashIdlTest, DeserializesLongBitsAsUnsigned) {
    const auto m = SingleOpSizeMetadata::parse(BSON("h" << -1LL));
    ASSERT(m.getH());
    EXPECT_EQ(CollectionHash{0xffff'ffff'ffff'ffffULL}, *m.getH());
}

TEST(CollectionHashIdlTest, NullHashDeserializesAsAbsent) {
    BSONObjBuilder b;
    b.appendNull("h");
    const auto m = SingleOpSizeMetadata::parse(b.obj());
    EXPECT_FALSE(m.getH());
}

TEST(CollectionHashIdlTest, RejectsNonLongBsonTypes) {
    ASSERT_THROWS(SingleOpSizeMetadata::parse(BSON("h" << 1.5)), DBException);
    ASSERT_THROWS(SingleOpSizeMetadata::parse(BSON("h" << Decimal128("1.5"))), DBException);
    ASSERT_THROWS(SingleOpSizeMetadata::parse(BSON("h" << 5)), DBException);
    ASSERT_THROWS(
        SingleOpSizeMetadata::parse(BSON("h" << std::numeric_limits<double>::quiet_NaN())),
        DBException);
    ASSERT_THROWS(SingleOpSizeMetadata::parse(BSON("h" << "notanumber")), DBException);
}

TEST(CollectionReplicatedMetadataTest, HashIsAbsentByDefault) {
    EXPECT_FALSE(CollectionReplicatedMetadata{}.hash);
}

TEST(CollectionReplicatedMetadataTest, AddCombinesHashesWithXor) {
    const CollectionReplicatedMetadata lhs{.sizeCount = {.size = 10, .count = 1},
                                           .hash = CollectionHash{0b0110}};
    const CollectionReplicatedMetadata rhs{.sizeCount = {.size = 20, .count = 1},
                                           .hash = CollectionHash{0b1010}};

    const auto result = lhs + rhs;
    EXPECT_EQ(30, result.sizeCount.size);
    EXPECT_EQ(2, result.sizeCount.count);
    EXPECT_EQ(CollectionHash{0b1100}, result.hash);
}

TEST(CollectionReplicatedMetadataTest, SubtractCombinesHashesWithXor) {
    const CollectionReplicatedMetadata lhs{.sizeCount = {.size = 30, .count = 2},
                                           .hash = CollectionHash{0b0110}};
    const CollectionReplicatedMetadata rhs{.sizeCount = {.size = 20, .count = 1},
                                           .hash = CollectionHash{0b1010}};

    const auto result = lhs - rhs;
    EXPECT_EQ(10, result.sizeCount.size);
    EXPECT_EQ(1, result.sizeCount.count);
    EXPECT_EQ(CollectionHash{0b1100}, result.hash);
}

TEST(CollectionReplicatedMetadataTest, SubtractUndoesAdd) {
    const CollectionReplicatedMetadata accumulated{.sizeCount = {.size = 30, .count = 2},
                                                   .hash = CollectionHash{0x1234}};
    const CollectionReplicatedMetadata delta{.sizeCount = {.size = 20, .count = 1},
                                             .hash = CollectionHash{0x5678}};

    EXPECT_EQ(accumulated, (accumulated + delta) - delta);
}

// A document inserted and later deleted contributes its hash twice, which cancels out.
TEST(CollectionReplicatedMetadataTest, AddingTheSameHashTwiceCancels) {
    const CollectionReplicatedMetadata empty{.sizeCount = {.size = 0, .count = 0},
                                             .hash = CollectionHash{0}};
    const CollectionReplicatedMetadata insert{.sizeCount = {.size = 100, .count = 1},
                                              .hash = CollectionHash{0xabcd}};
    const CollectionReplicatedMetadata remove{.sizeCount = {.size = -100, .count = -1},
                                              .hash = CollectionHash{0xabcd}};

    EXPECT_EQ(empty, (empty + insert) + remove);
}

TEST(CollectionReplicatedMetadataTest, AbsentHashInvalidatesOnBothSides) {
    const CollectionReplicatedMetadata tracked{.sizeCount = {.size = 10, .count = 1},
                                               .hash = CollectionHash{42}};
    const CollectionReplicatedMetadata untracked{.sizeCount = {.size = 10, .count = 1},
                                                 .hash = boost::none};

    EXPECT_FALSE((tracked + untracked).hash);
    EXPECT_FALSE((untracked + tracked).hash);
    EXPECT_FALSE((tracked - untracked).hash);
    EXPECT_FALSE((untracked - tracked).hash);
    EXPECT_FALSE((untracked + untracked).hash);
}

// Absence is sticky: once the hash is invalidated, folding in tracked deltas cannot restore it.
TEST(CollectionReplicatedMetadataTest, AbsentHashIsNotResurrectedByLaterDeltas) {
    CollectionReplicatedMetadata accumulated{.sizeCount = {.size = 0, .count = 0},
                                             .hash = CollectionHash{0}};
    accumulated = accumulated +
        CollectionReplicatedMetadata{.sizeCount = {.size = 10, .count = 1}, .hash = boost::none};
    accumulated = accumulated +
        CollectionReplicatedMetadata{.sizeCount = {.size = 10, .count = 1},
                                     .hash = CollectionHash{42}};

    EXPECT_EQ(20, accumulated.sizeCount.size);
    EXPECT_EQ(2, accumulated.sizeCount.count);
    EXPECT_FALSE(accumulated.hash);
}

// Zero is a legitimate hash - the hash of an empty collection - and must not be conflated with an
// absent one.
TEST(CollectionReplicatedMetadataTest, ZeroHashIsDistinctFromAbsentHash) {
    const CollectionReplicatedMetadata zeroHash{.sizeCount = {.size = 0, .count = 0},
                                                .hash = CollectionHash{0}};
    const CollectionReplicatedMetadata noHash{.sizeCount = {.size = 0, .count = 0},
                                              .hash = boost::none};

    EXPECT_NE(zeroHash, noHash);
    EXPECT_TRUE((zeroHash + zeroHash).hash);
    EXPECT_EQ(CollectionHash{0}, (zeroHash + zeroHash).hash);
}

TEST(CollectionReplicatedMetadataTest, EqualityComparesHash) {
    EXPECT_EQ((CollectionReplicatedMetadata{.sizeCount = {.size = 10, .count = 1},
                                            .hash = CollectionHash{42}}),
              (CollectionReplicatedMetadata{.sizeCount = {.size = 10, .count = 1},
                                            .hash = CollectionHash{42}}));
    EXPECT_NE((CollectionReplicatedMetadata{.sizeCount = {.size = 10, .count = 1},
                                            .hash = CollectionHash{42}}),
              (CollectionReplicatedMetadata{.sizeCount = {.size = 10, .count = 1},
                                            .hash = CollectionHash{43}}));
    EXPECT_EQ((CollectionReplicatedMetadata{.sizeCount = {.size = 10, .count = 1}}),
              (CollectionReplicatedMetadata{.sizeCount = {.size = 10, .count = 1}}));
}

TEST(CollectionReplicatedMetadataTest, ToStringOmitsAbsentHash) {
    EXPECT_EQ("size: 10, count: 1",
              (CollectionReplicatedMetadata{.sizeCount = {.size = 10, .count = 1}}.toString()));
    EXPECT_EQ("size: 10, count: 1, hash: 0x000000000000002a",
              (CollectionReplicatedMetadata{.sizeCount = {.size = 10, .count = 1},
                                            .hash = CollectionHash{42}}
                   .toString()));
}

}  // namespace
}  // namespace mongo
