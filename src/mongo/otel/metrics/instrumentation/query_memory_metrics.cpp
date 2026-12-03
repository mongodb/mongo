// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/status.h"
#include "mongo/db/query/query_knob_descriptors_execution.h"
#include "mongo/db/query/query_knob_expressions.h"
#include "mongo/db/query/query_knobs/query_knob_change_notifier.h"
#include "mongo/db/service_context.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metric_unit.h"
#include "mongo/otel/metrics/metrics_gauge.h"
#include "mongo/otel/metrics/metrics_service.h"
#include "mongo/otel/metrics/server_status_options.h"
#include "mongo/platform/atomic.h"

#include <variant>

namespace mongo {
namespace {

using otel::metrics::Gauge;
using otel::metrics::MetricNames;
using otel::metrics::MetricsService;
using otel::metrics::MetricUnit;
using otel::metrics::ServerStatusOptions;

// Current configured value of the internalQueryMaxMemoryUsageBytesPerOperation server parameter,
// the operation-wide cap on memory-tracked query stages. This is a single metric exposed on two
// surfaces: the `serverStatusOptions` below publishes it in serverStatus as
// `metrics.query.configuredMaxMemoryUsageBytesPerOperation`, and the same value is exported over
// OpenTelemetry.
//
// Registered at static-initialization time, matching the other memory-tracking metrics in
// memory_usage_tracker.cpp. This registration MUST happen before the MetricTreeSet is frozen during
// startup (see globalMetricTreeSet().freeze() in mongod_main.cpp): specifying `serverStatusOptions`
// adds an entry to the MetricTreeSet, and adding one after the freeze crashes the server.
Gauge<int64_t>& gConfiguredMaxMemoryUsageBytesPerOperation =
    MetricsService::instance().createInt64Gauge(
        MetricNames::kQueryConfiguredMaxMemoryUsageBytesPerOperation,
        "Current configured value of the internalQueryMaxMemoryUsageBytesPerOperation server "
        "parameter, the operation-wide cap on memory-tracked query stages",
        MetricUnit::kBytes,
        {.serverStatusOptions =
             ServerStatusOptions{.dottedPath = "query.configuredMaxMemoryUsageBytesPerOperation",
                                 .role = ClusterRole::None}});

// TODO SERVER-140540: Remove this atomic, publishConfiguredMaxMemoryUsageBytesPerOperation() and
// the ServiceContext republish action below once MetricsService::initialize() no longer resets
// gauges that were already set.
Atomic<long long> gLastConfiguredMaxMemoryUsageBytesPerOperation{
    defaultInternalQueryMaxMemoryUsageBytesPerOperation()};

void publishConfiguredMaxMemoryUsageBytesPerOperation(long long value) {
    gLastConfiguredMaxMemoryUsageBytesPerOperation.store(value);
    gConfiguredMaxMemoryUsageBytesPerOperation.set(value);
}

}  // namespace

REGISTER_QUERY_KNOBS_LISTENER(
    ConfiguredMaxMemoryUsageBytesPerOperationMetricUpdater, ([](const QueryKnobChange& change) {
        if (change.id == query_knobs::kMaxMemoryUsageBytesPerOperation.id) {
            publishConfiguredMaxMemoryUsageBytesPerOperation(std::get<long long>(change.newValue));
        }
        return Status::OK();
    }))

namespace {

// With an exporter configured, otel::metrics::initialize() resets every gauge to 0 after global
// initializers have run, wiping the default and any startup --setParameter value the listener
// published. The ServiceContext is constructed after that, so republish from here.
ServiceContext::ConstructorActionRegisterer
    republishConfiguredMaxMemoryUsageBytesPerOperationMetric{
        "RepublishConfiguredMaxMemoryUsageBytesPerOperationMetric", [](ServiceContext*) {
            gConfiguredMaxMemoryUsageBytesPerOperation.set(
                gLastConfiguredMaxMemoryUsageBytesPerOperation.load());
        }};

}  // namespace
}  // namespace mongo
