// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

/** Unit tests for RecordId. */

#include "mongo/db/record_id.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/oid.h"
#include "mongo/db/record_id_helpers.h"
#include "mongo/db/storage/key_format.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/debug_util.h"

namespace mongo {
namespace {

TEST(RecordId, HashEqual) {
    RecordId locA(1, 2);
    RecordId locB;
    locB = locA;
    EXPECT_EQ(locA, locB);
    RecordId::Hasher hasher;
    EXPECT_EQ(hasher(locA), hasher(locB));
}

TEST(RecordId, HashEqualOid) {
    RecordId locA(record_id_helpers::keyForOID(OID::gen()));
    RecordId locB;
    locB = locA;
    EXPECT_EQ(locA, locB);
    RecordId::Hasher hasher;
    EXPECT_EQ(hasher(locA), hasher(locB));
}

TEST(RecordId, HashNotEqual) {
    RecordId original(1, 2);
    RecordId diffFile(10, 2);
    RecordId diffOfs(1, 20);
    RecordId diffBoth(10, 20);
    RecordId reversed(2, 1);
    EXPECT_NE(original, diffFile);
    EXPECT_NE(original, diffOfs);
    EXPECT_NE(original, diffBoth);
    EXPECT_NE(original, reversed);

    // Unequal DiskLocs need not produce unequal hashes.  But unequal hashes are likely, and
    // assumed here for sanity checking of the custom hash implementation.
    RecordId::Hasher hasher;
    EXPECT_NE(hasher(original), hasher(diffFile));
    EXPECT_NE(hasher(original), hasher(diffOfs));
    EXPECT_NE(hasher(original), hasher(diffBoth));
    EXPECT_NE(hasher(original), hasher(reversed));
}

TEST(RecordId, HashNotEqualOid) {
    RecordId loc1(record_id_helpers::keyForOID(OID::gen()));
    RecordId loc2(record_id_helpers::keyForOID(OID::gen()));
    RecordId loc3(record_id_helpers::keyForOID(OID::gen()));
    EXPECT_NE(loc1, loc2);
    EXPECT_NE(loc1, loc3);
    EXPECT_NE(loc2, loc3);

    // Unequal DiskLocs need not produce unequal hashes.  But unequal hashes are likely, and
    // assumed here for sanity checking of the custom hash implementation.
    RecordId::Hasher hasher;
    EXPECT_NE(hasher(loc1), hasher(loc2));
    EXPECT_NE(hasher(loc1), hasher(loc3));
    EXPECT_NE(hasher(loc2), hasher(loc3));
}

TEST(RecordId, KeyStringTest) {
    RecordId ridNull;
    ASSERT(ridNull.isNull());
    ASSERT(!ridNull.isValid());

    RecordId null2;
    ASSERT(null2 == ridNull);

    OID oid1 = OID::gen();
    RecordId rid1(record_id_helpers::keyForOID(oid1));
    ASSERT(rid1.isValid());
    auto obj = record_id_helpers::toBSONAs(rid1, "");
    EXPECT_EQ(oid1, obj.firstElement().OID());
    EXPECT_GT(rid1, ridNull);
    EXPECT_LT(ridNull, rid1);
}

TEST(RecordId, NullTest) {
    // The int64 format should be considered null if its value is 0. Likewise, the value should be
    // interpreted as int64_t(0) if it is null.
    RecordId rid0(0);
    ASSERT(rid0.isNull());

    RecordId nullRid;
    ASSERT(nullRid.isNull());
    EXPECT_EQ(0, nullRid.getLong());
    EXPECT_NE(rid0, nullRid);
}

TEST(RecordId, RidTestCompare) {
    RecordId ridNull;
    RecordId rid1(1);

    EXPECT_GT(rid1, ridNull);
    EXPECT_LT(ridNull, rid1);
    EXPECT_NE(ridNull, rid1);

    RecordId rid0(0);
    EXPECT_GT(rid0, ridNull);
    EXPECT_LT(ridNull, rid0);
    EXPECT_NE(ridNull, rid0);
}

TEST(RecordId, OidTestCompare) {
    RecordId ridNull;
    RecordId rid0 = record_id_helpers::keyForOID(OID::createFromString("000000000000000000000000"));
    EXPECT_GT(rid0, ridNull);

    RecordId rid1 = record_id_helpers::keyForOID(OID::createFromString("000000000000000000000001"));
    EXPECT_GT(rid1, rid0);
    RecordId oidMin = record_id_helpers::keyForOID(OID());
    EXPECT_EQ(oidMin, rid0);
    EXPECT_GT(oidMin, ridNull);

    RecordId rid2 = record_id_helpers::keyForOID(OID::createFromString("000000000000000000000002"));
    EXPECT_GT(rid2, rid1);
    RecordId rid3 = record_id_helpers::keyForOID(OID::createFromString("ffffffffffffffffffffffff"));
    EXPECT_GT(rid3, rid2);
    EXPECT_GT(rid3, rid0);

    RecordId oidMax = record_id_helpers::keyForOID(OID::max());
    EXPECT_EQ(oidMax, rid3);
    EXPECT_GT(oidMax, rid0);
}

TEST(RecordId, ReservationsLong) {
    // It's important that reserved IDs like this never change.
    RecordId ridReserved(RecordId::kMaxRepr - (1024 * 1024));
    EXPECT_EQ(ridReserved,
              record_id_helpers::reservedIdFor(
                  record_id_helpers::ReservationId::kWildcardMultikeyMetadataId, KeyFormat::Long));
    ASSERT(record_id_helpers::isReserved(ridReserved));
    ASSERT(ridReserved.isValid());

    // Create a new RecordId in the reserved range and ensure it is considered reserved and unique.
    RecordId inReservedRange(RecordId::kMaxRepr - 1);
    ASSERT(record_id_helpers::isReserved(inReservedRange));
    ASSERT(inReservedRange.isValid());
    EXPECT_NE(inReservedRange,
              record_id_helpers::reservedIdFor(
                  record_id_helpers::ReservationId::kWildcardMultikeyMetadataId, KeyFormat::Long));
}

TEST(RecordId, ReservationsStr) {
    // It's important that reserved IDs like this never change.
    const char buf[] = {static_cast<char>(0xFF), 0};
    RecordId ridReserved(buf);
    EXPECT_EQ(
        ridReserved,
        record_id_helpers::reservedIdFor(
            record_id_helpers::ReservationId::kWildcardMultikeyMetadataId, KeyFormat::String));
    ASSERT(record_id_helpers::isReserved(ridReserved));
    ASSERT(ridReserved.isValid());

    // Create a new RecordId in the reserved range and ensure it is considered reserved and unique.
    const char buf2[] = {static_cast<char>(0xFF), static_cast<char>(0xFF)};
    RecordId inReservedRange(buf2);
    ASSERT(record_id_helpers::isReserved(inReservedRange));
    ASSERT(inReservedRange.isValid());
    EXPECT_NE(
        inReservedRange,
        record_id_helpers::reservedIdFor(
            record_id_helpers::ReservationId::kWildcardMultikeyMetadataId, KeyFormat::String));
}

TEST(RecordId, RoundTripSerialize) {
    {
        RecordId id(1);
        BSONObjBuilder builder;
        id.serializeToken("rid", &builder);
        BSONObj obj = builder.done();
        EXPECT_EQ(id, RecordId::deserializeToken(obj["rid"]));
    }

    {
        RecordId id(4611686018427387904);
        BSONObjBuilder builder;
        id.serializeToken("rid", &builder);
        BSONObj obj = builder.done();
        EXPECT_EQ(id, RecordId::deserializeToken(obj["rid"]));
    }

    {
        RecordId id;
        BSONObjBuilder builder;
        id.serializeToken("rid", &builder);
        BSONObj obj = builder.done();
        EXPECT_EQ(id, RecordId::deserializeToken(obj["rid"]));
    }

    {
        RecordId id(record_id_helpers::keyForOID(OID::gen()));
        BSONObjBuilder builder;
        id.serializeToken("rid", &builder);
        BSONObj obj = builder.done();
        EXPECT_EQ(id, RecordId::deserializeToken(obj["rid"]));
    }

    {
        char buf[1024] = {'x'};
        RecordId id(buf);
        BSONObjBuilder builder;
        id.serializeToken("rid", &builder);
        BSONObj obj = builder.done();
        EXPECT_EQ(id, RecordId::deserializeToken(obj["rid"]));
    }

    {
        BSONObjBuilder builder;
        builder.append("rid", OID::gen());
        BSONObj obj = builder.done();
        ASSERT_THROWS_CODE(
            RecordId::deserializeToken(obj["rid"]), DBException, ErrorCodes::BadValue);
    }
}

TEST(RecordId, RoundTripSerializeBinary) {
    {
        RecordId id(1);
        BufBuilder builder;
        id.serializeToken(builder);
        BufReader reader(builder.buf(), builder.len());
        EXPECT_EQ(id, RecordId::deserializeToken(reader));
    }

    {
        RecordId id(4611686018427387904);
        BufBuilder builder;
        id.serializeToken(builder);
        BufReader reader(builder.buf(), builder.len());
        EXPECT_EQ(id, RecordId::deserializeToken(reader));
    }

    {
        RecordId id;
        BufBuilder builder;
        id.serializeToken(builder);
        BufReader reader(builder.buf(), builder.len());
        EXPECT_EQ(id, RecordId::deserializeToken(reader));
    }

    {
        RecordId id(record_id_helpers::keyForOID(OID::gen()));
        BufBuilder builder;
        id.serializeToken(builder);
        BufReader reader(builder.buf(), builder.len());
        EXPECT_EQ(id, RecordId::deserializeToken(reader));
    }

    {
        char buf[1024] = {'x'};
        RecordId id(buf);
        BufBuilder builder;
        id.serializeToken(builder);
        BufReader reader(builder.buf(), builder.len());
        EXPECT_EQ(id, RecordId::deserializeToken(reader));
    }
}
TEST(RecordId, RecordIdBigStr) {
    const char rawBuf[1024] = {'x'};
    std::span buf(rawBuf);

    // This string should be just enough to qualify for the small string optimization.
    RecordId smallId(buf.first(RecordId::kSmallStrMaxSize));
    EXPECT_TRUE(smallId.isInlineAllocated_forTest());
    EXPECT_EQ(smallId.getStr().size(), RecordId::kSmallStrMaxSize);
    EXPECT_EQ(sizeof(RecordId), smallId.memUsage());

    // At a certain size RecordId strings should expand beyond the size of the struct and start
    // using a heap buffer.
    RecordId bigId(buf.first(RecordId::kSmallStrMaxSize + 1));
    EXPECT_FALSE(bigId.isInlineAllocated_forTest());
    EXPECT_EQ(bigId.getStr().size(), RecordId::kSmallStrMaxSize + 1);
    EXPECT_EQ(sizeof(RecordId) + bigId.getStr().size(), bigId.memUsage());
    EXPECT_GT(bigId, smallId);
    EXPECT_LT(smallId, bigId);

    // Once copied, this RecordId should be sharing its contents.
    RecordId bigCopy = bigId;
    EXPECT_FALSE(bigId.isInlineAllocated_forTest());
    EXPECT_FALSE(bigCopy.isInlineAllocated_forTest());
    EXPECT_EQ(bigId.getStr().data(), bigCopy.getStr().data());
    EXPECT_EQ(bigId.getStr().size(), bigCopy.getStr().size());
    EXPECT_EQ(sizeof(RecordId) + bigId.getStr().size(), bigCopy.memUsage());

    EXPECT_EQ(bigCopy, bigId);
    EXPECT_EQ(bigCopy.toString(), bigId.toString());
    EXPECT_EQ(bigCopy.isValid(), bigId.isValid());
    EXPECT_EQ(bigCopy.isStr(), bigId.isStr());

    // Ensure there is a limit and it is enforced.
    std::string huge(RecordId::kBigStrMaxSize + 1, 'x');
    ASSERT_THROWS_CODE(RecordId(huge), AssertionException, 5894900);
}

TEST(RecordId, CopyAssignOverHeapStr) {
    const char rawBuf[1024] = {'x'};
    std::span buf(rawBuf);

    RecordId bigSrc(buf.first(RecordId::kSmallStrMaxSize + 10));
    RecordId bigDst(buf.first(RecordId::kSmallStrMaxSize + 20));

    ASSERT_FALSE(bigDst.isInlineAllocated_forTest());
    const char* dstOldBuffer = bigDst.getStr().data();

    // Assigning a heap-backed value over a heap-backed value must release the destination's old
    // buffer and adopt a reference to the source's.
    bigDst = bigSrc;
    EXPECT_FALSE(bigDst.isInlineAllocated_forTest());
    EXPECT_EQ(bigSrc, bigDst);
    EXPECT_EQ(bigSrc.getStr().data(), bigDst.getStr().data());
    EXPECT_EQ(bigSrc.getStr().size(), bigDst.getStr().size());
    EXPECT_NE(dstOldBuffer, bigDst.getStr().data());
    EXPECT_EQ(bigDst.toString(), bigSrc.toString());
}

TEST(RecordId, MoveAssignOverHeapStr) {
    const char rawBuf[1024] = {'x'};
    std::span buf(rawBuf);

    RecordId bigSrc(buf.first(RecordId::kSmallStrMaxSize + 10));
    RecordId bigDst(buf.first(RecordId::kSmallStrMaxSize + 20));
    const char* srcBuffer = bigSrc.getStr().data();
    const auto srcContents = bigSrc.toString();

    bigDst = std::move(bigSrc);
    EXPECT_FALSE(bigDst.isInlineAllocated_forTest());
    EXPECT_EQ(srcBuffer, bigDst.getStr().data());
    EXPECT_EQ(srcContents, bigDst.toString());
    EXPECT_TRUE(bigSrc.isNull());
}

TEST(RecordId, MoveConstruct) {
    const char rawBuf[1024] = {'x'};
    std::span buf(rawBuf);

    // Long format.
    RecordId longSrc(98765);
    RecordId longDst(std::move(longSrc));
    EXPECT_EQ(98765, longDst.getLong());
    EXPECT_TRUE(longSrc.isNull());

    // Inline (small) string format.
    RecordId smallSrc(buf.first(RecordId::kSmallStrMaxSize));
    const auto smallContents = smallSrc.getStr();
    RecordId smallDst(std::move(smallSrc));
    EXPECT_TRUE(smallDst.isInlineAllocated_forTest());
    EXPECT_EQ(RecordId::kSmallStrMaxSize, smallDst.getStr().size());
    EXPECT_EQ(smallContents, smallDst.getStr());
    EXPECT_TRUE(smallSrc.isNull());

    // Heap-backed format: the buffer is transferred, not copied.
    RecordId bigSrc(buf.first(RecordId::kSmallStrMaxSize + 10));
    const char* srcBuffer = bigSrc.getStr().data();
    const auto bigContents = bigSrc.getStr();
    RecordId bigDst(std::move(bigSrc));
    EXPECT_FALSE(bigDst.isInlineAllocated_forTest());
    EXPECT_EQ(srcBuffer, bigDst.getStr().data());
    EXPECT_EQ(bigContents, bigDst.getStr());
    EXPECT_TRUE(bigSrc.isNull());
}

TEST(RecordId, MoveAssignLongAndInline) {
    // Move-assigning a long over a long.
    RecordId longSrc(111);
    RecordId longDst(222);
    longDst = std::move(longSrc);
    EXPECT_EQ(111, longDst.getLong());
    EXPECT_TRUE(longSrc.isNull());

    // Move-assigning an inline string over a heap-backed value must release the old buffer.
    const char rawBuf[1024] = {'x'};
    std::span buf(rawBuf);
    RecordId smallSrc(buf.first(RecordId::kSmallStrMaxSize));
    RecordId bigDst(buf.first(RecordId::kSmallStrMaxSize + 10));
    ASSERT_FALSE(bigDst.isInlineAllocated_forTest());

    const auto smallContents = smallSrc.getStr();
    bigDst = std::move(smallSrc);
    EXPECT_TRUE(bigDst.isInlineAllocated_forTest());
    EXPECT_EQ(RecordId::kSmallStrMaxSize, bigDst.getStr().size());
    EXPECT_EQ(smallContents, bigDst.getStr());
    EXPECT_TRUE(smallSrc.isNull());
}

TEST(RecordId, SelfCopyAssign) {
    const char rawBuf[1024] = {'x'};
    std::span buf(rawBuf);

    RecordId bigId(buf.first(RecordId::kSmallStrMaxSize + 10));
    RecordId& selfRef = bigId;

    // Self-assignment must not destroy the heap buffer it is about to copy from.
    bigId = selfRef;
    EXPECT_FALSE(bigId.isInlineAllocated_forTest());
    EXPECT_EQ(RecordId::kSmallStrMaxSize + 10, bigId.getStr().size());
    EXPECT_EQ(std::string_view(buf.data(), bigId.getStr().size()), bigId.getStr());

    RecordId smallId(buf.first(RecordId::kSmallStrMaxSize));
    RecordId& smallSelfRef = smallId;
    smallId = smallSelfRef;
    EXPECT_TRUE(smallId.isInlineAllocated_forTest());
    EXPECT_EQ(RecordId::kSmallStrMaxSize, smallId.getStr().size());

    RecordId longId(12345);
    RecordId& longSelfRef = longId;
    longId = longSelfRef;
    EXPECT_EQ(12345, longId.getLong());
}

TEST(RecordId, SelfMoveAssignHeapStr) {
    const char rawBuf[1024] = {'x'};
    std::span buf(rawBuf);
    const auto heapSize = RecordId::kSmallStrMaxSize + 10;

    RecordId bigId(buf.first(heapSize));
    ASSERT_FALSE(bigId.isInlineAllocated_forTest());
    const char* oldBuffer = bigId.getStr().data();
    RecordId& selfRef = bigId;

    bigId = std::move(selfRef);
    EXPECT_FALSE(bigId.isNull());
    EXPECT_FALSE(bigId.isInlineAllocated_forTest());
    EXPECT_EQ(oldBuffer, bigId.getStr().data());
    EXPECT_EQ(std::string_view(buf.data(), heapSize), bigId.getStr());
}

TEST(RecordId, CopyAssignFromDestroyedSource) {
    const char rawBuf[1024] = {'x'};
    std::span buf(rawBuf);
    const auto contents = std::string(buf.data(), RecordId::kSmallStrMaxSize + 10);

    RecordId copy;
    {
        RecordId bigSrc(buf.first(RecordId::kSmallStrMaxSize + 10));
        copy = bigSrc;
    }

    // The copy must remain valid after the source (and its reference) is destroyed.
    EXPECT_FALSE(copy.isInlineAllocated_forTest());
    EXPECT_EQ(contents, copy.getStr());
}

TEST(RecordId, AssignOverHeapStrReplacesValue) {
    const char rawBuf[1024] = {'x'};
    std::span buf(rawBuf);
    const auto heapSize = RecordId::kSmallStrMaxSize + 10;

    RecordId bigId(buf.first(heapSize));
    ASSERT_FALSE(bigId.isInlineAllocated_forTest());

    // Replace the heap-backed value with null.
    const RecordId nullId;
    bigId = nullId;
    EXPECT_TRUE(bigId.isNull());
    EXPECT_FALSE(bigId.isValid());

    // Replace null with a long.
    const RecordId longId(42);
    bigId = longId;
    EXPECT_TRUE(bigId.isLong());
    EXPECT_EQ(42, bigId.getLong());

    // Replace a long with an inline (small) string.
    const RecordId smallId(buf.first(RecordId::kSmallStrMaxSize));
    bigId = smallId;
    EXPECT_TRUE(bigId.isInlineAllocated_forTest());
    EXPECT_EQ(RecordId::kSmallStrMaxSize, bigId.getStr().size());
    EXPECT_EQ(std::string_view(buf.data(), RecordId::kSmallStrMaxSize), bigId.getStr());

    // And back to a heap-backed value.
    const RecordId bigId2(buf.first(heapSize));
    bigId = bigId2;
    EXPECT_FALSE(bigId.isInlineAllocated_forTest());
    EXPECT_EQ(heapSize, bigId.getStr().size());
    EXPECT_EQ(bigId2, bigId);
}

// RecordIds of different formats may not be compared.
DEATH_TEST(RecordIdDeathTest, UnsafeComparison, "Invariant failure") {
    if (kDebugBuild) {
        RecordId rid1(1);
        RecordId rid2 =
            record_id_helpers::keyForOID(OID::createFromString("000000000000000000000001"));
        EXPECT_NE(rid1, rid2);
    } else {
        // This test should not be run in release builds as the assertion won't be in there.
        invariant(false, "Deliberately crash here so the test doesn't fail on release builds");
    }
}

}  // namespace
}  // namespace mongo
