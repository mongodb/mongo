// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/util/modules.h"

namespace mongo {

/**
 * Records, for one PlanExecutor, the q-error of the cost-based ranker's cardinality estimates
 * against the cardinalities that execution actually produced, and records them into the query's
 * QErrorHistogramSink.
 *
 * Three properties make a recorder hard to misuse:
 *
 *  1. It is built once, at plan finalization, and resolves every CBR estimate it will ever need
 *     into a plain value at that point. No QuerySolutionNode address is looked up afterwards and
 *     no estimate map is retained, so an estimate map outliving the plan that owns its keys
 *     cannot produce an aliased or stale observation.
 *
 *  2. 'record()' decides completeness per scan stage, from that stage's own execution counters,
 *     and latches each observation individually. There is no notion of the plan as a whole being
 *     "exhausted", and so no caller that can get it wrong. Recording early records only the
 *     scans that have genuinely finished; recording again later records the rest; recording any
 *     number of times records each observation exactly once.
 *
 *  3. It captures the query's sink and the feature decision at construction, so recording needs
 *     no OperationContext and never re-reads global state. Teardown on a foreign operation, or on
 *     none at all, behaves identically to teardown on the originating one.
 *
 * A recorder is owned by the PlanExplainer of the executor whose plan it describes, and 'record()'
 * runs from 'PlanExplainer::getSummaryStats()' - the point every command path already uses to
 * harvest a plan's statistics.
 *
 * See 'q_error_recorder_factory.h' for construction. This interface is deliberately free of
 * execution-layer types so that it can be held by PlanExplainer without pulling the classic and
 * SBE stage libraries into every consumer.
 */
class QErrorRecorder {
public:
    virtual ~QErrorRecorder() = default;

    /**
     * Records every scan of this plan that has reached end-of-stream since the last call, and
     * records them into the query's sink. Idempotent per scan stage; cheap when nothing is new.
     */
    virtual void record() = 0;
};

}  // namespace mongo
