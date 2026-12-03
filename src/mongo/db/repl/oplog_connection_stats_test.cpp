// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/repl/oplog_connection_stats.h"

#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/stdx/thread.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/duration.h"
#include "mongo/util/tick_source_mock.h"

#include <vector>

namespace mongo::repl {
namespace {

using otel::metrics::MetricNames;
using otel::metrics::OtelMetricsCapturer;

class OplogDroppedConnectionTrackerTest : public unittest::Test {
public:
    void setUp() override {
        if (!OtelMetricsCapturer::canReadMetrics()) {
            GTEST_SKIP() << "OTel metrics unavailable in this build";
        }
    }

protected:
    int64_t getResetsCount() {
        return _capturer.readInt64Counter(MetricNames::kReplNetworkOplogConnectionResets);
    }

    int64_t getDisconnectedMillis() {
        return _capturer.readInt64Counter(
            MetricNames::kReplNetworkOplogConnectionDisconnectedMillis);
    }

    OtelMetricsCapturer _capturer;
    TickSourceMock<Milliseconds> _tickSource;
    OplogDroppedConnectionTracker _tracker{&_tickSource};
};

TEST_F(OplogDroppedConnectionTrackerTest, LostOnClosedClockCountsReset) {
    _tracker.connectionLost();
    ASSERT_EQ(getResetsCount(), 1);
    ASSERT_EQ(getDisconnectedMillis(), 0);
}

TEST_F(OplogDroppedConnectionTrackerTest, LostOnOpenClockOnlyAccrues) {
    _tracker.connectionLost();
    _tickSource.advance(Milliseconds(30));
    _tracker.connectionLost();
    ASSERT_EQ(getResetsCount(), 1);
    ASSERT_EQ(getDisconnectedMillis(), 30);
}

TEST_F(OplogDroppedConnectionTrackerTest, StopClockAccruesElapsedTimeAndCloses) {
    _tracker.connectionLost();
    _tickSource.advance(Milliseconds(100));
    _tracker.stopClock();
    ASSERT_EQ(getDisconnectedMillis(), 100);

    // A closed clock accrues nothing.
    _tickSource.advance(Milliseconds(50));
    _tracker.stopClock();
    ASSERT_EQ(getDisconnectedMillis(), 100);
    ASSERT_EQ(getResetsCount(), 1);

    // The next loss is a new reset.
    _tracker.connectionLost();
    ASSERT_EQ(getResetsCount(), 2);
}

TEST_F(OplogDroppedConnectionTrackerTest, AccrueFlushesPartialTime) {
    _tracker.connectionLost();
    _tickSource.advance(Milliseconds(10));
    _tracker.accrue();
    ASSERT_EQ(getDisconnectedMillis(), 10);
    _tickSource.advance(Milliseconds(15));
    _tracker.accrue();
    ASSERT_EQ(getDisconnectedMillis(), 25);
    _tickSource.advance(Milliseconds(5));
    _tracker.stopClock();
    ASSERT_EQ(getDisconnectedMillis(), 30);
}

TEST_F(OplogDroppedConnectionTrackerTest, AccrualFrequencyDoesNotLoseFractionalMillis) {
    TickSourceMock<Microseconds> tickSource;
    OplogDroppedConnectionTracker tracker(&tickSource);
    tracker.connectionLost();
    for (int i = 0; i < 4; ++i) {
        tickSource.advance(Microseconds(500));
        tracker.accrue();
    }
    tracker.stopClock();
    ASSERT_EQ(getDisconnectedMillis(), 2);
}

TEST_F(OplogDroppedConnectionTrackerTest, AccrueOnClosedClockIsNoOp) {
    _tickSource.advance(Milliseconds(10));
    _tracker.accrue();
    ASSERT_EQ(getResetsCount(), 0);
    ASSERT_EQ(getDisconnectedMillis(), 0);
}

}  // namespace
}  // namespace mongo::repl
