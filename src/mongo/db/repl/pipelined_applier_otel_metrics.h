// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/otel/metrics/metrics_counter.h"
#include "mongo/util/modules.h"
#include "mongo/util/timer.h"

#include <chrono>
#include <cstdint>

#include <boost/optional.hpp>

namespace mongo::repl {

/**
 * Owns the OTel metrics for the pipelined oplog applier and provides static functions to update
 * them. The metric names for these instruments are declared in `otel::metrics::MetricNames` with
 * a `kPipelinedApply*` prefix.
 *
 * The instruments are created only when the pipelined oplog applier feature flag is enabled, so
 * these metrics do not appear on nodes that do not run the pipelined applier. Every update helper
 * is a no-op if `initialize()` has not been called.
 */
class [[MONGO_MOD_PUBLIC]] PipelinedApplyOtelMetrics {
    PipelinedApplyOtelMetrics() = delete;

public:
    /**
     * RAII timer that adds the time elapsed since its construction, in microseconds, to a
     * counter when it is destroyed. Created by the `time*Micros()` factories below.
     */
    struct Timer {
        Timer(Timer&& other) noexcept;
        ~Timer();

        Timer& operator=(Timer&&) = delete;

    private:
        friend class PipelinedApplyOtelMetrics;

        explicit Timer(otel::metrics::Counter<int64_t>* counter);

        otel::metrics::Counter<int64_t>* _counter;
        boost::optional<mongo::Timer> _timer;
    };

    /**
     * Creates the pipelined-apply OTel instruments and registers their serverStatus mirrors.
     * Must be called before the global MetricTreeSet is frozen and on the main thread.
     * Subsequent calls have no effect.
     */
    static void initialize();

    /** Records that `n` ops were enqueued onto a worker's queue. */
    static void addOpsQueued(int64_t n);

    /** Records that `n` ops were dispatched (routed) onto worker queues. */
    static void addOpsDispatched(int64_t n);

    /** Records that `n` ops were successfully applied by workers. */
    static void addOpsAppliedByWorkers(int64_t n);

    /** Records that `n` ops were drained. */
    static void addOpsDrained(int64_t n);

    /** Sets the currently-shallowest worker queue depth. */
    static void setQueueDepthMin(int64_t v);

    /** Sets the currently-deepest worker queue depth. */
    static void setQueueDepthMax(int64_t v);

    /** Records that the advancer published a new lastApplied `n` more times. */
    static void addLastAppliedAdvancements(int64_t n);

    /** Records that `n` ops were received from the oplog batcher. */
    static void addOpsReceived(int64_t n);

    /** Records that `n` serialized bytes of received oplog entries were applied successfully. */
    static void addReceivedBytesApplied(int64_t n);

    /** Records the amount of time between a batch's creation and it's publication. */
    static void recordBatchPublishDelta(std::chrono::steady_clock::duration d);

    struct Timers {
        static Timer batcherWaitMicros();

        static Timer dispatchMicros();

        static Timer backpressureMicros();

        static Timer drainMicros();

        static Timer serializedApplyMicros();

        static Timer publishWaitMicros();

        static Timer workerApplyMicros();

        static Timer advancerPublishMicros();

        static Timer advancerMultikeyMicros();
    };
};

}  // namespace mongo::repl
