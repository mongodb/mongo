// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/repl/pipelined_applier_otel_metrics.h"

#include "mongo/base/init.h"  // IWYU pragma: keep
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metric_unit.h"
#include "mongo/otel/metrics/metrics_counter.h"
#include "mongo/otel/metrics/metrics_gauge.h"
#include "mongo/otel/metrics/metrics_histogram.h"
#include "mongo/otel/metrics/metrics_service.h"
#include "mongo/otel/metrics/server_status_options.h"
#include "mongo/util/duration.h"
#include "mongo/util/static_immortal.h"
#include "mongo/util/timer.h"

#include <utility>

#include <boost/optional.hpp>

namespace mongo::repl {
namespace {

using otel::metrics::Counter;
using otel::metrics::Gauge;
using otel::metrics::Histogram;
using otel::metrics::MetricNames;
using otel::metrics::MetricsService;
using otel::metrics::MetricUnit;
using otel::metrics::ServerStatusOptions;

// Bundles the OTel instruments and their serverStatus mirrors for the pipelined oplog applier.
// The bundle is initialized when pipelined-apply metrics are registered, only if the pipelined
// oplog applier feature flag is enabled. This keeps them from appearing on nodes that do not
// run the pipelined applier.
struct PipelinedApplyOtelMetricHandles {
    Counter<int64_t>& opsQueued = MetricsService::instance().createInt64Counter(
        MetricNames::kPipelinedApplyOpsQueued,
        "Number of ops queued using POA",
        MetricUnit::kOperations,
        {.serverStatusOptions =
             ServerStatusOptions{.dottedPath = "repl.pipelinedApply.opsQueued"}});

    Counter<int64_t>& opsDispatched = MetricsService::instance().createInt64Counter(
        MetricNames::kPipelinedApplyOpsDispatched,
        "Number of ops dispatched using POA",
        MetricUnit::kOperations,
        {.serverStatusOptions =
             ServerStatusOptions{.dottedPath = "repl.pipelinedApply.opsDispatched"}});

    Counter<int64_t>& opsAppliedByWorkers = MetricsService::instance().createInt64Counter(
        MetricNames::kPipelinedApplyOpsAppliedByWorkers,
        "Number of ops applied by workers using POA",
        MetricUnit::kOperations,
        {.serverStatusOptions =
             ServerStatusOptions{.dottedPath = "repl.pipelinedApply.opsAppliedByWorkers"}});

    Counter<int64_t>& opsDrained = MetricsService::instance().createInt64Counter(
        MetricNames::kPipelinedApplyOpsDrained,
        "Number of ops drained using POA",
        MetricUnit::kOperations,
        {.serverStatusOptions =
             ServerStatusOptions{.dottedPath = "repl.pipelinedApply.opsDrained"}});

    Gauge<int64_t>& queueDepthMin = MetricsService::instance().createInt64Gauge(
        MetricNames::kPipelinedApplyQueueDepthMin,
        "Depth of the currently-shallowest worker queue",
        MetricUnit::kCount,
        {.serverStatusOptions =
             ServerStatusOptions{.dottedPath = "repl.pipelinedApply.queueDepthMin"}});

    Gauge<int64_t>& queueDepthMax = MetricsService::instance().createInt64Gauge(
        MetricNames::kPipelinedApplyQueueDepthMax,
        "Depth of the currently-deepest worker queue",
        MetricUnit::kCount,
        {.serverStatusOptions =
             ServerStatusOptions{.dottedPath = "repl.pipelinedApply.queueDepthMax"}});

    Counter<int64_t>& lastAppliedAdvancements = MetricsService::instance().createInt64Counter(
        MetricNames::kPipelinedApplyLastAppliedAdvancements,
        "Times the advancer published a new lastApplied. Analogous to repl.apply.batches.num, but "
        "only counts successfully published batches.",
        MetricUnit::kCount,
        {.serverStatusOptions =
             ServerStatusOptions{.dottedPath = "repl.pipelinedApply.lastAppliedAdvancements"}});

    Counter<int64_t>& opsReceived = MetricsService::instance().createInt64Counter(
        MetricNames::kPipelinedApplyOpsReceived,
        "Number of ops received from the oplog batcher using POA, before routing. Analogous to "
        "repl.apply.batchSize.",
        MetricUnit::kOperations,
        {.serverStatusOptions =
             ServerStatusOptions{.dottedPath = "repl.pipelinedApply.opsReceived"}});

    Counter<int64_t>& receivedBytesApplied = MetricsService::instance().createInt64Counter(
        MetricNames::kPipelinedApplyReceivedBytesApplied,
        "Cumulative bytes of received oplog entries applied using POA, excluding derived ops, "
        "before routing. Analogous to repl.apply.bytes.",
        MetricUnit::kBytes,
        {.serverStatusOptions =
             ServerStatusOptions{.dottedPath = "repl.pipelinedApply.receivedBytesApplied"}});

