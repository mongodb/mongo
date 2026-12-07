// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/otel/metrics/instrumentation/system_network_metrics.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/unittest/unittest.h"

#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace mongo {
namespace {

using otel::metrics::MetricName;
using otel::metrics::MetricNames;
using otel::metrics::OtelMetricsCapturer;

struct TcpLossCounter {
    std::string_view procKey;
    MetricName metric;
};

constexpr auto kTcpLossCounters = std::to_array<TcpLossCounter>({
    {"Tcp:RetransSegs", MetricNames::kTcpRetransmittedSegments},
    {"TcpExt:TCPFastRetrans", MetricNames::kTcpFastRetransmits},
    {"TcpExt:TCPTimeouts", MetricNames::kTcpRetransmitTimeouts},
    {"TcpExt:TCPLostRetransmit", MetricNames::kTcpLostRetransmits},
    {"TcpExt:TCPSackRecovery", MetricNames::kTcpSackRecoveries},
    {"TcpExt:DelayedACKLost", MetricNames::kTcpDelayedAckLost},
    {"TcpExt:ListenOverflows", MetricNames::kTcpListenOverflows},
});

/**
 * Returns parseProcNetstatFile-style output in which every counter holds a different value,
 * starting at `base`, so that a counter wired to the wrong metric cannot go unnoticed. Leaves out
 * `omit` if given.
 */
BSONObj makeNetstat(int64_t base, std::string_view omit = {}) {
    BSONObjBuilder builder;
    for (size_t i = 0; i < kTcpLossCounters.size(); ++i) {
        if (kTcpLossCounters[i].procKey != omit) {
            builder.append(kTcpLossCounters[i].procKey, static_cast<long long>(base + i));
        }
    }
    return builder.obj();
}

class SystemNetworkOtelMetricsTest : public unittest::Test {
protected:
    void setUp() override {
        if (!OtelMetricsCapturer::canReadMetrics()) {
            GTEST_SKIP() << "Skipping test: OTel metrics unavailable on this platform";
        }
    }

    /** Expects the metrics to hold the values of makeNetstat(base). */
    void expectCounters(int64_t base) {
        for (size_t i = 0; i < kTcpLossCounters.size(); ++i) {
            SCOPED_TRACE(kTcpLossCounters[i].metric.getName());
            EXPECT_EQ(base + static_cast<int64_t>(i),
                      _capturer.readInt64Counter(kTcpLossCounters[i].metric));
        }
    }

    OtelMetricsCapturer _capturer;
    SystemNetworkMetrics _metrics;
};

TEST_F(SystemNetworkOtelMetricsTest, FirstUpdateAddsSinceBootValues) {
    ASSERT_OK(_metrics.update(makeNetstat(100)));

    expectCounters(100);
}

TEST_F(SystemNetworkOtelMetricsTest, LaterUpdateAddsOnlyTheIncrease) {
    ASSERT_OK(_metrics.update(makeNetstat(100)));
    ASSERT_OK(_metrics.update(makeNetstat(150)));

    expectCounters(150);
}

TEST_F(SystemNetworkOtelMetricsTest, DecreaseAddsNothingAndBecomesTheNewBaseline) {
    ASSERT_OK(_metrics.update(makeNetstat(150)));
    ASSERT_OK(_metrics.update(makeNetstat(120)));
    expectCounters(150);

    // Only the 10 gained since the reset is added, not the 130 gained since zero.
    ASSERT_OK(_metrics.update(makeNetstat(130)));
    expectCounters(160);
}

TEST_F(SystemNetworkOtelMetricsTest, SampleMissingACounterIsRejectedAndKeepsTheBaseline) {
    ASSERT_OK(_metrics.update(makeNetstat(100)));

    for (const auto& c : kTcpLossCounters) {
        SCOPED_TRACE(std::string{c.procKey});
        ASSERT_EQ(ErrorCodes::NoSuchKey, _metrics.update(makeNetstat(200, c.procKey)));
    }
    expectCounters(100);

    // Only the 50 gained since the last good sample is added, with nothing counted twice.
    ASSERT_OK(_metrics.update(makeNetstat(150)));
    expectCounters(150);
}

}  // namespace
}  // namespace mongo
