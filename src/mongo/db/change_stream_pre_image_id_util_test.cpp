// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/change_stream_pre_image_id_util.h"

#include "mongo/db/record_id_helpers.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/uuid.h"

#include <cstdint>
#include <limits>
#include <span>
#include <string_view>

namespace mongo {

namespace {
using namespace change_stream_pre_image_id_util;

const UUID kNsUUID = UUID::gen();

TEST(ChangeStreamPreImageIdUtilTest, GetPreImageTimestampAndApplyOsIndex) {
    {
        const Timestamp ts = Timestamp(1, 1);
        const int64_t applyOpsIndex = 0;
        const auto preImage = ChangeStreamPreImageId{kNsUUID, ts, applyOpsIndex};

        auto recordId = toRecordId(preImage);
        auto parts = getPreImageTimestampAndApplyOpsIndex(recordId);
        ASSERT_EQ(ts, parts.first);
        ASSERT_EQ(applyOpsIndex, parts.second);

        ASSERT_EQ(ts, getPreImageTimestamp(recordId));
    }

    {
        const Timestamp ts = Timestamp(69492567, 1523);
        const int64_t applyOpsIndex = 593972;
        const auto preImage = ChangeStreamPreImageId{kNsUUID, ts, applyOpsIndex};

        auto recordId = toRecordId(preImage);
        auto parts = getPreImageTimestampAndApplyOpsIndex(recordId);
        ASSERT_EQ(ts, parts.first);
        ASSERT_EQ(applyOpsIndex, parts.second);

        ASSERT_EQ(ts, getPreImageTimestamp(recordId));
    }
}

TEST(ChangeStreamPreImageIdUtilTest, TimestampAndApplyOpsNumberConversionEmpty) {
    const Timestamp ts = Timestamp();
    const int64_t applyOpsIndex = 0;

    auto number = timestampAndApplyOpsIndexToNumber(ts, applyOpsIndex);
    auto converted = timestampAndApplyOpsIndexFromNumber(number);
    ASSERT_EQ(ts, converted.first);
    ASSERT_EQ(applyOpsIndex, converted.second);
}

TEST(ChangeStreamPreImageIdUtilTest, TimestampAndApplyOpsNumberConversionToNumber) {
    const Timestamp ts = {Seconds(992412), 1};
    const int64_t applyOpsIndex = 1;

    // Convert to number.
    auto number = timestampAndApplyOpsIndexToNumber(ts, applyOpsIndex);

    // Convert back from number.
    auto converted = timestampAndApplyOpsIndexFromNumber(number);
    ASSERT_EQ(ts, converted.first);
    ASSERT_EQ(applyOpsIndex, converted.second);
}

TEST(ChangeStreamPreImageIdUtilTest, TimestampAndApplyOpsNumericIncrements) {
    const Timestamp ts = {Seconds(992412), 1};
    const int64_t applyOpsIndex = 1;

    {
        auto number = timestampAndApplyOpsIndexToNumber(ts, applyOpsIndex) + 1;
        auto converted = timestampAndApplyOpsIndexFromNumber(number);
        ASSERT_EQ(ts, converted.first);
        ASSERT_EQ(applyOpsIndex + 1, converted.second);
    }

    // Increment by more than 1.
    {
        auto number = timestampAndApplyOpsIndexToNumber(ts, applyOpsIndex) + 10;
        auto converted = timestampAndApplyOpsIndexFromNumber(number);
        ASSERT_EQ(ts, converted.first);
        ASSERT_EQ(applyOpsIndex + 10, converted.second);
    }

    // Increment by a larger value.
    {
        auto number = timestampAndApplyOpsIndexToNumber(ts, applyOpsIndex) + (uint128_t(1) << 65);
        auto converted = timestampAndApplyOpsIndexFromNumber(number);
        const Timestamp expected = Timestamp{Seconds(992412), 5};
        ASSERT_EQ(expected, converted.first);
        ASSERT_EQ(1, converted.second);
    }
}

TEST(ChangeStreamPreImageIdUtilTest, TimestampAndApplyOpsNumericDecrements) {
    const Timestamp ts = {Seconds(992412), 1};
    const int64_t applyOpsIndex = 1;

    {
        auto number = timestampAndApplyOpsIndexToNumber(ts, applyOpsIndex) - 1;
        auto converted = timestampAndApplyOpsIndexFromNumber(number);
        ASSERT_EQ(ts, converted.first);
        ASSERT_EQ(applyOpsIndex - 1, converted.second);
    }

    // Decrement by more than 1.
    {
        auto number = timestampAndApplyOpsIndexToNumber(ts, applyOpsIndex) - 10;
        auto converted = timestampAndApplyOpsIndexFromNumber(number);
        const Timestamp expected = Timestamp{Seconds(992412), 0};
        ASSERT_EQ(expected, converted.first);
        ASSERT_EQ(9223372036854775799LL, converted.second);
    }

    // Decrement by a larger value.
    {
        auto number = timestampAndApplyOpsIndexToNumber(ts, applyOpsIndex) - (uint128_t(1) << 65);
        auto converted = timestampAndApplyOpsIndexFromNumber(number);
        const Timestamp expected = Timestamp{Seconds(992411), 4294967293ULL};
        ASSERT_EQ(expected, converted.first);
        ASSERT_EQ(1, converted.second);
    }
}

TEST(ChangeStreamPreImageIdUtilTest, TimestampAndApplyOpsIndexNumericOverflows) {
    // Use maximum value for Timestamp seconds part and do arithmetic.
    {
        const Timestamp ts = Timestamp{Seconds(std::numeric_limits<uint32_t>::max()), 123};
        const int64_t applyOpsIndex = 42;

        // No overflow yet.
        auto number = timestampAndApplyOpsIndexToNumber(ts, applyOpsIndex) + 1;
        auto converted = timestampAndApplyOpsIndexFromNumber(number);
        ASSERT_EQ(ts, converted.first);
        ASSERT_EQ(applyOpsIndex + 1, converted.second);

        number = timestampAndApplyOpsIndexToNumber(ts, applyOpsIndex) + (uint128_t(1) << 63);
        converted = timestampAndApplyOpsIndexFromNumber(number);
        const Timestamp expected = Timestamp{std::numeric_limits<uint32_t>::max(), 124};
        ASSERT_EQ(expected, converted.first);
        ASSERT_EQ(applyOpsIndex, converted.second);
    }

    // Use maximum value for Timestamp increment part and overflow it.
    {
        const Timestamp ts = Timestamp{Seconds(12345), std::numeric_limits<uint32_t>::max()};
        const int64_t applyOpsIndex = 5;

        // No overflow yet.
        auto number = timestampAndApplyOpsIndexToNumber(ts, applyOpsIndex) + 1;
        auto converted = timestampAndApplyOpsIndexFromNumber(number);
        ASSERT_EQ(ts, converted.first);
        ASSERT_EQ(applyOpsIndex + 1, converted.second);

        // Overflow it into the next second.
        number = timestampAndApplyOpsIndexToNumber(ts, applyOpsIndex) + (uint128_t(1) << 63);
        converted = timestampAndApplyOpsIndexFromNumber(number);
        const Timestamp expected = Timestamp{Seconds(12346), 0};
        ASSERT_EQ(expected, converted.first);
        ASSERT_EQ(applyOpsIndex, converted.second);
    }

    // Use maximum value for applyOpsIndex part and overflow it.
    {
        const Timestamp ts = Timestamp{Seconds(12345), 12345};
        const int64_t applyOpsIndex = std::numeric_limits<int64_t>::max();

        auto number = timestampAndApplyOpsIndexToNumber(ts, applyOpsIndex) + 1;
        auto converted = timestampAndApplyOpsIndexFromNumber(number);
        const Timestamp expected = Timestamp{Seconds(12345), 12346};
        ASSERT_EQ(expected, converted.first);
        ASSERT_EQ(0, converted.second);
    }
}

TEST(ChangeStreamPreImageIdUtilTest, RecordIdRangeValidation) {
    const auto minRecordId = getAbsoluteMinPreImageRecordIdBoundForNs(kNsUUID).recordId();
    const auto maxRecordId = getAbsoluteMaxPreImageRecordIdBoundForNs(kNsUUID).recordId();

    ASSERT_TRUE(isPreImageRecordIdInRangeForNs(minRecordId, kNsUUID));
    ASSERT_TRUE(isPreImageRecordIdInRangeForNs(maxRecordId, kNsUUID));
    ASSERT_TRUE(isPreImageRecordIdInRangeForNs(
        toRecordId(ChangeStreamPreImageId{kNsUUID, Timestamp(1, 1), 0}), kNsUUID));
    ASSERT_FALSE(isPreImageRecordIdInRangeForNs(
        toRecordId(ChangeStreamPreImageId{UUID::gen(), Timestamp(1, 1), 0}), kNsUUID));

    // A numeric 'ts' sorts below the minimum valid RecordId for the nsUUID.
    auto malformedId = BSON(ChangeStreamPreImageId::kNsUUIDFieldName
                            << kNsUUID << ChangeStreamPreImageId::kTsFieldName << 1
                            << ChangeStreamPreImageId::kApplyOpsIndexFieldName << 0);
    auto malformedRecordId =
        record_id_helpers::keyForElem(BSON("_id" << malformedId).firstElement());
    ASSERT_LT(malformedRecordId, minRecordId);
    ASSERT_FALSE(isPreImageRecordIdInRangeForNs(malformedRecordId, kNsUUID));

    // A record with a valid timestamp but no 'applyOpsIndex' still sorts inside the range.
    auto missingApplyOpsIndexId =
        BSON(ChangeStreamPreImageId::kNsUUIDFieldName
             << kNsUUID << ChangeStreamPreImageId::kTsFieldName << Timestamp(2, 0));
    auto missingApplyOpsIndexRecordId =
        record_id_helpers::keyForElem(BSON("_id" << missingApplyOpsIndexId).firstElement());
    ASSERT_GT(missingApplyOpsIndexRecordId, minRecordId);
    ASSERT_LT(missingApplyOpsIndexRecordId, maxRecordId);
    ASSERT_FALSE(isPreImageRecordIdInRangeForNs(missingApplyOpsIndexRecordId, kNsUUID));

    // A negative 'applyOpsIndex' also sorts inside the range.
    auto negativeApplyOpsIndexId =
        BSON(ChangeStreamPreImageId::kNsUUIDFieldName
             << kNsUUID << ChangeStreamPreImageId::kTsFieldName << Timestamp(2, 0)
             << ChangeStreamPreImageId::kApplyOpsIndexFieldName << -1);
    auto negativeApplyOpsIndexRecordId =
        record_id_helpers::keyForElem(BSON("_id" << negativeApplyOpsIndexId).firstElement());
    ASSERT_FALSE(isPreImageRecordIdInRangeForNs(negativeApplyOpsIndexRecordId, kNsUUID));

    // A non-numeric 'applyOpsIndex' must also be rejected instead of decoding as zero.
    auto stringApplyOpsIndexId =
        BSON(ChangeStreamPreImageId::kNsUUIDFieldName
             << kNsUUID << ChangeStreamPreImageId::kTsFieldName << Timestamp(2, 0)
             << ChangeStreamPreImageId::kApplyOpsIndexFieldName << "zero");
    auto stringApplyOpsIndexRecordId =
        record_id_helpers::keyForElem(BSON("_id" << stringApplyOpsIndexId).firstElement());
    ASSERT_FALSE(isPreImageRecordIdInRangeForNs(stringApplyOpsIndexRecordId, kNsUUID));

    // A positive 64-bit 'applyOpsIndex' above INT32_MAX must not be truncated into a negative int.
    ASSERT_TRUE(isPreImageRecordIdInRangeForNs(
        toRecordId(ChangeStreamPreImageId{kNsUUID, Timestamp(1, 1), int64_t(1) << 31}), kNsUUID));

    // Fractional numeric 'applyOpsIndex' values must be rejected without aborting the process.
    auto fractionalApplyOpsIndexId =
        BSON(ChangeStreamPreImageId::kNsUUIDFieldName
             << kNsUUID << ChangeStreamPreImageId::kTsFieldName << Timestamp(2, 0)
             << ChangeStreamPreImageId::kApplyOpsIndexFieldName << 1.5);
    auto fractionalApplyOpsIndexRecordId =
        record_id_helpers::keyForElem(BSON("_id" << fractionalApplyOpsIndexId).firstElement());
    ASSERT_FALSE(isPreImageRecordIdInRangeForNs(fractionalApplyOpsIndexRecordId, kNsUUID));

    for (const auto& badIndex :
         BSON_ARRAY(std::numeric_limits<double>::max()
                    << std::numeric_limits<double>::quiet_NaN() << Decimal128("1.5"))) {
        auto doc = BSON(ChangeStreamPreImageId::kNsUUIDFieldName
                        << kNsUUID << ChangeStreamPreImageId::kTsFieldName << Timestamp(2, 0)
                        << ChangeStreamPreImageId::kApplyOpsIndexFieldName << badIndex);
        auto rid = record_id_helpers::keyForElem(BSON("_id" << doc).firstElement());
        ASSERT_FALSE(isPreImageRecordIdInRangeForNs(rid, kNsUUID));
    }

    // More numeric fields than the synthetic type-bits buffer can describe must also be rejected.
    auto extraNumbersId = BSON(ChangeStreamPreImageId::kNsUUIDFieldName
                               << kNsUUID << ChangeStreamPreImageId::kTsFieldName << Timestamp(2, 0)
                               << "a" << 1 << "b" << 2 << "c" << 3 << "d" << 4
                               << ChangeStreamPreImageId::kApplyOpsIndexFieldName << 0);
    auto extraNumbersRecordId =
        record_id_helpers::keyForElem(BSON("_id" << extraNumbersId).firstElement());
    ASSERT_FALSE(isPreImageRecordIdInRangeForNs(extraNumbersRecordId, kNsUUID));

    // One to three extra numeric fields shift the synthetic type bits so that 'applyOpsIndex' is
    // decoded as an int. A large long value must not be truncated and accepted as a small int.
    const auto largeIndex = (int64_t(1) << 32) + 5;
    for (int extraCount = 1; extraCount <= 3; ++extraCount) {
        BSONObjBuilder bob;
        bob << ChangeStreamPreImageId::kNsUUIDFieldName << kNsUUID
            << ChangeStreamPreImageId::kTsFieldName << Timestamp(2, 0);
        if (extraCount >= 1) {
            bob << "a" << int64_t(1);
        }
        if (extraCount >= 2) {
            bob << "b" << int64_t(2);
        }
        if (extraCount >= 3) {
            bob << "c" << int64_t(3);
        }
        bob << ChangeStreamPreImageId::kApplyOpsIndexFieldName << largeIndex;
        auto rid = record_id_helpers::keyForElem(BSON("_id" << bob.obj()).firstElement());
        ASSERT_FALSE(isPreImageRecordIdInRangeForNs(rid, kNsUUID));
    }

    // Numeric RecordIds do not store a KeyString and must be rejected without dereferencing the
    // numeric value as a pointer.
    ASSERT_FALSE(isPreImageRecordIdInRangeForNs(RecordId(42), kNsUUID));
    ASSERT_THROWS_CODE(
        getPreImageTimestamp(RecordId(42)), DBException, ErrorCodes::IllegalOperation);
    ASSERT_THROWS_CODE(getPreImageTimestampAndApplyOpsIndex(RecordId(42)),
                       DBException,
                       ErrorCodes::IllegalOperation);

    // A non-Timestamp 'ts' value must not be interpreted as Timestamp(0).
    auto maxKeyTsId = BSON(ChangeStreamPreImageId::kNsUUIDFieldName
                           << kNsUUID << ChangeStreamPreImageId::kTsFieldName << MAXKEY
                           << ChangeStreamPreImageId::kApplyOpsIndexFieldName << int64_t(0));
    auto maxKeyTsRid = record_id_helpers::keyForElem(BSON("_id" << maxKeyTsId).firstElement());
    ASSERT_THROWS_CODE(
        getPreImageTimestamp(maxKeyTsRid), DBException, ErrorCodes::IllegalOperation);

    // Timestamp lookup must tolerate extra fields, which do not require type bits to decode.
    auto extraFieldsId =
        BSON(ChangeStreamPreImageId::kNsUUIDFieldName
             << kNsUUID << ChangeStreamPreImageId::kTsFieldName << Timestamp(2, 0)
             << ChangeStreamPreImageId::kApplyOpsIndexFieldName << int64_t(0) << "a" << int64_t(1)
             << "b" << int64_t(2) << "c" << int64_t(3) << "d" << int64_t(4));
    auto extraFieldsRid =
        record_id_helpers::keyForElem(BSON("_id" << extraFieldsId).firstElement());
    ASSERT_EQ(Timestamp(2, 0), getPreImageTimestamp(extraFieldsRid));

    // Three NUL bytes have string format but are not a valid KeyString.
    constexpr std::string_view garbageBytes("\0\0\0", 3);
    RecordId garbageRid(std::span<const char>(garbageBytes.data(), garbageBytes.size()));
    ASSERT_TRUE(garbageRid.isStr());
    ASSERT_THROWS_CODE(getPreImageTimestamp(garbageRid), DBException, ErrorCodes::IllegalOperation);
}


DEATH_TEST_REGEX(ChangeStreamPreImageIdUtilDeathTest,
                 TimestampAndApplyOpsNumberConversionNegativeApplyOpsIndex,
                 "Tripwire assertion.*13836203") {
    // Triggers a tripwire assertion failure.
    timestampAndApplyOpsIndexToNumber(Timestamp(), -1);
}

}  // namespace

}  // namespace mongo
