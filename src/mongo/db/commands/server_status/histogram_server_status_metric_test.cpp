// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/commands/server_status/histogram_server_status_metric.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/unittest/unittest.h"

#include <vector>

namespace mongo {
namespace {

// This test case is intended to serve as a cursory check of the HistogramServerStatusMetric
// initialization. It is not meant to be a comprehensive test of the Histogram class. For that,
// refer to histogram_test.cpp.
TEST(HistogramServerStatusMetricTest, TwoBuckets) {
    HistogramServerStatusMetric metric({5U});
    metric.increment(3U);
    metric.increment(7U);
    metric.increment(8U);

    auto&& histogram = metric.hist();
    auto iter = histogram.begin();
    {
        ASSERT(iter != histogram.end());
        auto&& bucket = *iter;
        ASSERT_EQ(bucket.count, 1);
        ASSERT(!bucket.lower);
        ASSERT_EQ(*bucket.upper, 5U);
    }

    iter++;
    {
        ASSERT(iter != histogram.end());
        auto&& bucket = *iter;
        ASSERT_EQ(bucket.count, 2);
        ASSERT_EQ(*bucket.lower, 5U);
        ASSERT(!bucket.upper);
    }

    iter++;
    ASSERT(iter == histogram.end());
}

TEST(HistogramServerStatusMetricPolicyTest, IntegerBoundsUseNumberLong) {
    ServerStatusMetricPolicySelectionT<HistogramServerStatusMetric> policy{
        std::vector<uint64_t>{5}};
    policy.value().increment(3U);
    policy.value().increment(7U);

    BSONObjBuilder bob;
    policy.appendTo(bob, "histogram");
    // bob.obj() is destructive and transfers ownership of the SharedBuffer to a
    // temporary. Hold it in a local so getObjectField()'s returned sub-object
    // can borrow the buffer for the rest of the test instead of dangling.
    BSONObj obj = bob.obj();
    auto array = obj.getObjectField("histogram");
    auto buckets = std::vector<BSONElement>(array.begin(), array.end());
    ASSERT_EQ(buckets.size(), 2);

    ASSERT_EQ(buckets[0].Obj()["lowerBound"].type(), BSONType::numberLong);
    ASSERT_EQ(buckets[0].Obj()["lowerBound"].Long(), 0);
    ASSERT_EQ(buckets[0].Obj()["count"].Long(), 1);

    ASSERT_EQ(buckets[1].Obj()["lowerBound"].type(), BSONType::numberLong);
    ASSERT_EQ(buckets[1].Obj()["lowerBound"].Long(), 5);
    ASSERT_EQ(buckets[1].Obj()["count"].Long(), 1);
}

TEST(HistogramServerStatusMetricPolicyTest, DoubleBoundsUseNumberDouble) {
    ServerStatusMetricPolicySelectionT<BasicHistogramServerStatusMetric<double>> policy{
        std::vector<double>{1.001}};
    policy.value().increment(1.0);
    policy.value().increment(1.5);
    policy.value().increment(3.0);

    BSONObjBuilder bob;
    policy.appendTo(bob, "histogram");
    // See IntegerBoundsUseNumberLong: keep the destructively-returned obj alive.
    BSONObj obj = bob.obj();
    auto array = obj.getObjectField("histogram");
    auto buckets = std::vector<BSONElement>(array.begin(), array.end());
    ASSERT_EQ(buckets.size(), 2);

    ASSERT_EQ(buckets[0].Obj()["lowerBound"].type(), BSONType::numberDouble);
    ASSERT_EQ(buckets[0].Obj()["lowerBound"].Double(), 0.0);
    ASSERT_EQ(buckets[0].Obj()["count"].Long(), 1);

    ASSERT_EQ(buckets[1].Obj()["lowerBound"].type(), BSONType::numberDouble);
    ASSERT_EQ(buckets[1].Obj()["lowerBound"].Double(), 1.001);
    ASSERT_EQ(buckets[1].Obj()["count"].Long(), 2);
}

}  // namespace
}  // namespace mongo
