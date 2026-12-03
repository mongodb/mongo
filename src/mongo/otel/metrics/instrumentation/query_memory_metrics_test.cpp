// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/query_knob_expressions.h"
#include "mongo/db/service_context.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"

#include <cstdint>
#include <limits>

namespace mongo {
namespace {

using otel::metrics::MetricNames;
using otel::metrics::OtelMetricsCapturer;

constexpr auto kKnob = "internalQueryMaxMemoryUsageBytesPerOperation";
constexpr auto kUnrelatedKnob = "internalSearchIdLookupMaxBatchSize";

int64_t readGauge(OtelMetricsCapturer& capturer) {
    return capturer.readInt64Gauge(MetricNames::kQueryConfiguredMaxMemoryUsageBytesPerOperation);
}

class QueryMemoryOtelMetricsTest : public unittest::Test {
protected:
    void setUp() override {
        if (!OtelMetricsCapturer::canReadMetrics()) {
            GTEST_SKIP() << "Skipping test: OTel metrics unavailable on this platform";
        }
    }

    int64_t readGauge() {
        return mongo::readGauge(_capturer);
    }

    // Must be constructed before the knob is changed: the capturer resets recorded values.
    OtelMetricsCapturer _capturer;
};

TEST_F(QueryMemoryOtelMetricsTest, SetParameterUpdatesGauge) {
    unittest::ServerParameterGuard guard{kKnob, 12345678LL};

    ASSERT_EQ(12345678, readGauge());
}

TEST_F(QueryMemoryOtelMetricsTest, GaugeTracksLatestSetParameter) {
    unittest::ServerParameterGuard first{kKnob, 1000LL};
    unittest::ServerParameterGuard second{kKnob, 2000LL};

    ASSERT_EQ(2000, readGauge());
}

TEST_F(QueryMemoryOtelMetricsTest, GaugeReportsMaxInt64) {
    // The knob accepts any positive long long, so the gauge must round-trip the largest value.
    unittest::ServerParameterGuard guard{kKnob, std::numeric_limits<int64_t>::max()};

    ASSERT_EQ(std::numeric_limits<int64_t>::max(), readGauge());
}

TEST_F(QueryMemoryOtelMetricsTest, OtherKnobChangesDoNotUpdateGauge) {
    unittest::ServerParameterGuard knob{kKnob, 777LL};

    unittest::ServerParameterGuard other{kUnrelatedKnob, 42};

    ASSERT_EQ(777, readGauge());
}

class QueryMemoryOtelMetricsSeedTest : public unittest::Test {
protected:
    void setUp() override {
        if (!OtelMetricsCapturer::canReadMetrics()) {
            GTEST_SKIP() << "Skipping test: OTel metrics unavailable on this platform";
        }
    }
};

TEST_F(QueryMemoryOtelMetricsSeedTest, ServiceContextConstructionSeedsGaugeAfterMetricsReset) {
    unittest::ServerParameterGuard guard{kKnob, 987654321LL};

    // Constructing the capturer resets every gauge, as otel::metrics::initialize() does.
    OtelMetricsCapturer capturer;
    ASSERT_EQ(0, readGauge(capturer));

    // Constructing a ServiceContext must republish the knob's current value.
    auto serviceContext = ServiceContext::make();

    ASSERT_EQ(987654321, readGauge(capturer));
}

TEST_F(QueryMemoryOtelMetricsSeedTest, ServiceContextConstructionSeedsDefaultAfterMetricsReset) {
    OtelMetricsCapturer capturer;
    ASSERT_EQ(0, readGauge(capturer));

    auto serviceContext = ServiceContext::make();

    ASSERT_EQ(defaultInternalQueryMaxMemoryUsageBytesPerOperation(), readGauge(capturer));
}

}  // namespace
}  // namespace mongo
