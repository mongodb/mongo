// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/data_range_cursor.h"

#include "mongo/base/data_range.h"
#include "mongo/base/data_type_endian.h"
#include "mongo/base/data_view.h"
#include "mongo/unittest/unittest.h"

#include <cstdint>
#include <string>

#include <boost/cstdint.hpp>
#include <boost/move/utility_core.hpp>

namespace mongo {
namespace {
// ConstDataRange::operator==() requires that the pointers
// refer to the same memory addresses.
// So just promote to a string that we can do direct comparisons on.
std::string_view toString(ConstDataRange cdr) {
    return std::string_view(cdr.data(), cdr.length());
}
}  // namespace

template <typename Cursor>
class DataRangeCursorTypedTest : public unittest::Test {};

using CursorTypes = ::testing::Types<ConstDataRangeCursor, DataRangeCursor>;
TYPED_TEST_SUITE(DataRangeCursorTypedTest, CursorTypes);

TYPED_TEST(DataRangeCursorTypedTest, ReadAndAdvance) {
    char buf[14];

    DataView(buf).write<uint16_t>(1);
    DataView(buf).write<LittleEndian<uint32_t>>(2, sizeof(uint16_t));
    DataView(buf).write<BigEndian<uint64_t>>(3, sizeof(uint16_t) + sizeof(uint32_t));

    TypeParam cursor(buf, buf + sizeof(buf));
    TypeParam backup(cursor);

    ASSERT_EQUALS(static_cast<uint16_t>(1), cursor.template readAndAdvance<uint16_t>());
    ASSERT_EQUALS(static_cast<uint32_t>(2),
                  cursor.template readAndAdvance<LittleEndian<uint32_t>>());
    ASSERT_EQUALS(static_cast<uint64_t>(3), cursor.template readAndAdvance<BigEndian<uint64_t>>());
    ASSERT_NOT_OK(cursor.template readAndAdvanceNoThrow<char>());

    // test skip()
    cursor = backup;
    ASSERT_OK(cursor.template skipNoThrow<uint32_t>());
    ASSERT_OK(cursor.advanceNoThrow(10));
    ASSERT_NOT_OK(cursor.template readAndAdvanceNoThrow<char>());
}

TYPED_TEST(DataRangeCursorTypedTest, ReadInto) {
    std::string buf = "foo";

    TypeParam cursor(buf.data(), buf.data() + buf.size());
    TypeParam out(nullptr, nullptr);

    ASSERT_OK(cursor.readIntoNoThrow(&out));
    ASSERT_EQUALS(buf.data(), out.data());
}

TYPED_TEST(DataRangeCursorTypedTest, AdvanceOverflow) {
    std::string buf = "foo";
    TypeParam cursor(buf.data(), buf.size());

    // Throwing path: overflow throws AssertionException with code Overflow, cursor unchanged
    ASSERT_THROWS_CODE(cursor.advance(buf.size() + 1), AssertionException, ErrorCodes::Overflow);
    ASSERT_EQUALS(buf.data(), cursor.data());

    // Non-throwing path: returns Overflow, cursor unchanged
    ASSERT_NOT_OK(cursor.advanceNoThrow(std::size(buf) + 1));
    ASSERT_EQUALS(buf.data(), cursor.data());

    // A valid advance still succeeds after failed attempts
    ASSERT_OK(cursor.advanceNoThrow(buf.size()));
    ASSERT_EQUALS(buf.data() + buf.size(), cursor.data());
}

TYPED_TEST(DataRangeCursorTypedTest, SliceAndAdvance) {
    std::string buffer = "Hello World";
    TypeParam cursor(buffer.data(), buffer.size());

    // Split by position in range [0..length)
    auto hello = cursor.sliceAndAdvance(5);
    ASSERT_EQ(toString(hello), "Hello");
    ASSERT_EQ(toString(cursor), " World");

    // Split by pointer
    auto space = cursor.sliceAndAdvance(cursor.data() + 1);
    ASSERT_EQ(toString(space), " ");
    ASSERT_EQ(toString(cursor), "World");
}

TEST(DataRangeCursor, SliceAndAdvanceConstness) {
    std::string buffer = "Hello World";
    DataRangeCursor mutableDRC(buffer.data(), buffer.size());
    auto mutableByLen = mutableDRC.sliceAndAdvance(1);
    static_assert(std::is_same_v<decltype(mutableByLen), DataRange>);

    const DataRange nonmutableDRC = mutableDRC;
    auto nonmutableCDR = nonmutableDRC.slice(2);
    static_assert(std::is_same_v<decltype(nonmutableCDR), ConstDataRange>);

    ConstDataRangeCursor mutableCDRC = mutableDRC;
    auto nonmutableCDRC = mutableCDRC.slice(2);
    static_assert(std::is_same_v<decltype(nonmutableCDRC), ConstDataRange>);
}

TYPED_TEST(DataRangeCursorTypedTest, SliceAndAdvanceThrow) {
    std::string buffer = "Hello World";
    TypeParam cursor(buffer.data(), buffer.size());

    // Split point is out of range.
    ASSERT_THROWS(cursor.sliceAndAdvance(cursor.length() + 1), AssertionException);
    ASSERT_THROWS(cursor.sliceAndAdvance(cursor.data() + cursor.length() + 1), AssertionException);
    ASSERT_THROWS(cursor.sliceAndAdvance(cursor.data() - 1), AssertionException);
}

TEST(DataRangeCursor, WriteAndAdvance) {
    char buf[100] = {0};

    DataRangeCursor dc(buf, buf + 14);

    ASSERT_OK(dc.writeAndAdvanceNoThrow<uint16_t>(1));
    ASSERT_OK(dc.writeAndAdvanceNoThrow<LittleEndian<uint32_t>>(2));
    ASSERT_OK(dc.writeAndAdvanceNoThrow<BigEndian<uint64_t>>(3));
    ASSERT_NOT_OK(dc.writeAndAdvanceNoThrow<char>(1));

    ConstDataRangeCursor cdrc(buf, buf + sizeof(buf));

    ASSERT_EQUALS(static_cast<uint16_t>(1), cdrc.readAndAdvance<uint16_t>());
    ASSERT_EQUALS(static_cast<uint32_t>(2), cdrc.readAndAdvance<LittleEndian<uint32_t>>());
    ASSERT_EQUALS(static_cast<uint64_t>(3), cdrc.readAndAdvance<BigEndian<uint64_t>>());
    ASSERT_EQUALS(static_cast<char>(0), cdrc.readAndAdvance<char>());
}

TEST(DataRangeCursor, WriteDataRange) {
    char buf[] = "foo";
    char buf2[] = "barZ";

    DataRangeCursor drc(buf, buf + sizeof(buf) - 1);
    DataRangeCursor out(nullptr, nullptr);
    ASSERT_OK(drc.readIntoNoThrow(&out));
    ASSERT_EQUALS(buf, out.data());

    drc = DataRangeCursor(buf2, buf2 + sizeof(buf2) - 1);
    ASSERT_OK(drc.writeNoThrow(out));

    ASSERT_EQUALS(std::string("fooZ"), buf2);
}

}  // namespace mongo
