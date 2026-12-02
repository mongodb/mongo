// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_counter.h"
#include "mongo/otel/metrics/metrics_gauge.h"
#include "mongo/util/modules.h"
#include "mongo/util/string_map.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>

namespace mongo {

class DBException;

/**
 * Translates a WiredTiger statistic name into a valid otel metric name, e.g.
 * "cache: bytes read into cache" becomes
 * "mongodb.serverStatus.wiredTiger.cache.bytes_read_into_cache".
 *
 * Stat names that cannot be translated into a valid otel metric name are remembered and skipped on
 * later cycles.
 */
[[MONGO_MOD_PUBLIC]] std::string wtStatNameToOtelName(std::string_view statName);

/**
 * Lazily creates and owns the OpenTelemetry instruments backing WiredTiger statistics, keyed by the
 * WiredTiger stat name.
 *
 * Updates are thread-safe. They run while WiredTiger statistics are read on background threads
 * (e.g. FTDC and periodic jobs), so exceptions from the OTel API are caught and logged rather than
 * propagated. If the instrument for a stat cannot be created (e.g. its name collides with a metric
 * that has a different definition), the stat is skipped from then on.
 */
class [[MONGO_MOD_PUBLIC]] WiredTigerMetrics {
public:
    WiredTigerMetrics();

    /**
     * Updates an OTel counter metric to reflect the new currentValue. WiredTiger reports counters
     * as a cumulative total, but the OTel counter API expects an increment, so this remembers the
     * previous total and adds the difference. A reading lower than the previous total (e.g. from a
     * concurrent reader that read WiredTiger earlier but reported later) is ignored.
     */
    void updateCounter(std::string_view statName, int64_t currentValue);

    /**
     * Updates an OTel gauge metric to reflect the new currentValue. Gauges represent point-in-time
     * values.
     */
    void updateGauge(std::string_view statName, int64_t currentValue);

    /**
     * Records that WiredTiger statistics could not be read from the connection.
     */
    void recordCollectError();

    /**
     * Records that WiredTiger was not ready to have its statistics read (e.g. during startup or
     * shutdown).
     */
    void recordEngineNotReadyError();

private:
    static otel::metrics::DynamicMetricNameMaker::Passkey dyn_metric_passkey() {
        return {};
    }

    struct CounterEntry {
        otel::metrics::Counter<int64_t>* counter;
        // The highest cumulative total WiredTiger has reported for this stat.
        int64_t previousValue;
    };

    otel::metrics::Counter<int64_t>* _createCounter(std::string_view statName);
    otel::metrics::Gauge<int64_t>* _createGauge(std::string_view statName);

    void _logUpdateError(std::string_view statName, const DBException& ex);

    // Error-handling metrics, recorded by the server rather than read from WiredTiger.
    otel::metrics::Counter<int64_t>& _collectErrors;
    otel::metrics::Counter<int64_t>& _engineNotReadyErrors;

    // Guards the members below.
    std::mutex _mutex;
    StringMap<CounterEntry> _counters;
    StringMap<otel::metrics::Gauge<int64_t>*> _gauges;
    StringSet _skipped;
};

}  // namespace mongo
