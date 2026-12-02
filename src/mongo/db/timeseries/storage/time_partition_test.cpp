// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/timeseries/storage/time_partition.h"

#include "mongo/unittest/unittest.h"
#include "mongo/util/duration.h"
#include "mongo/util/time_support.h"

#include <cstdint>

namespace mongo::timeseries::storage {
namespace {

constexpr int64_t kMillisPerHour = Milliseconds{Hours{1}}.count();
constexpr int64_t kMillisPerWeek = Milliseconds{Days{7}}.count();
constexpr int64_t kMaxPartition = 65535;

Date_t at(int64_t millis) {
    return Date_t::fromMillisSinceEpoch(millis);
}

TEST(TimePartitionTest, EpochIsPartitionZeroIndexZero) {
    ASSERT_EQ(getTimePartitionAndIndex(at(0)), (TimePartitionAndIndex{0, 0}));
}

TEST(TimePartitionTest, HourBoundaries) {
    // The last millisecond of hour 0 is still in hour 0, and the next millisecond is hour 1.
    ASSERT_EQ(getTimePartitionAndIndex(at(kMillisPerHour - 1)), (TimePartitionAndIndex{0, 0}));
    ASSERT_EQ(getTimePartitionAndIndex(at(kMillisPerHour)), (TimePartitionAndIndex{0, 1}));
}

TEST(TimePartitionTest, WeekBoundaries) {
    // 168 hours per week, so the last hour of week 0 has index 167.
    ASSERT_EQ(getTimePartitionAndIndex(at(167 * kMillisPerHour)), (TimePartitionAndIndex{0, 167}));
    ASSERT_EQ(getTimePartitionAndIndex(at(kMillisPerWeek - 1)), (TimePartitionAndIndex{0, 167}));
    ASSERT_EQ(getTimePartitionAndIndex(at(kMillisPerWeek)), (TimePartitionAndIndex{1, 0}));
    ASSERT_EQ(getTimePartitionAndIndex(at(kMillisPerWeek + kMillisPerHour)),
              (TimePartitionAndIndex{1, 1}));
}

TEST(TimePartitionTest, KnownDate) {
    // 2024-03-15T12:34:56Z.
    //   Days from 1970-01-01 to 2024-01-01: 54 * 365 + 13 leap days (1972..2020) = 19723.
    //   Jan (31) + Feb (29, leap year) + 14 days into March = 74, so the date is day 19797.
    //   Seconds: 19797 * 86400 + 12 * 3600 + 34 * 60 + 56 = 1'710'506'096.
    //   Weeks: 19797 / 7 = 2828 remainder 1, so partition 2828.
    //   Hour in week: 1 full day * 24 + 12 = 36.
    ASSERT_EQ(getTimePartitionAndIndex(at(1'710'506'096'000)), (TimePartitionAndIndex{2828, 36}));
}

TEST(TimePartitionTest, LargestSupportedPartition) {
    const int64_t startOfLastPartition = kMaxPartition * kMillisPerWeek;
    ASSERT_EQ(getTimePartitionAndIndex(at(startOfLastPartition)),
              (TimePartitionAndIndex{static_cast<uint16_t>(kMaxPartition), 0}));
    ASSERT_EQ(getTimePartitionAndIndex(at(startOfLastPartition + kMillisPerWeek - 1)),
              (TimePartitionAndIndex{static_cast<uint16_t>(kMaxPartition), 167}));
}

}  // namespace
}  // namespace mongo::timeseries::storage
