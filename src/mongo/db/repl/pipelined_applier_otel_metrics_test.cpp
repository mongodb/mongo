// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/repl/pipelined_applier_otel_metrics.h"

#include "mongo/base/error_codes.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/duration.h"
#include "mongo/util/time_support.h"

#include <utility>

namespace mongo::repl {
namespace {

using otel::metrics::MetricName;
using otel::metrics::MetricNames;
using otel::metrics::OtelMetricsCapturer;

// Reads a counter, treating a counter that has not recorded any point yet as zero.
int64_t readCounterOrZero(OtelMetricsCapturer& capturer, MetricName name) {
    try {
        return capturer.readInt64Counter(name);
    } catch (const DBException& ex) {
        if (ex.code() == ErrorCodes::KeyNotFound) {
            return 0;
        }
        throw;
    }
}

class PipelinedApplyOtelMetricsTest : public unittest::Test {
protected:
    void setUp() override {
        PipelinedApplyOtelMetrics::initialize();
    }

    OtelMetricsCapturer _capturer;
};

TEST_F(PipelinedApplyOtelMetricsTest, EachTimerRecordsIntoItsOwnCounter) {
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    using Factory = PipelinedApplyOtelMetrics::Timer (*)();
    const std::pair<Factory, MetricName> cases[] = {
        {&PipelinedApplyOtelMetrics::Timers::batcherWaitMicros,
         MetricNames::kPipelinedApplyBatcherWaitMicros},
        {&PipelinedApplyOtelMetrics::Timers::dispatchMicros,
         MetricNames::kPipelinedApplyDispatchMicros},
        {&PipelinedApplyOtelMetrics::Timers::backpressureMicros,
         MetricNames::kPipelinedApplyBackpressureMicros},
        {&PipelinedApplyOtelMetrics::Timers::serializedApplyMicros,
         MetricNames::kPipelinedApplySerializedApplyMicros},
        {&PipelinedApplyOtelMetrics::Timers::drainMicros, MetricNames::kPipelinedApplyDrainMicros},
        {&PipelinedApplyOtelMetrics::Timers::publishWaitMicros,
         MetricNames::kPipelinedApplyPublishWaitMicros},
        {&PipelinedApplyOtelMetrics::Timers::workerApplyMicros,
         MetricNames::kPipelinedApplyWorkerApplyMicros},
        {&PipelinedApplyOtelMetrics::Timers::advancerPublishMicros,
         MetricNames::kPipelinedApplyAdvancerPublishMicros},
        {&PipelinedApplyOtelMetrics::Timers::advancerMultikeyMicros,
         MetricNames::kPipelinedApplyAdvancerMultikeyMicros},
    };

    constexpr int64_t kSleepMicros = 2000;
    for (const auto& [factory, name] : cases) {
        const auto before = readCounterOrZero(_capturer, name);
        {
            auto timer = factory();
            sleepFor(Microseconds(kSleepMicros));
        }
        const auto delta = readCounterOrZero(_capturer, name) - before;
        ASSERT_GE(delta, kSleepMicros) << name.getName();
    }
}

TEST_F(PipelinedApplyOtelMetricsTest, MovedFromTimerDoesNotRecordAgain) {
    if (!OtelMetricsCapturer::canReadMetrics()) {
        return;
    }
    const auto name = MetricNames::kPipelinedApplyDrainMicros;
    const auto before = readCounterOrZero(_capturer, name);
    int64_t afterOwner = 0;
    {
        auto source = PipelinedApplyOtelMetrics::Timers::drainMicros();
        {
            PipelinedApplyOtelMetrics::Timer owner(std::move(source));
            sleepFor(Milliseconds(2));
            // Nothing is recorded until the owning timer is destroyed.
            ASSERT_EQ(readCounterOrZero(_capturer, name), before);
        }
        afterOwner = readCounterOrZero(_capturer, name);
        ASSERT_GE(afterOwner - before, 2000);
    }
    // The moved-from timer is destroyed at the end of the scope above and must not record again.
    ASSERT_EQ(readCounterOrZero(_capturer, name), afterOwner);
}

}  // namespace
}  // namespace mongo::repl