    Histogram<int64_t>& batchPublishMicros = MetricsService::instance().createInt64Histogram(
        MetricNames::kPipelinedApplyBatchPublishMicros,
        "Delta between the time of a batch's publication and its construction",
        MetricUnit::kMicroseconds,
        {.serverStatusOptions =
             ServerStatusOptions{.dottedPath = "repl.pipelinedApply.batchPublishMicros"}});

    Counter<int64_t>& batcherWaitMicros = MetricsService::instance().createInt64Counter(
        MetricNames::kPipelinedApplyBatcherWaitMicros,
        "Time the dispatcher spent waiting on the oplog batcher",
        MetricUnit::kMicroseconds,
        {.serverStatusOptions =
             ServerStatusOptions{.dottedPath = "repl.pipelinedApply.batcherWaitMicros"}});

    Counter<int64_t>& dispatchMicros = MetricsService::instance().createInt64Counter(
        MetricNames::kPipelinedApplyDispatchMicros,
        "Time the dispatcher spent routing and registering batches onto worker queues",
        MetricUnit::kMicroseconds,
        {.serverStatusOptions =
             ServerStatusOptions{.dottedPath = "repl.pipelinedApply.dispatchMicros"}});

    Counter<int64_t>& backpressureMicros = MetricsService::instance().createInt64Counter(
        MetricNames::kPipelinedApplyBackpressureMicros,
        "Time the dispatcher spent blocked on the inflight batch or byte caps",
        MetricUnit::kMicroseconds,
        {.serverStatusOptions =
             ServerStatusOptions{.dottedPath = "repl.pipelinedApply.backpressureMicros"}});

    Counter<int64_t>& drainMicros = MetricsService::instance().createInt64Counter(
        MetricNames::kPipelinedApplyDrainMicros,
        "Time the dispatcher spent draining workers and the advancer",
        MetricUnit::kMicroseconds,
        {.serverStatusOptions =
             ServerStatusOptions{.dottedPath = "repl.pipelinedApply.drainMicros"}});

    Counter<int64_t>& serializedApplyMicros = MetricsService::instance().createInt64Counter(
        MetricNames::kPipelinedApplySerializedApplyMicros,
        "Time the dispatcher spent dispatching serialized batches to the workers, from the drain "
        "before each batch to the drain after it. Includes drainMicros and dispatchMicros, "
        "but excludes backpressureMicros",
        MetricUnit::kMicroseconds,
        {.serverStatusOptions =
             ServerStatusOptions{.dottedPath = "repl.pipelinedApply.serializedApplyMicros"}});

    Counter<int64_t>& publishWaitMicros = MetricsService::instance().createInt64Counter(
        MetricNames::kPipelinedApplyPublishWaitMicros,
        "Time the advancer spent waiting for a completed batch to publish",
        MetricUnit::kMicroseconds,
        {.serverStatusOptions =
             ServerStatusOptions{.dottedPath = "repl.pipelinedApply.publishWaitMicros"}});

    Counter<int64_t>& workerApplyMicros = MetricsService::instance().createInt64Counter(
        MetricNames::kPipelinedApplyWorkerApplyMicros,
        "Time workers spent applying work items, summed across workers (can exceed wall-clock "
        "time)",
        MetricUnit::kMicroseconds,
        {.serverStatusOptions =
             ServerStatusOptions{.dottedPath = "repl.pipelinedApply.workerApplyMicros"}});

    Counter<int64_t>& advancerPublishMicros = MetricsService::instance().createInt64Counter(
        MetricNames::kPipelinedApplyAdvancerPublishMicros,
        "Time the advancer spent publishing lastApplied. Overlaps drainMicros and "
        "serializedApplyMicros",
        MetricUnit::kMicroseconds,
        {.serverStatusOptions =
             ServerStatusOptions{.dottedPath = "repl.pipelinedApply.advancerPublishMicros"}});

