// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/repl/oplog_connection_stats.h"

#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_service.h"
#include "mongo/otel/metrics/server_status_options.h"
#include "mongo/util/duration.h"

namespace mongo::repl {
namespace {

using otel::metrics::MetricNames;
using otel::metrics::MetricsService;
using otel::metrics::MetricUnit;
using otel::metrics::ServerStatusOptions;

auto& resetsMetric = MetricsService::instance().createInt64Counter(
    MetricNames::kReplNetworkOplogConnectionResets,
    "Number of times a working oplog fetching connection to a sync source was lost.",
    MetricUnit::kEvents,
    {.serverStatusOptions =
         ServerStatusOptions({.dottedPath = "repl.network.oplogConnectionResets"})});

auto& disconnectedMillisMetric = MetricsService::instance().createInt64Counter(
    MetricNames::kReplNetworkOplogConnectionDisconnectedMillis,
    "Total time spent trying to sync without a working oplog fetching connection, from losing a "
    "working connection until a fetcher has one again or the node stops fetching.",
    MetricUnit::kMilliseconds,
    {.serverStatusOptions =
         ServerStatusOptions({.dottedPath = "repl.network.oplogConnectionDisconnectedMillis"})});

void addDisconnectedTime(TickSource* tickSource, TickSource::Tick from, TickSource::Tick to) {
    disconnectedMillisMetric.add(
        durationCount<Milliseconds>(tickSource->ticksTo<Milliseconds>(to)) -
        durationCount<Milliseconds>(tickSource->ticksTo<Milliseconds>(from)));
}

}  // namespace

void OplogDroppedConnectionTracker::connectionLost() {
    std::lock_guard lk(_mutex);
    const auto now = _tickSource->getTicks();
    if (_lastAccruedAt) {
        addDisconnectedTime(_tickSource, *_lastAccruedAt, now);
    } else {
        resetsMetric.add(1);
    }
    _lastAccruedAt = now;
}

void OplogDroppedConnectionTracker::stopClock() {
    std::lock_guard lk(_mutex);
    if (!_lastAccruedAt) {
        return;
    }
    addDisconnectedTime(_tickSource, *_lastAccruedAt, _tickSource->getTicks());
    _lastAccruedAt = boost::none;
}

void OplogDroppedConnectionTracker::accrue() {
    std::lock_guard lk(_mutex);
    if (!_lastAccruedAt) {
        return;
    }
    const auto now = _tickSource->getTicks();
    addDisconnectedTime(_tickSource, *_lastAccruedAt, now);
    _lastAccruedAt = now;
}

}  // namespace mongo::repl
