// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/otel/metrics/instrumentation/system_network_metrics.h"

#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/unittest/unittest.h"

#include <array>
#include <cstdint>

namespace mongo {
namespace {

using otel::metrics::MetricName;
using otel::metrics::MetricNames;
using otel::metrics::OtelMetricsCapturer;

struct TcpLossField {
    int64_t SystemNetworkSnapshot::* field;
    MetricName metric;
};

constexpr auto kTcpLossFields = std::to_array<TcpLossField>({
    {&SystemNetworkSnapshot::retransmittedSegments, MetricNames::kTcpRetransmittedSegments},
    {&SystemNetworkSnapshot::fastRetransmits, MetricNames::kTcpFastRetransmits},
    {&SystemNetworkSnapshot::retransmitTimeouts, MetricNames::kTcpRetransmitTimeouts},
    {&SystemNetworkSnapshot::lostRetransmits, MetricNames::kTcpLostRetransmits},
    {&SystemNetworkSnapshot::sackRecoveries, MetricNames::kTcpSackRecoveries},
    {&SystemNetworkSnapshot::delayedAckLost, MetricNames::kTcpDelayedAckLost},
    {&SystemNetworkSnapshot::listenOverflows, MetricNames::kTcpListenOverflows},
});

/**
 * Returns a snapshot in which every field holds a different value, starting at `base`, so that a
 * field wired to the wrong counter cannot go unnoticed.
 */
SystemNetworkSnapshot makeSnapshot(int64_t base) {
    SystemNetworkSnapshot snap;
    for (size_t i = 0; i < kTcpLossFields.size(); ++i) {
        snap.*kTcpLossFields[i].field = base + static_cast<int64_t>(i);
    }
    return snap;
}

class SystemNetworkOtelMetricsTest : public unittest::Test {
protected:
    void setUp() override {
        if (!OtelMetricsCapturer::canReadMetrics()) {
            GTEST_SKIP() << "Skipping test: OTel metrics unavailable on this platform";
        }
    }

    void expectCounters(const SystemNetworkSnapshot& expected) {
        for (const auto& f : kTcpLossFields) {
            SCOPED_TRACE(f.metric.getName());
            EXPECT_EQ(expected.*f.field, _capturer.readInt64Counter(f.metric));
        }
    }

    OtelMetricsCapturer _capturer;
    SystemNetworkMetrics _metrics;
};

TEST_F(SystemNetworkOtelMetricsTest, FirstUpdateAddsSinceBootValues) {
    _metrics.update(makeSnapshot(100));

    expectCounters(makeSnapshot(100));
}

TEST_F(SystemNetworkOtelMetricsTest, LaterUpdateAddsOnlyTheIncrease) {
    _metrics.update(makeSnapshot(100));
    _metrics.update(makeSnapshot(150));

    expectCounters(makeSnapshot(150));
}

TEST_F(SystemNetworkOtelMetricsTest, DecreaseAddsNothingAndBecomesTheNewBaseline) {
    _metrics.update(makeSnapshot(150));
    _metrics.update(makeSnapshot(120));
    expectCounters(makeSnapshot(150));

    // Only the 10 gained since the reset is added, not the 130 gained since zero.
    _metrics.update(makeSnapshot(130));
    expectCounters(makeSnapshot(160));
}

}  // namespace
}  // namespace mongo
