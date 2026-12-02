// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/otel/metrics/instrumentation/wiredtiger_metrics.h"

#include "mongo/base/status.h"
#include "mongo/logv2/log.h"
#include "mongo/otel/metrics/metric_unit.h"
#include "mongo/otel/metrics/metrics_service.h"
#include "mongo/otel/metrics/otel_metric_name_validation.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/ctype.h"

#include <boost/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kControl

namespace mongo {
namespace {

using otel::metrics::Counter;
using otel::metrics::DynamicMetricNameMaker;
using otel::metrics::Gauge;
using otel::metrics::MetricNames;
using otel::metrics::MetricsService;
using otel::metrics::MetricUnit;

constexpr std::string_view kOtelNamePrefix = "mongodb.serverStatus.wiredTiger.";

/**
 * Keeps the alphanumerics and hyphens of one section of a WiredTiger stat name. Replaces other
 * characters (spaces, parentheses, ...) with a single underscore (unless it results in leading or
 * trailing underscore).
 */
std::string sanitizeSegment(std::string_view section) {
    std::string out;
    bool pendingUnderscore = false;
    for (char c : section) {
        if (ctype::isAlnum(c) || c == '-') {
            if (pendingUnderscore && !out.empty()) {
                out.push_back('_');
            }
            pendingUnderscore = false;
            out.push_back(ctype::toLower(c));
        } else {
            pendingUnderscore = true;
        }
    }
    return out;
}

}  // namespace

std::string wtStatNameToOtelName(std::string_view statName) {
    std::string out{kOtelNamePrefix};
    size_t pos = 0;
    // In theory wiredtiger stat names can have more than one colon.
    while (true) {
        // "cache: bytes read into cache" becomes
        // "cache.bytes_read_into_cache"
        size_t colon = statName.find(':', pos);
        auto segment =
            sanitizeSegment(colon == std::string_view::npos ? statName.substr(pos)
                                                            : statName.substr(pos, colon - pos));
        if (!segment.empty()) {
            if (out.back() != '.') {
                out.push_back('.');
            }
            out += segment;
        }
        if (colon == std::string_view::npos) {
            break;
        }
        pos = colon + 1;
    }
    return out;
}

namespace {

/**
 * Returns the OTel metric name to register 'statName' under, or none if it should not be
 * registered at alle.
 */
boost::optional<std::string> resolveOtelName(std::string_view statName) {
    auto name = wtStatNameToOtelName(statName);
    if (Status s = otel::metrics::validateOtelMetricName(name); !s.isOK()) {
        LOGV2_DEBUG(13501000,
                    2,
                    "Skipping unsupported OTel WiredTiger metric name",
                    "stat"_attr = statName,
                    "error"_attr = s);
        return boost::none;
    }
    return name;
}

}  // namespace

WiredTigerMetrics::WiredTigerMetrics()
    : _collectErrors(MetricsService::instance().createInt64Counter(
          MetricNames::kWiredTigerCollectErrors,
          "Number of times WiredTiger stats reading failed during collection",
          MetricUnit::kCount)),
      _engineNotReadyErrors(MetricsService::instance().createInt64Counter(
          MetricNames::kWiredTigerEngineNotReadyErrors,
          "Number of times the WiredTiger storage engine was not ready in time for collection",
          MetricUnit::kCount)) {}

Counter<int64_t>* WiredTigerMetrics::_createCounter(std::string_view statName) {
    const auto name = resolveOtelName(statName);
    if (!name) {
        return nullptr;
    }
    return &MetricsService::instance().createInt64Counter(
        DynamicMetricNameMaker::make(std::string_view{*name}, dyn_metric_passkey()),
        std::string{statName},
        MetricUnit::kWiredTiger);
}

Gauge<int64_t>* WiredTigerMetrics::_createGauge(std::string_view statName) {
    const auto name = resolveOtelName(statName);
    if (!name) {
        return nullptr;
    }
    return &MetricsService::instance().createInt64Gauge(
        DynamicMetricNameMaker::make(std::string_view{*name}, dyn_metric_passkey()),
        std::string{statName},
        MetricUnit::kWiredTiger);
}

void WiredTigerMetrics::_logUpdateError(std::string_view statName, const DBException& ex) {
    LOGV2_WARNING(13501500,
                  "Failed to update OTel metric for WiredTiger statistic",
                  "stat"_attr = statName,
                  "error"_attr = ex.toStatus());
}

void WiredTigerMetrics::updateCounter(std::string_view statName, int64_t currentValue) {
    std::lock_guard lk(_mutex);
    auto it = _counters.find(statName);
    try {
        if (it == _counters.end()) {
            if (_skipped.contains(statName)) {
                return;
            }

            auto* counter = _createCounter(statName);
            if (!counter) {
                _skipped.emplace(statName);
                LOGV2_DEBUG(
                    13500903, 2, "Skipping update for WiredTiger counter", "stat"_attr = statName);
                return;
            }
            counter->add(currentValue);
            _counters.emplace(statName, CounterEntry{counter, currentValue});
            return;
        }

        auto& entry = it->second;
        if (currentValue <= entry.previousValue) {
            return;
        }
        auto delta = currentValue - entry.previousValue;
        entry.previousValue = currentValue;
        entry.counter->add(delta);
    } catch (const DBException& ex) {
        // Creating the instrument would fail the same way on every later attempt, so stop trying.
        if (it == _counters.end()) {
            _skipped.emplace(statName);
        }
        _logUpdateError(statName, ex);
    }
}

void WiredTigerMetrics::updateGauge(std::string_view statName, int64_t currentValue) {
    std::lock_guard lk(_mutex);
    auto it = _gauges.find(statName);
    try {
        if (it == _gauges.end()) {
            if (_skipped.contains(statName)) {
                return;
            }

            auto* gauge = _createGauge(statName);
            if (!gauge) {
                _skipped.emplace(statName);
                LOGV2_DEBUG(
                    13500902, 2, "Skipping update for WiredTiger gauge", "stat"_attr = statName);
                return;
            }
            it = _gauges.emplace(statName, gauge).first;
        }
        it->second->set(currentValue);
    } catch (const DBException& ex) {
        // Creating the instrument would fail the same way on every later attempt, so stop trying.
        if (it == _gauges.end()) {
            _skipped.emplace(statName);
        }
        _logUpdateError(statName, ex);
    }
}

void WiredTigerMetrics::recordCollectError() {
    _collectErrors.add(1);
}

void WiredTigerMetrics::recordEngineNotReadyError() {
    _engineNotReadyErrors.add(1);
}

}  // namespace mongo
