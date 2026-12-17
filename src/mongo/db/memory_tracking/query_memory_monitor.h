// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/service_context.h"
#include "mongo/util/duration.h"
#include "mongo/util/modules.h"

#include <cstdint>

namespace mongo {

struct QueryMemoryMonitorActivity {
    bool active;
    Milliseconds activeTime;
};

/**
 * Starts the RSS-sampling monitor. Idempotent. Before launching the background sampling thread it
 * publishes one RSS sample synchronously on the calling thread, so the pressure signal is live
 * immediately rather than only after the first periodic tick.
 *
 * If the PeriodicRunner is not yet installed: callers that may run before it exists (the on-update
 * hook during startup-config application) pass 'ignoreWhenNoPeriodicRunner = true' to no-op and
 * rely on the explicit startup call to start the monitor later. The startup caller leaves it false
 * so a missing runner while enabled trips a tassert.
 */
[[MONGO_MOD_PUBLIC]] void startQueryMemoryRssMonitor(ServiceContext* serviceContext,
                                                     bool ignoreWhenNoPeriodicRunner = false);

/**
 * Stops the RSS-sampling monitor and clears the published RSS sample.
 */
[[MONGO_MOD_PUBLIC]] void stopQueryMemoryRssMonitor(ServiceContext* serviceContext);

/**
 * Latest published RSS sample in bytes (relaxed read). Returns -1 when no sample is published
 * (monitor stopped or not yet primed). Callers must handle the negative value.
 */
[[MONGO_MOD_PUBLIC]] int64_t queryMemoryRssBytes(ServiceContext* serviceContext);

/**
 * Process memory limit in bytes (relaxed read).
 */
[[MONGO_MOD_PUBLIC]] int64_t queryMemoryLimitBytes(ServiceContext* serviceContext);

/**
 * Whether the monitor is running, and its cumulative active time including the current period.
 */
[[MONGO_MOD_PUBLIC]] QueryMemoryMonitorActivity queryMemoryMonitorActivity(
    ServiceContext* serviceContext);

}  // namespace mongo
