// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/query/query_lifespan.h"
#include "mongo/db/query/query_stats/q_error_histogram.h"
#include "mongo/util/modules.h"

#include <memory>
#include <mutex>

#include <boost/optional.hpp>

namespace mongo {
class OperationContext;
}  // namespace mongo

namespace mongo::query_stats {

/**
 * The single q-error histogram sink of one logical query.
 *
 * The sink lives on the query's QueryLifespan, so every PlanExecutor of the query - the outer
 * plan, each sub-pipeline, and each getMore batch - reaches the same instance, and the owning
 * cursor keeps it alive until the cursor is destroyed.
 *
 * It is append-only: 'commit()' adds observations and reading is a non-destructive snapshot, so a
 * nested command, retry, sibling cursor or teardown path cannot discard or double-count another
 * scope's data. Each PlanExecutor commits a given scan observation exactly once (see
 * QErrorRecorder), so the sink's total is the sum over all completed scans of the query.
 *
 * 'commit()' may be called concurrently - exchange cursors and concurrent getMores share one
 * QueryLifespan - and is mutex-protected. 'snapshot()' takes the same mutex.
 */
class QErrorHistogramSink {
public:
    /** Returns the sink of 'opCtx's query, creating the QueryLifespan if there is none. */
    static QErrorHistogramSink& get(OperationContext* opCtx);

    /** Returns the sink held by an already-retained QueryLifespan. */
    static QErrorHistogramSink& get(QueryLifespan& lifespan);

    /**
     * Records that a query-stats key has been registered against this query.
     *
     * The sink is append-only and read without clearing, which is sound exactly when one
     * publication consumes it. That is the normal case - a read command registers at most one
     * key - but an OperationContext is not by itself one publication: a batched write registers
     * a key per statement, and a nested command run through DBDirectClient pushes its own CurOp
     * and so can register its own key, while both share the parent's lifespan and its sink.
     * Either way the total would be published more than once, crediting one query's scans to
     * another query's shape.
     *
     * Counting publishers lets the sink refuse rather than guess: with more than one, nobody
     * publishes. See 'snapshot()'.
     */
    void onQueryStatsKeyRegistered() {
        std::lock_guard<std::mutex> lk(_mutex);
        ++_keysRegistered;
    }

    /**
     * Records that a cursor opened by the client's own command has been registered against this
     * query. Sub-query cursors opened through DBDirectClient do not count: they are consumed
     * within the execution of the command that opened them, so they cannot still be contributing
     * when that command's cursor is disposed.
     *
     * An operation that opens more than one cursor - an exchange, or a sharded '$search' - has
     * only one query-stats key, which the first cursor takes; the siblings publish nothing. The
     * key owner publishes when it is disposed, which can be before a sibling has finished pulling
     * from the shared plan, so the observations that sibling goes on to commit would be dropped.
     *
     * The loss would not be random: what gets dropped is whatever finished last. A histogram of
     * estimation error that silently omits its slowest scans is worse than no histogram, so such
     * a query publishes nothing at all rather than a biased subset. See 'snapshot()'.
     */
    void onCursorRegistered() {
        std::lock_guard<std::mutex> lk(_mutex);
        ++_cursorsRegistered;
    }

    void commit(const QErrorHistograms& histograms) {
        if (histograms.empty()) {
            return;
        }
        std::lock_guard<std::mutex> lk(_mutex);
        if (!_histograms) {
            _histograms = std::make_unique<QErrorHistograms>();
        }
        _histograms->add(histograms);
    }

    /**
     * Returns the accumulated histograms, or none when nothing was ever committed or when this
     * query's total cannot be attributed to one publication: either more than one key will
     * publish it (see 'onQueryStatsKeyRegistered'), or more than one cursor may still be
     * contributing when it is published (see 'onCursorRegistered').
     */
    boost::optional<QErrorHistograms> snapshot() const {
        std::lock_guard<std::mutex> lk(_mutex);
        if (!_histograms || _keysRegistered != 1 || _cursorsRegistered > 1) {
            return boost::none;
        }
        return *_histograms;
    }

private:
    mutable std::mutex _mutex;

    // Allocated on the first commit, so a query that records nothing pays only a pointer.
    std::unique_ptr<QErrorHistograms> _histograms;

    size_t _keysRegistered = 0;
    size_t _cursorsRegistered = 0;
};

/**
 * Returns the q-error histograms accumulated by the query running on 'opCtx', or none when the
 * query never had a lifespan or never committed anything. Never creates a QueryLifespan.
 */
boost::optional<QErrorHistograms> qErrorHistogramSnapshot(OperationContext* opCtx);

/**
 * Returns the q-error histograms accumulated by the query that 'lifespan' belongs to.
 *
 * Cursor teardown uses this overload with the cursor's own retained handle. Disposal can run under
 * an unrelated operation - killCursors, the cursor reaper, shutdown - or with no OperationContext
 * at all, so the published data must come from state the cursor owns and must not depend on
 * whatever operation happens to be tearing it down.
 */
boost::optional<QErrorHistograms> qErrorHistogramSnapshot(const QueryLifespan::Handle& lifespan);

}  // namespace mongo::query_stats
