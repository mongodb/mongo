// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/memory_tracking/query_memory_monitor.h"

#include "mongo/db/client.h"
// For sweepQueuedOperationsForMemoryPressure.
#include "mongo/db/memory_tracking/query_memory_load_shedding.h"
#include "mongo/db/memory_tracking/query_memory_monitor_gen.h"
#include "mongo/platform/atomic_word.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/decorable.h"
#include "mongo/util/periodic_runner.h"
#include "mongo/util/processinfo.h"

#include <algorithm>
#include <memory>
#include <mutex>
#include <utility>

#include <boost/optional.hpp>

namespace mongo {
namespace {

// Process-wide monitor state, published by the RSS monitor and read at query checkpoints.
struct QueryMemoryMonitorState {
    // Read on every interrupt check; written rarely (rssBytes by the monitor ~10x/s, memLimitBytes
    // once). Kept together as read-mostly data.
    AtomicWord<int64_t> rssBytes{-1};  // -1: monitor has not published a sample yet (no signal).
    AtomicWord<int64_t> memLimitBytes{0};
};
const auto getMonitorState = ServiceContext::declareDecoration<QueryMemoryMonitorState>();

// Holds the periodic monitor job for the lifetime of the ServiceContext.
struct QueryMemoryRssMonitorHolder {
    std::mutex mutex;
    std::shared_ptr<PeriodicJobAnchor> anchor;
    // Start time of the current active period, or none while inactive.
    boost::optional<Date_t> activeSince;
    // Total duration of completed active periods.
    Milliseconds completedActiveTime{0};
};
const auto getMonitorHolder = ServiceContext::declareDecoration<QueryMemoryRssMonitorHolder>();

const ConstructorActionRegistererType<ServiceContext> onServiceContextCreate{
    "InitQueryMemoryMonitor", [](ServiceContext* ctx) {
        getMonitorState(ctx).memLimitBytes.store(
            static_cast<int64_t>(ProcessInfo::getMemSizeBytes()));
    }};

// Duration of the current active period, clamped so a wall-clock step back can't shrink the total.
Milliseconds currentActiveTime(ServiceContext* serviceContext,
                               const QueryMemoryRssMonitorHolder& holder) {
    return std::max(Milliseconds{0},
                    serviceContext->getFastClockSource()->now() - *holder.activeSince);
}

// Samples the process RSS once and publishes it as the current signal.
void publishRssSample(ServiceContext* serviceContext) {
    const int64_t rssBytes = static_cast<int64_t>(ProcessInfo{}.getResidentSize()) * 1024 * 1024;
    getMonitorState(serviceContext).rssBytes.store(rssBytes);
}

// Requires holder.mutex.
void startMonitorLocked(ServiceContext* serviceContext,
                        QueryMemoryRssMonitorHolder& holder,
                        bool ignoreWhenNoPeriodicRunner) {
    if (holder.anchor) {
        return;
    }
    auto runner = serviceContext->getPeriodicRunner();
    if (!runner) {
        // A missing runner while enabled is a startup-ordering bug (see
        // startQueryMemoryRssMonitor's header).
        tassert(13033301,
                "query-memory RSS monitor requested but no PeriodicRunner is available",
                ignoreWhenNoPeriodicRunner);
        return;
    }
    // Publish a fresh sample immediately so a (re)enable does not evaluate against a stale or
    // absent signal before the first periodic tick.
    publishRssSample(serviceContext);
    // Define and start the monitor job.
    PeriodicRunner::PeriodicJob job(
        "queryMemoryRssMonitor",
        [](Client* client) {
            publishRssSample(client->getServiceContext());
            sweepQueuedOperationsForMemoryPressure(client->getServiceContext(), client->getPrng());
        },
        Milliseconds(gQueryMemoryRssMonitorIntervalMillis.load()),
        /*isKillableByStepdown=*/false);
    holder.anchor = std::make_shared<PeriodicJobAnchor>(runner->makeJob(std::move(job)));
    holder.anchor->start();
    holder.activeSince = serviceContext->getFastClockSource()->now();
}

// Requires holder.mutex. Holds it across anchor->stop() so the rssBytes reset cannot erase a sample
// a concurrent start publishes. The job never takes the mutex, so this cannot deadlock. Trade-off:
// serverStatus takes the same mutex and can wait one sampler tick during a runtime disable.
void stopMonitorLocked(ServiceContext* serviceContext, QueryMemoryRssMonitorHolder& holder) {
    auto anchor = std::exchange(holder.anchor, nullptr);
    if (holder.activeSince) {
        holder.completedActiveTime += currentActiveTime(serviceContext, holder);
        holder.activeSince = boost::none;
    }
    if (anchor) {
        anchor->stop();
    }
    // Must follow stop(): the sampler may publish until it has quiesced. Clearing avoids shedding
    // on a stale reading after a re-enable.
    getMonitorState(serviceContext).rssBytes.store(-1);
}

}  // namespace

int64_t queryMemoryRssBytes(ServiceContext* serviceContext) {
    return getMonitorState(serviceContext).rssBytes.loadRelaxed();
}

int64_t queryMemoryLimitBytes(ServiceContext* serviceContext) {
    return getMonitorState(serviceContext).memLimitBytes.loadRelaxed();
}

QueryMemoryMonitorActivity queryMemoryMonitorActivity(ServiceContext* serviceContext) {
    auto& holder = getMonitorHolder(serviceContext);
    std::lock_guard lk(holder.mutex);
    QueryMemoryMonitorActivity activity{holder.activeSince.has_value(), holder.completedActiveTime};
    if (activity.active) {
        activity.activeTime += currentActiveTime(serviceContext, holder);
    }
    return activity;
}

void startQueryMemoryRssMonitor(ServiceContext* serviceContext, bool ignoreWhenNoPeriodicRunner) {
    auto& holder = getMonitorHolder(serviceContext);
    std::lock_guard lk(holder.mutex);
    startMonitorLocked(serviceContext, holder, ignoreWhenNoPeriodicRunner);
}

void stopQueryMemoryRssMonitor(ServiceContext* serviceContext) {
    auto& holder = getMonitorHolder(serviceContext);
    std::lock_guard lk(holder.mutex);
    stopMonitorLocked(serviceContext, holder);
}

}  // namespace mongo