    Counter<int64_t>& advancerMultikeyMicros = MetricsService::instance().createInt64Counter(
        MetricNames::kPipelinedApplyAdvancerMultikeyMicros,
        "Time the advancer spent flushing deferred multikey writes",
        MetricUnit::kMicroseconds,
        {.serverStatusOptions =
             ServerStatusOptions{.dottedPath = "repl.pipelinedApply.advancerMultikeyMicros"}});
};

// Exists only when the pipelined oplog applier feature flag is enabled.
inline boost::optional<PipelinedApplyOtelMetricHandles>& MetricHandles() {
    static StaticImmortal<boost::optional<PipelinedApplyOtelMetricHandles>> handles;
    return *handles;
}

MONGO_INITIALIZER_GENERAL(RegisterPipelinedApplyOtelMetrics,
                          ("EndStartupOptionHandling"),
                          ("default"))
(InitializerContext*) {
    if (gFeatureFlagPipelinedOplogApplier.isEnabled())
        PipelinedApplyOtelMetrics::initialize();
}

}  // namespace

void PipelinedApplyOtelMetrics::initialize() {
    if (!MetricHandles())
        MetricHandles().emplace();
}

void PipelinedApplyOtelMetrics::addOpsQueued(int64_t n) {
    if (!MetricHandles())
        return;
    MetricHandles()->opsQueued.add(n);
}

void PipelinedApplyOtelMetrics::addOpsDispatched(int64_t n) {
    if (!MetricHandles())
        return;
    MetricHandles()->opsDispatched.add(n);
}

void PipelinedApplyOtelMetrics::addOpsAppliedByWorkers(int64_t n) {
    if (!MetricHandles())
        return;
    MetricHandles()->opsAppliedByWorkers.add(n);
}

void PipelinedApplyOtelMetrics::addOpsDrained(int64_t n) {
    if (!MetricHandles())
        return;
    MetricHandles()->opsDrained.add(n);
}

void PipelinedApplyOtelMetrics::setQueueDepthMin(int64_t v) {
    if (!MetricHandles())
        return;
    MetricHandles()->queueDepthMin.set(v);
}

void PipelinedApplyOtelMetrics::setQueueDepthMax(int64_t v) {
    if (!MetricHandles())
        return;
    MetricHandles()->queueDepthMax.set(v);
}

void PipelinedApplyOtelMetrics::addLastAppliedAdvancements(int64_t n) {
    if (!MetricHandles())
        return;
    MetricHandles()->lastAppliedAdvancements.add(n);
}

void PipelinedApplyOtelMetrics::addOpsReceived(int64_t n) {
    if (!MetricHandles())
        return;
    MetricHandles()->opsReceived.add(n);
}

void PipelinedApplyOtelMetrics::addReceivedBytesApplied(int64_t n) {
    if (!MetricHandles())
        return;
    MetricHandles()->receivedBytesApplied.add(n);
}

void PipelinedApplyOtelMetrics::recordBatchPublishDelta(std::chrono::steady_clock::duration d) {
    if (!MetricHandles())
        return;
    MetricHandles()->batchPublishMicros.record(durationCount<Microseconds>(d));
}

PipelinedApplyOtelMetrics::Timer::Timer(Timer&& other) noexcept
    : _counter(std::exchange(other._counter, nullptr)), _timer(std::move(other._timer)) {}

PipelinedApplyOtelMetrics::Timer::~Timer() {
    if (_counter) {
        _counter->add(_timer->micros());
    }
}

// The clock is only read when the counter exists, so a disabled applier pays nothing.
PipelinedApplyOtelMetrics::Timer::Timer(otel::metrics::Counter<int64_t>* counter)
    : _counter(counter) {
    if (_counter) {
        _timer.emplace();
    }
}

PipelinedApplyOtelMetrics::Timer PipelinedApplyOtelMetrics::Timers::batcherWaitMicros() {
    return Timer(MetricHandles() ? &MetricHandles()->batcherWaitMicros : nullptr);
}

PipelinedApplyOtelMetrics::Timer PipelinedApplyOtelMetrics::Timers::dispatchMicros() {
    return Timer(MetricHandles() ? &MetricHandles()->dispatchMicros : nullptr);
}

PipelinedApplyOtelMetrics::Timer PipelinedApplyOtelMetrics::Timers::backpressureMicros() {
    return Timer(MetricHandles() ? &MetricHandles()->backpressureMicros : nullptr);
}

PipelinedApplyOtelMetrics::Timer PipelinedApplyOtelMetrics::Timers::drainMicros() {
    return Timer(MetricHandles() ? &MetricHandles()->drainMicros : nullptr);
}

PipelinedApplyOtelMetrics::Timer PipelinedApplyOtelMetrics::Timers::serializedApplyMicros() {
    return Timer(MetricHandles() ? &MetricHandles()->serializedApplyMicros : nullptr);
}

PipelinedApplyOtelMetrics::Timer PipelinedApplyOtelMetrics::Timers::publishWaitMicros() {
    return Timer(MetricHandles() ? &MetricHandles()->publishWaitMicros : nullptr);
}

PipelinedApplyOtelMetrics::Timer PipelinedApplyOtelMetrics::Timers::workerApplyMicros() {
    return Timer(MetricHandles() ? &MetricHandles()->workerApplyMicros : nullptr);
}

PipelinedApplyOtelMetrics::Timer PipelinedApplyOtelMetrics::Timers::advancerPublishMicros() {
    return Timer(MetricHandles() ? &MetricHandles()->advancerPublishMicros : nullptr);
}

PipelinedApplyOtelMetrics::Timer PipelinedApplyOtelMetrics::Timers::advancerMultikeyMicros() {
    return Timer(MetricHandles() ? &MetricHandles()->advancerMultikeyMicros : nullptr);
}

}  // namespace mongo::repl
