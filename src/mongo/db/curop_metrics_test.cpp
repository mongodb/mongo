// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/curop_metrics.h"

#include "mongo/db/curop.h"
#include "mongo/db/operation_cpu_timer.h"
#include "mongo/db/query/query_test_service_context.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/tick_source_mock.h"


namespace mongo {
namespace {

class CurOpMetricsTest : public ServiceContextTest {
protected:
    std::unique_ptr<ScopedGlobalServiceContextForTest> makeScopedServiceContext() override {
        return std::make_unique<ScopedGlobalServiceContextForTest>(ServiceContext::make(
            nullptr, nullptr, std::make_unique<TickSourceMock<Milliseconds>>()));
    }

    TickSourceMock<Milliseconds>* tickSource() {
        return checked_cast<TickSourceMock<Milliseconds>*>(getServiceContext()->getTickSource());
    }

    void advance(Milliseconds ms) {
        tickSource()->advance(ms);
    }
};

TEST_F(CurOpMetricsTest, TrackerIsDefaultInitialized) {
    auto opCtx = makeOperationContext();
    auto& tracker = getAggNonTicketedIntervalTracker(opCtx.get());
    ASSERT_FALSE(tracker.hasIntervalStart);
    ASSERT_FALSE(tracker.hadLongInterval);
    ASSERT_EQ(tracker.longIntervalCount, 0);
    ASSERT_EQ(tracker.longIntervalTotalMs, 0);
    ASSERT_EQ(tracker.intervalStartTick, 0);
}

TEST_F(CurOpMetricsTest, TrackerIsIndependentPerOpCtx) {
    // Verify the tracker on one opCtx doesn't affect a subsequent opCtx.
    {
        auto opCtx1 = makeOperationContext();
        auto& tracker1 = getAggNonTicketedIntervalTracker(opCtx1.get());
        tracker1.hasIntervalStart = true;
        tracker1.hadLongInterval = true;
        tracker1.longIntervalCount = 5;
    }
    // After opCtx1 is destroyed, a new opCtx should start with a fresh tracker.
    auto opCtx2 = makeOperationContext();
    auto& tracker2 = getAggNonTicketedIntervalTracker(opCtx2.get());
    ASSERT_FALSE(tracker2.hasIntervalStart);
    ASSERT_FALSE(tracker2.hadLongInterval);
    ASSERT_EQ(tracker2.longIntervalCount, 0);
}

TEST_F(CurOpMetricsTest, ThresholdReturnsPositiveValue) {
    // The threshold must be a valid positive millisecond count.
    ASSERT_GT(aggNonTicketedIntervalThresholdMillis(), 0);
}

TEST_F(CurOpMetricsTest, SimulatedIntervalBelowThresholdNotCounted) {
    auto opCtx = makeOperationContext();
    auto& tracker = getAggNonTicketedIntervalTracker(opCtx.get());
    auto threshold = aggNonTicketedIntervalThresholdMillis();

    tracker.openInterval(opCtx->tickSource().getTicks());
    advance(Milliseconds(threshold - 1));
    auto& ts = opCtx->tickSource();
    const auto elapsed = ts.getTicks() - tracker.intervalStartTick;
    tracker.closeInterval(ts.ticksTo<Milliseconds>(elapsed).count(),
                          ts.ticksTo<Microseconds>(elapsed).count(),
                          -1,
                          threshold);

    ASSERT_FALSE(tracker.hadLongInterval);
    ASSERT_EQ(tracker.longIntervalCount, 0);
    ASSERT_EQ(tracker.longIntervalTotalMs, 0);
}

TEST_F(CurOpMetricsTest, SimulatedIntervalAtOrAboveThresholdCounted) {
    auto opCtx = makeOperationContext();
    auto& tracker = getAggNonTicketedIntervalTracker(opCtx.get());
    auto threshold = aggNonTicketedIntervalThresholdMillis();

    tracker.openInterval(opCtx->tickSource().getTicks());
    advance(Milliseconds(threshold + 10));
    auto& ts = opCtx->tickSource();
    const auto elapsed = ts.getTicks() - tracker.intervalStartTick;
    tracker.closeInterval(ts.ticksTo<Milliseconds>(elapsed).count(),
                          ts.ticksTo<Microseconds>(elapsed).count(),
                          -1,
                          threshold);

    ASSERT_TRUE(tracker.hadLongInterval);
    ASSERT_EQ(tracker.longIntervalCount, 1);
    ASSERT_GTE(tracker.longIntervalTotalMs, threshold);
    ASSERT_GTE(tracker.longIntervalMaxMs, threshold);
}

// Tests for closeAggNonTicketedIntervalIfOpen(), the shared function called by both
// DSCatalogResourceHandleBase::acquire() (to close any still-open interval when the ticket is
// re-acquired mid-command) and _flushAggNonTicketedStats() (to close an open interval at
// command end before flushing to global counters).

TEST_F(CurOpMetricsTest, CloseIfOpenIsNoOpWhenClosed) {
    auto opCtx = makeOperationContext();
    auto& tracker = getAggNonTicketedIntervalTracker(opCtx.get());

    // No interval has been opened; calling the function should change nothing.
    closeAggNonTicketedIntervalIfOpen(tracker, opCtx.get());

    ASSERT_FALSE(tracker.hasIntervalStart);
    ASSERT_FALSE(tracker.hadLongInterval);
    ASSERT_EQ(tracker.longIntervalCount, 0);
}

TEST_F(CurOpMetricsTest, CloseIfOpenClosesAndRecordsLongInterval) {
    auto opCtx = makeOperationContext();
    auto& tracker = getAggNonTicketedIntervalTracker(opCtx.get());
    auto threshold = aggNonTicketedIntervalThresholdMillis();

    tracker.openInterval(opCtx->tickSource().getTicks());
    advance(Milliseconds(threshold + 10));

    closeAggNonTicketedIntervalIfOpen(tracker, opCtx.get());

    ASSERT_FALSE(tracker.hasIntervalStart);
    ASSERT_TRUE(tracker.hadLongInterval);
    ASSERT_EQ(tracker.longIntervalCount, 1);
    ASSERT_GTE(tracker.longIntervalTotalMs, threshold);
}

TEST_F(CurOpMetricsTest, CloseIfOpenIsIdempotent) {
    // A second call with no open interval must not double-count the previous long interval.
    auto opCtx = makeOperationContext();
    auto& tracker = getAggNonTicketedIntervalTracker(opCtx.get());
    auto threshold = aggNonTicketedIntervalThresholdMillis();

    tracker.openInterval(opCtx->tickSource().getTicks());
    advance(Milliseconds(threshold + 10));
    closeAggNonTicketedIntervalIfOpen(tracker, opCtx.get());
    advance(Milliseconds(threshold + 10));
    closeAggNonTicketedIntervalIfOpen(tracker, opCtx.get());  // no-op: interval already closed

    ASSERT_EQ(tracker.longIntervalCount, 1);
}

TEST_F(CurOpMetricsTest, MultipleIntervalsAccumulateCorrectly) {
    auto opCtx = makeOperationContext();
    auto& tracker = getAggNonTicketedIntervalTracker(opCtx.get());
    auto threshold = aggNonTicketedIntervalThresholdMillis();

    auto closeInterval = [&]() {
        auto& ts = opCtx->tickSource();
        const auto elapsedTicks = ts.getTicks() - tracker.intervalStartTick;
        tracker.closeInterval(ts.ticksTo<Milliseconds>(elapsedTicks).count(),
                              ts.ticksTo<Microseconds>(elapsedTicks).count(),
                              -1,
                              threshold);
    };

    // First interval: above threshold.
    tracker.openInterval(opCtx->tickSource().getTicks());
    advance(Milliseconds(threshold + 5));
    closeInterval();

    // Second interval: below threshold.
    tracker.openInterval(opCtx->tickSource().getTicks());
    advance(Milliseconds(threshold - 1));
    closeInterval();

    // Third interval: above threshold.
    tracker.openInterval(opCtx->tickSource().getTicks());
    advance(Milliseconds(threshold + 20));
    closeInterval();

    ASSERT_TRUE(tracker.hadLongInterval);
    ASSERT_EQ(tracker.longIntervalCount, 2);
    ASSERT_GTE(tracker.longIntervalTotalMs, (threshold + 5) + (threshold + 20));
    // The max should be the larger of the two long intervals (threshold + 20, not threshold + 5).
    ASSERT_GTE(tracker.longIntervalMaxMs, threshold + 20);
}


TEST_F(CurOpMetricsTest, CloseIntervalAttributesCpuTimeToTheInterval) {
    AggNonTicketedIntervalTracker tracker;
    const auto threshold = aggNonTicketedIntervalThresholdMillis();

    // A long interval that burned 7ms of CPU.
    tracker.openInterval(0, 1'000'000);
    tracker.closeInterval(threshold + 10, (threshold + 10) * 1000, 8'000'000, threshold);

    ASSERT_EQ(tracker.longIntervalCpuNanos, 7'000'000);
    ASSERT_EQ(tracker.allCpuNanos, 7'000'000);
}

TEST_F(CurOpMetricsTest, ThresholdFreeTotalsIncludeShortIntervals) {
    AggNonTicketedIntervalTracker tracker;
    const auto threshold = aggNonTicketedIntervalThresholdMillis();

    // Below the threshold: not a long interval, but counted in the threshold-free totals.
    tracker.openInterval(0, 100);
    tracker.closeInterval(1, 1500, 2100, threshold);
    ASSERT_FALSE(tracker.hadLongInterval);
    ASSERT_EQ(tracker.longIntervalCount, 0);
    ASSERT_EQ(tracker.longIntervalCpuNanos, 0);
    ASSERT_TRUE(tracker.hadAnyInterval);
    ASSERT_EQ(tracker.allIntervalCount, 1);
    ASSERT_EQ(tracker.allWallMicros, 1500);
    ASSERT_EQ(tracker.allCpuNanos, 2000);

    // A long interval adds to both sets of totals.
    tracker.openInterval(0, 5000);
    tracker.closeInterval(threshold + 1, (threshold + 1) * 1000, 6000, threshold);
    ASSERT_EQ(tracker.longIntervalCount, 1);
    ASSERT_EQ(tracker.allIntervalCount, 2);
    ASSERT_EQ(tracker.allCpuNanos, 3000);
}

TEST_F(CurOpMetricsTest, CpuTimeIsZeroWhenNoCpuBaselineWasRecorded) {
    AggNonTicketedIntervalTracker tracker;
    tracker.openInterval(0);
    tracker.closeInterval(5, 5000, 9'000'000, aggNonTicketedIntervalThresholdMillis());
    ASSERT_EQ(tracker.allCpuNanos, 0);
}

TEST_F(CurOpMetricsTest, CpuTimeIsZeroWhenTheClockWentBackwards) {
    AggNonTicketedIntervalTracker tracker;
    tracker.openInterval(0, 9'000'000);
    tracker.closeInterval(5, 5000, 1'000'000, aggNonTicketedIntervalThresholdMillis());
    ASSERT_EQ(tracker.allCpuNanos, 0);
}

// An operation that holds its own ticket (e.g. a $merge write) runs inside the aggregate's open
// interval. The guard must take that time out of the interval and resume it afterwards.
TEST_F(CurOpMetricsTest, PausingAroundATicketedOperationExcludesItsTime) {
    auto opCtx = makeOperationContext();
    auto& tracker = getAggNonTicketedIntervalTracker(opCtx.get());

    tracker.openInterval(opCtx->tickSource().getTicks());
    advance(Milliseconds(10));
    {
        ScopedPauseAggNonTicketedInterval pause(opCtx.get());
        ASSERT_FALSE(tracker.hasIntervalStart);
        advance(Milliseconds(100));
    }
    ASSERT_TRUE(tracker.hasIntervalStart);
    advance(Milliseconds(5));
    closeAggNonTicketedIntervalIfOpen(tracker, opCtx.get());

    ASSERT_EQ(tracker.allIntervalCount, 2);
    ASSERT_EQ(tracker.allWallMicros, 15'000);
}

// A second open with no close in between must not move the start, or the time since the first open
// would be dropped.
TEST_F(CurOpMetricsTest, OpeningAnOpenIntervalKeepsTheFirstStart) {
    auto opCtx = makeOperationContext();
    auto& tracker = getAggNonTicketedIntervalTracker(opCtx.get());

    tracker.openInterval(opCtx->tickSource().getTicks(), 1'000);
    advance(Milliseconds(20));
    tracker.openInterval(opCtx->tickSource().getTicks(), 2'000);
    advance(Milliseconds(5));
    closeAggNonTicketedIntervalIfOpen(tracker, opCtx.get());

    ASSERT_EQ(tracker.allIntervalCount, 1);
    ASSERT_EQ(tracker.allWallMicros, 25'000);
}

TEST_F(CurOpMetricsTest, PausingIsNoOpWhenNoIntervalIsOpen) {
    auto opCtx = makeOperationContext();
    auto& tracker = getAggNonTicketedIntervalTracker(opCtx.get());
    {
        ScopedPauseAggNonTicketedInterval pause(opCtx.get());
        advance(Milliseconds(50));
    }
    ASSERT_FALSE(tracker.hasIntervalStart);
    ASSERT_EQ(tracker.allIntervalCount, 0);
}

TEST_F(CurOpMetricsTest, NestedPausesResumeOnlyAtTheOutermostLevel) {
    auto opCtx = makeOperationContext();
    auto& tracker = getAggNonTicketedIntervalTracker(opCtx.get());

    tracker.openInterval(opCtx->tickSource().getTicks());
    advance(Milliseconds(10));
    {
        ScopedPauseAggNonTicketedInterval outer(opCtx.get());
        advance(Milliseconds(20));
        {
            ScopedPauseAggNonTicketedInterval inner(opCtx.get());
            advance(Milliseconds(30));
        }
        ASSERT_FALSE(tracker.hasIntervalStart);
        advance(Milliseconds(40));
    }
    ASSERT_TRUE(tracker.hasIntervalStart);
    advance(Milliseconds(5));
    closeAggNonTicketedIntervalIfOpen(tracker, opCtx.get());

    ASSERT_EQ(tracker.allIntervalCount, 2);
    ASSERT_EQ(tracker.allWallMicros, 15'000);
}

TEST_F(CurOpMetricsTest, ThreadCpuNanosIsUnknownWithoutACpuTimer) {
    auto opCtx = makeOperationContext();
    ASSERT_EQ(aggNonTicketedThreadCpuNanos(opCtx.get()), -1);
}

#if defined(__linux__)
// Drives a real CPU timer: an implementation that always reported zero must fail here.
TEST(CurOpMetricsCpuTest, CpuBoundWindowReachesTheCounters) {
    QueryTestServiceContext serviceContext;
    auto opCtx = serviceContext.makeOperationContext();
    mongo::CurOp::get(*opCtx)->ensureStarted();

    AggNonTicketedIntervalTracker tracker;
    tracker.openInterval(0, aggNonTicketedThreadCpuNanos(opCtx.get()));
    ASSERT_GTE(tracker.intervalStartCpuNanos, 0);

    auto timer = OperationCPUTimers::get(opCtx.get())->makeTimer();
    timer.start();
    while (timer.getElapsed() < Milliseconds(2)) {
        // Busy wait.
    }

    tracker.closeInterval(5,
                          5000,
                          aggNonTicketedThreadCpuNanos(opCtx.get()),
                          aggNonTicketedIntervalThresholdMillis());
    ASSERT_GTE(tracker.allCpuNanos, 2'000'000);
}
#endif
}  // namespace
}  // namespace mongo
