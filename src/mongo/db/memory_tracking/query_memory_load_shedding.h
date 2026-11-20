// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/service_context.h"
#include "mongo/platform/atomic_word.h"
#include "mongo/platform/random.h"
#include "mongo/util/duration.h"
#include "mongo/util/modules.h"

#include <cstdint>

#include <boost/optional.hpp>

namespace mongo {

/**
 * Probabilistic query-memory load shedding, driven by process RSS. No per-operation
 * reservation/accounting: the decision is made at check-for-interrupt points from the latest RSS
 * sample and the operation's own tracked memory. See README.query_memory_load_shedding.md.
 */

/**
 * Starts the RSS-sampling monitor iff load shedding is enabled. Idempotent; a no-op when disabled
 * or on a router. Before launching the background sampling thread it publishes one RSS sample
 * synchronously on the calling thread, so the pressure signal is live immediately rather than only
 * after the first periodic tick.
 *
 * If the PeriodicRunner is not yet installed: callers that may run before it exists (the on-update
 * hook during startup-config application) pass 'ignoreWhenNoPeriodicRunner = true' to no-op and
 * rely on the explicit startup call to start the monitor later. The startup caller leaves it false
 * so a missing runner while enabled trips a tassert rather than silently leaving shedding off.
 */
[[MONGO_MOD_PUBLIC]] void startQueryMemoryRssMonitor(ServiceContext* serviceContext,
                                                     bool ignoreWhenNoPeriodicRunner = false);

/**
 * Stops the RSS-sampling monitor and clears the published RSS sample. Called from the low-mark
 * setter when the feature is disabled at runtime.
 */
[[MONGO_MOD_PUBLIC]] void stopQueryMemoryRssMonitor(ServiceContext* serviceContext);

/**
 * The load-shed decision, called from query-execution interrupt/yield points (see callers). Returns
 * QueryMemoryLimitExceeded (and marks the op killed) when the operation should be load-shed,
 * otherwise Status::OK() (disabled/exempt, RSS below the low mark, or the roll did not select it).
 * If the op was already killed, returns that kill status without counting a shed.
 * Must be called on the operation's own thread.
 */
[[MONGO_MOD_PUBLIC]] Status queryMemoryCheckLoadShedding(OperationContext* opCtx);

/**
 * Opt-in load-shedding eligibility. A user-facing read command marks its operation eligible at the
 * top of run(); only marked operations are ever shed. The flag is scoped to the query's
 * QueryLifespan, so it persists across that query's getMores (and while its cursor is idle).
 * Defaults false. Must be called on the operation's own thread.
 */
[[MONGO_MOD_PUBLIC]] bool isOperationQueryMemorySheddingEligible(OperationContext* opCtx);

/**
 * Marks the operation eligible. Must be called on the operation's own thread, and again by every
 * getMore: it also sets a flag on the OperationContext, which is what the queued-operation sweep
 * reads.
 */
[[MONGO_MOD_PUBLIC]] void markOperationQueryMemorySheddingEligible(OperationContext* opCtx);

/**
 * Evaluates every operation that is blocked waiting for a read ticket (or a shared lock) for load
 * shedding. Intended to be called periodically from a monitor thread. It's a no-op when shedding
 * is disabled or RSS is at/below the low mark. For testing purposes, returns the number of
 * shedding candidates found, whether or not the PRNG draw caused them to be shed.
 */
[[MONGO_MOD_PUBLIC]] size_t sweepQueuedOperationsForMemoryPressure(ServiceContext* serviceContext,
                                                                   PseudoRandom& prng);

/**
 * The load-shed decision for an idle query, carrying the pressure inputs that produced it so the
 * caller can log why it reaped a cursor without re-reading the shared state.
 */
struct IdleQueryShedDecision {
    bool shed = false;
    int64_t currentUsageBytes = 0;
    int64_t memLimitBytes = 0;
};

/**
 * True when idle queries are worth evaluating right now: load shedding is enabled on a data-bearing
 * process and the latest RSS sample is above the low mark. This check allows us to avoid the
 * idle-cursor sweep when the server is healthy.
 */
[[MONGO_MOD_PUBLIC]] bool queryMemoryShouldEvaluateIdleQueries(ServiceContext* serviceContext);

/**
 * The load-shedding decision for a query that is idle between getMores while holding 'trackedBytes'
 * of query memory. 'opCtx' must be bound to that query's QueryLifespan: it supplies the clock and
 * the PRNG, but is never marked killed, since an idle query has no active operation to interrupt.
 */
[[MONGO_MOD_PUBLIC]] IdleQueryShedDecision queryMemoryShouldShedIdleQuery(OperationContext* opCtx,
                                                                          int64_t trackedBytes);

/**
 * How often idle queries should be evaluated, or boost::none when load shedding is disabled.
 */
[[MONGO_MOD_PUBLIC]] boost::optional<Milliseconds> queryMemoryIdleQuerySheddingInterval();

/**
 * Appends the load-shedding metrics to 'b'. No-op if the process does not support shedding.
 * More details are included if load shedding is currently active.
 */
void appendQueryMemoryLoadSheddingStats(ServiceContext* serviceContext, BSONObjBuilder& b);

/**
 * Backing storage for the two water-mark parameters, read lock-free on the hot path. They are only
 * written by the setters below, which keep low < high (when low >= 0) across concurrent updates.
 */
extern AtomicWord<std::int32_t> gQueryMemoryLoadSheddingLowMarkPercent;
extern AtomicWord<std::int32_t> gQueryMemoryLoadSheddingHighMarkPercent;

/**
 * Setters behind queryMemoryLoadSheddingLowMarkPercent and ...HighMarkPercent (startup and
 * runtime). Reject an update that would leave low >= high while enabled, without changing state.
 * The low-mark setter also starts or stops the RSS monitor to match.
 */
Status setQueryMemoryLoadSheddingLowMark(std::int32_t newValue);
Status setQueryMemoryLoadSheddingHighMark(std::int32_t newValue);

namespace query_memory_load_shedding_detail {
/**
 * Per-check shed probability in [0, 1]. Pure (no RNG or global state) for testability. Returns 0
 * at/below the low mark and for degenerate inputs, and 1 at/above the high mark. See the definition
 * (and the README) for the formula.
 */
double shedProbability(int64_t rssBytes,
                       int64_t memLimitBytes,
                       int64_t opTrackedBytes,
                       int32_t lowMarkPercent,
                       int32_t highMarkPercent,
                       int64_t sizeReferenceBytes,
                       Milliseconds sinceLastCheck);

/**
 * Test-only read accessor for an operation's dt baseline (the internal lastEvalTime). Exposed here
 * (read-only, in the testability namespace) so tests can observe the priming/throttle behavior
 * without the load-shedding state's reset rules being mutable from outside the implementation.
 */
Date_t lastEvalTimeForTest(OperationContext* opCtx);
}  // namespace query_memory_load_shedding_detail

}  // namespace mongo
