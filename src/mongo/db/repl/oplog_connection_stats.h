// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/util/modules.h"
#include "mongo/util/tick_source.h"

#include <mutex>

#include <boost/optional.hpp>

namespace mongo::repl {

/**
 * Tracks one oplog fetching connection and records the length of a disconnection.
 *
 * Each owner of an oplog connection has its own tracker; all trackers report to the same
 * process-wide OTel metrics.
 */
class [[MONGO_MOD_PUBLIC]] OplogDroppedConnectionTracker {
public:
    explicit OplogDroppedConnectionTracker(TickSource* tickSource) : _tickSource(tickSource) {}

    /**
     * Starts the clock to measure disconnection time.
     */
    void connectionLost();

    /**
     * Records any elapsed disconnected time and stops the clock. No-op if the clock is stopped.
     */
    void stopClock();

    /**
     * Records elapsed disconnected time if the clock is running.
     */
    void accrue();

private:
    TickSource* const _tickSource;

    mutable std::mutex _mutex;

    // Tick at which time was last accrued; boost::none means the clock is stopped.
    boost::optional<TickSource::Tick> _lastAccruedAt;
};
}  // namespace mongo::repl
