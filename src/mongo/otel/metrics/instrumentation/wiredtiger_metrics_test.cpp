// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/otel/metrics/instrumentation/wiredtiger_metrics.h"

#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/otel/metrics/otel_metric_name_validation.h"
#include "mongo/stdx/thread.h"
#include "mongo/unittest/unittest.h"

#include <string>
#include <string_view>
#include <vector>

namespace mongo {
namespace {

using otel::metrics::DynamicMetricNameMaker;
using otel::metrics::DynamicMetricNameTestPasskeyMaker;
using otel::metrics::MetricNames;
using otel::metrics::OtelMetricsCapturer;

class WiredTigerMetricsTest : public unittest::Test {
protected:
    void setUp() override {
        if (!OtelMetricsCapturer::canReadMetrics()) {
            GTEST_SKIP() << "Skipping test: OTel metrics unavailable on this platform";
        }
    }

    int64_t readCounter(const std::string& statName) {
        auto name = wtStatNameToOtelName(statName);
        return _capturer.readInt64Counter(DynamicMetricNameMaker::make(
            std::string_view{name}, DynamicMetricNameTestPasskeyMaker::make()));
    }

    int64_t readGauge(const std::string& statName) {
        auto name = wtStatNameToOtelName(statName);
        return _capturer.readInt64Gauge(DynamicMetricNameMaker::make(
            std::string_view{name}, DynamicMetricNameTestPasskeyMaker::make()));
    }

    OtelMetricsCapturer _capturer;
    WiredTigerMetrics _registry;
};

TEST(WtStatNameTranslationTest, TranslatesSectionsAndSeparators) {
    ASSERT_EQ(wtStatNameToOtelName("cache: bytes read into cache"),
              "mongodb.serverStatus.wiredTiger.cache.bytes_read_into_cache");
    ASSERT_EQ(wtStatNameToOtelName("data-handle: connection data handles currently active"),
              "mongodb.serverStatus.wiredTiger.data-handle.connection_data_handles_currently_"
              "active");
    // Punctuation is dropped rather than turned into an extra underscore.
    ASSERT_EQ(wtStatNameToOtelName("checkpoint: most recent time (msecs)"),
              "mongodb.serverStatus.wiredTiger.checkpoint.most_recent_time_msecs");
    ASSERT_EQ(wtStatNameToOtelName("bytes read into cache"),
              "mongodb.serverStatus.wiredTiger.bytes_read_into_cache");
}
TEST_F(WiredTigerMetricsTest, CounterReportsDeltaBetweenReadings) {
    const std::string stat = "test-metric: counter reports deltas";

    // updateCounter needs to calculate it's own delta for otel. We need to ensure that the deltas
    // are being added as expected.
    _registry.updateCounter(stat, 1000);
    ASSERT_EQ(readCounter(stat), 1000);
    // delta: 500
    _registry.updateCounter(stat, 1500);
    ASSERT_EQ(readCounter(stat), 1500);
    // A stat that did not move reports no increase.
    _registry.updateCounter(stat, 1500);
    ASSERT_EQ(readCounter(stat), 1500);
    // delta: 300
    _registry.updateCounter(stat, 1800);
    ASSERT_EQ(readCounter(stat), 1800);
}

TEST_F(WiredTigerMetricsTest, StaleCounterReadingIsIgnored) {
    const std::string stat = "test-metric: stale reading ignored";

    _registry.updateCounter(stat, 1000);
    ASSERT_EQ(readCounter(stat), 1000);
    _registry.updateCounter(stat, 1500);
    ASSERT_EQ(readCounter(stat), 1500);
    // A concurrent reader that read WiredTiger earlier reports an older total. It neither
    // decreases the counter nor causes the next delta to be counted twice.
    ASSERT_DOES_NOT_THROW(_registry.updateCounter(stat, 1200));
    ASSERT_EQ(readCounter(stat), 1500);
    _registry.updateCounter(stat, 1600);
    ASSERT_EQ(readCounter(stat), 1600);
}

TEST_F(WiredTigerMetricsTest, GaugeReportsLatestReading) {
    const std::string stat = "test-metric: gauge reports latest reading";

    _registry.updateGauge(stat, 1000);
    ASSERT_EQ(readGauge(stat), 1000);

    _registry.updateGauge(stat, 300);
    ASSERT_EQ(readGauge(stat), 300);
}

TEST_F(WiredTigerMetricsTest, UntranslatableStatsAreSkipped) {
    // Neither call should throw; the stat is dropped on the first attempt and never retried.
    _registry.updateCounter("(...)", 10);
    _registry.updateCounter("(...)", 20);
    _registry.updateGauge("cache: 64KB pages", 30);
    _registry.updateGauge("cache: 64KB pages", 40);
}

TEST_F(WiredTigerMetricsTest, NameCollisionIsSkipped) {
    // Both stats translate to the same OTel name, but the instrument description is the stat name,
    // so the second one collides with a metric that has a different definition.
    const std::string stat = "test-metric: name collision";
    const std::string collidingStat = "test-metric: name (collision)";
    ASSERT_EQ(wtStatNameToOtelName(stat), wtStatNameToOtelName(collidingStat));

    _registry.updateCounter(stat, 5);
    ASSERT_DOES_NOT_THROW(_registry.updateCounter(collidingStat, 7));

    // The colliding stat is not retried, and the original metric keeps being updated.
    _registry.updateCounter(collidingStat, 9);
    _registry.updateCounter(stat, 6);
    ASSERT_EQ(readCounter(stat), 6);
}

TEST_F(WiredTigerMetricsTest, TypeMismatchIsSkipped) {
    const std::string stat = "test-metric: type mismatch";

    _registry.updateCounter(stat, 5);
    ASSERT_DOES_NOT_THROW(_registry.updateGauge(stat, 7));

    // The gauge is not retried, and the counter that was created keeps being updated.
    _registry.updateGauge(stat, 7);
    _registry.updateCounter(stat, 6);
    ASSERT_EQ(readCounter(stat), 6);
}

TEST_F(WiredTigerMetricsTest, ConcurrentUpdatesReportTheHighestTotal) {
    const std::string stat = "test-metric: concurrent updates";
    constexpr int kThreads = 8;
    constexpr int kUpdatesPerThread = 1000;

    _registry.updateCounter(stat, 0);
    // Each thread reports a rising total, interleaved with the others. The counter must end up at
    // the highest total seen, regardless of the order the readings arrive in.
    std::vector<stdx::thread> threads;
    for (int i = 0; i < kThreads; ++i) {
        threads.emplace_back([&, i] {
            for (int j = 1; j <= kUpdatesPerThread; ++j) {
                _registry.updateCounter(stat, j * kThreads - i);
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }

    ASSERT_EQ(readCounter(stat), kThreads * kUpdatesPerThread);
}

}  // namespace
}  // namespace mongo
