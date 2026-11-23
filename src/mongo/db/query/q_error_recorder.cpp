// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/exec/classic/multi_plan.h"
#include "mongo/db/exec/classic/plan_stage.h"
#include "mongo/db/exec/sbe/stages/plan_stats.h"
#include "mongo/db/exec/sbe/stages/stages.h"
#include "mongo/db/query/q_error_recorder_factory.h"
#include "mongo/db/query/query_lifespan.h"
#include "mongo/db/query/query_stats/q_error_histogram.h"
#include "mongo/db/query/query_stats/q_error_histogram_sink.h"
#include "mongo/platform/atomic.h"

#include <algorithm>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <absl/container/inlined_vector.h>

namespace mongo {
namespace {

using query_stats::QErrorHistograms;
using query_stats::QErrorMetric;

/**
 * One estimate of a single plan node, resolved to a plain value at plan finalization and awaiting
 * the actual cardinality it will be measured against. The actual is supplied when the observation
 * is recorded.
 *
 * 'claim()' latches the observation, which is what makes 'record()' idempotent no matter how
 * often, or how early, it is called. The latch is atomic because a plan can be harvested from
 * more than one thread - the producer side of an exchange is driven by whichever consumer needs
 * input next - and a lost or duplicated observation is exactly the kind of quiet miscount this
 * feature must not produce. Exactly one caller ever sees 'claim()' return true.
 */
struct Observation {
    Observation(QErrorMetric metric_, double estimated_) : metric(metric_), estimated(estimated_) {}
    Observation(Observation&& other) noexcept
        : metric(other.metric), estimated(other.estimated), recorded(other.recorded.load()) {}
    Observation& operator=(Observation&& other) noexcept {
        metric = other.metric;
        estimated = other.estimated;
        recorded.store(other.recorded.load());
        return *this;
    }

    /** Returns true for the first caller only. */
    bool claim() {
        return !recorded.swap(true);
    }

    bool isRecorded() const {
        return recorded.load();
    }

    QErrorMetric metric;
    double estimated;
    Atomic<bool> recorded{false};
};

using Observations = absl::InlinedVector<Observation, 2>;

bool allRecorded(const Observations& observations) {
    return std::ranges::all_of(observations, &Observation::isRecorded);
}

/**
 * Records 'actual' against every estimate in 'observations' that has not been recorded yet, and
 * returns how many were claimed.
 */
size_t recordObservations(Observations& observations, double actual, QErrorHistograms* out) {
    size_t claimed = 0;
    for (auto& observation : observations) {
        if (observation.claim()) {
            ++claimed;
            out->histogram(observation.metric)
                .record(query_stats::computeQError(observation.estimated, actual));
        }
    }
    return claimed;
}

/**
 * Records the index-scan-specific observations of one node, each against its own counter.
 * 'IndexScanStats' is spelled differently for classic and SBE but carries the same two fields.
 */
template <typename IndexScanStatsT>
size_t recordIndexedObservations(Observations& observations,
                                 const IndexScanStatsT& stats,
                                 QErrorHistograms* out) {
    size_t claimed = 0;
    for (auto& observation : observations) {
        const double actual = observation.metric == QErrorMetric::kIxScanKeys
            ? static_cast<double>(stats.keysExamined)
            : static_cast<double>(stats.seeks);
        if (observation.claim()) {
            ++claimed;
            out->histogram(observation.metric)
                .record(query_stats::computeQError(observation.estimated, actual));
        }
    }
    return claimed;
}

/**
 * Multikey index scans are excluded: for a multikey index the keys a scan produces and the
 * documents the plan sees diverge, so 'outCE' and the stage's advance count do not measure the
 * same thing.
 */
bool isMultikeyIndexScan(const QuerySolutionNode* qsn) {
    return qsn->getType() == STAGE_IXSCAN && static_cast<const IndexScanNode*>(qsn)->index.multikey;
}

/**
 * Splits the estimates of 'qsn' into those whose actual is the node's output cardinality ('outer')
 * and those whose actual comes from index-scan counters ('indexed'). Returns false when 'qsn' is
 * not a node type we measure.
 */
bool resolveObservations(const QuerySolutionNode* qsn,
                         const cost_based_ranker::QSNEstimate& estimate,
                         Observations* outer,
                         Observations* indexed) {
    switch (qsn->getType()) {
        case STAGE_COLLSCAN:
        case STAGE_COLLSCAN_MULTI_RANGE:
            outer->emplace_back(QErrorMetric::kCollScanDocs, estimate.outCE.toDouble());
            return true;
        case STAGE_FETCH:
            outer->emplace_back(QErrorMetric::kFetchDocs, estimate.outCE.toDouble());
            return true;
        case STAGE_IXSCAN:
            if (isMultikeyIndexScan(qsn)) {
                return false;
            }
            outer->emplace_back(QErrorMetric::kIxScanDocs, estimate.outCE.toDouble());
            if (estimate.inCE) {
                indexed->emplace_back(QErrorMetric::kIxScanKeys, estimate.inCE->toDouble());
            }
            if (estimate.indexSeekCE) {
                indexed->emplace_back(QErrorMetric::kIxScanSeeks, estimate.indexSeekCE->toDouble());
            }
            return true;
        default:
            return false;
    }
}

/**
 * Stage types that put a whole plan out of scope.
 *
 * Runtime-planning stages (subplanner, plan cache, trial) mean this executor is not running a
 * single plan that CBR ranked end to end, and the estimate map may hold entries for plans it is
 * not running.
 *
 * Write stages are excluded for a different reason. A batched update or delete runs several
 * statements on one OperationContext, each with its own query-stats key and its own publication,
 * but the q-error sink is scoped to the OperationContext's QueryLifespan. Publishing a per-query
 * total once per statement would attribute earlier statements' observations to later statements'
 * query shapes. Rather than make the sink destructive to paper over that, write plans record
 * nothing: the metric is about read-path cardinality estimation.
 *
 * STAGE_MULTI_PLAN is deliberately absent. A CBR-chosen plan is still wrapped in a
 * single-candidate MultiPlanStage when its 'works' must be measured for the plan cache, which is
 * the common case with the plan cache enabled; excluding it would leave the feature with
 * essentially no coverage. Genuine multi-planning is excluded by the caller through the plan
 * selection strategy, and the traversal below descends only into the winning candidate so a
 * losing candidate's trial statistics can never be recorded.
 */
bool isUnsupportedPlanStage(StageType type) {
    switch (type) {
        case STAGE_SUBPLAN:
        case STAGE_CACHED_PLAN:
        case STAGE_TRIAL:
        case STAGE_UPDATE:
        case STAGE_DELETE:
        case STAGE_BATCHED_DELETE:
        case STAGE_TIMESERIES_MODIFY:
            return true;
        default:
            return false;
    }
}

/**
 * The quantity an execution stage of this type is measured against, or none if it is not one we
 * measure. Used to cross-check an execution stage against the QuerySolutionNode a stage-to-node
 * mapping claims produced it: the mapping is keyed by stage address, so a mapping left behind by
 * a freed stage could otherwise be read as belonging to a live stage that reuses its address.
 * Disagreeing types mean the mapping is not this stage's, and the stage is skipped.
 */
boost::optional<StageType> measuredNodeTypeForStage(StageType stageType) {
    switch (stageType) {
        case STAGE_COLLSCAN:
            return STAGE_COLLSCAN;
        case STAGE_COLLSCAN_MULTI_RANGE:
            return STAGE_COLLSCAN_MULTI_RANGE;
        case STAGE_IXSCAN:
            return STAGE_IXSCAN;
        case STAGE_FETCH:
            return STAGE_FETCH;
        default:
            return boost::none;
    }
}

/**
 * Shared machinery of the classic and SBE recorders: ownership of the query's sink, and the
 * collect-then-record step. Subclasses implement only 'collect()'.
 */
class QErrorRecorderBase : public QErrorRecorder {
public:
    void record() final {
        // Every plan's statistics are harvested once per batch, so a long-lived cursor calls
        // this many times after there is nothing left to find. Stop walking the plan once every
        // observation has been claimed.
        if (_remaining == 0) {
            return;
        }
        QErrorHistograms observations;
        _remaining -= collect(&observations);
        if (!observations.empty()) {
            query_stats::QErrorHistogramSink::get(*_lifespan).commit(observations);
        }
    }

protected:
    QErrorRecorderBase(QueryLifespan::Handle lifespan, size_t observationCount)
        : _lifespan(std::move(lifespan)), _remaining(observationCount) {}

    /**
     * Appends the observations that became available since the last call to 'out', and returns
     * how many were claimed.
     */
    virtual size_t collect(QErrorHistograms* out) = 0;

private:
    // Keeps the query's sink alive for as long as this recorder can record to it: the executor
    // holding the recorder can outlive the OperationContext the query started on.
    const QueryLifespan::Handle _lifespan;

    // Observations not yet claimed. Only ever decremented, by the thread calling 'record()'.
    size_t _remaining;
};

/**
 * Records q-error for a classic plan. Each binding names a live PlanStage owned by the same
 * PlanExecutor that owns this recorder, so it stays valid for the recorder's whole lifetime.
 */
class ClassicQErrorRecorder final : public QErrorRecorderBase {
public:
    struct Binding {
        const PlanStage* stage;
        Observations outer;
        Observations indexed;
    };

    ClassicQErrorRecorder(QueryLifespan::Handle lifespan,
                          std::vector<Binding> bindings,
                          size_t observationCount)
        : QErrorRecorderBase(std::move(lifespan), observationCount),
          _bindings(std::move(bindings)) {}

private:
    size_t collect(QErrorHistograms* out) override {
        size_t claimed = 0;
        for (auto& binding : _bindings) {
            if (allRecorded(binding.outer) && allRecorded(binding.indexed)) {
                continue;
            }
            const auto* common = binding.stage->getCommonStats();
            if (common->failed) {
                continue;
            }
            // Ask the stage rather than reading the cached 'CommonStats::isEOF' flag: some stages
            // (FETCH) refresh that flag only when a full stats tree is built, so the cached value
            // can lag behind the stage's real state and silently drop observations. The node
            // types recorded here all implement 'isEOF()' as a side-effect-free read of state the
            // stage already holds, so it is safe to ask at any point in the plan's lifecycle.
            if (!binding.stage->isEOF()) {
                continue;
            }
            claimed +=
                recordObservations(binding.outer, static_cast<double>(common->advanced), out);
            if (!binding.indexed.empty() && binding.stage->stageType() == STAGE_IXSCAN) {
                claimed += recordIndexedObservations(
                    binding.indexed,
                    *static_cast<const IndexScanStats*>(binding.stage->getSpecificStats()),
                    out);
            }
        }
        return claimed;
    }

    std::vector<Binding> _bindings;
};

/**
 * Records q-error for an SBE plan.
 *
 * SBE plan-node ids are not unique: one QuerySolutionNode lowers to a group of stages that share
 * its id. What the group produced is what its outermost stage advanced, so the traversal
 * attributes 'advances' to the first stage it encounters with a given id - the same rule the
 * explainer uses. Keys scanned and seeks come from the 'ix_scan' stage inside the group, the only
 * stage that counts them.
 *
 * A stage opened more than once - for example the inner side of a nested-loop join - is skipped.
 * SBE keeps counters cumulative across openings, so comparing a total against an estimate for a
 * single opening would be a wrong observation rather than a missing one.
 */
class SbeQErrorRecorder final : public QErrorRecorderBase {
public:
    struct Binding {
        Observations outer;
        Observations indexed;
    };

    SbeQErrorRecorder(QueryLifespan::Handle lifespan,
                      const sbe::PlanStage* root,
                      absl::flat_hash_map<PlanNodeId, Binding> bindings,
                      size_t observationCount)
        : QErrorRecorderBase(std::move(lifespan), observationCount),
          _root(root),
          _bindings(std::move(bindings)) {}

private:
    size_t collect(QErrorHistograms* out) override {
        _outermostSeen.clear();
        return visit(_root, out);
    }

    size_t visit(const sbe::PlanStage* stage, QErrorHistograms* out) {
        size_t claimed = 0;
        const auto* common = stage->getCommonStats();
        if (auto it = _bindings.find(common->nodeId); it != _bindings.end()) {
            auto& binding = it->second;
            const bool completedOneOpening = common->isEOF && common->opens == 1;
            const bool isOutermostOfGroup = _outermostSeen.insert(common->nodeId).second;
            if (isOutermostOfGroup && completedOneOpening) {
                claimed +=
                    recordObservations(binding.outer, static_cast<double>(common->advances), out);
            }
            if (completedOneOpening && !allRecorded(binding.indexed)) {
                if (const auto* indexStats =
                        dynamic_cast<const sbe::IndexScanStats*>(stage->getSpecificStats())) {
                    claimed += recordIndexedObservations(binding.indexed, *indexStats, out);
                }
            }
        }
        for (const auto& child : stage->children()) {
            claimed += visit(child.get(), out);
        }
        return claimed;
    }

    const sbe::PlanStage* const _root;
    absl::flat_hash_map<PlanNodeId, Binding> _bindings;
    // Reused across calls to record() to avoid reallocating on every batch.
    absl::flat_hash_set<PlanNodeId> _outermostSeen;
};

/**
 * Walks the classic execution tree, pairing every scan-like stage with the estimate of the
 * QuerySolutionNode it was built from. Returns false when the tree contains a runtime-planning
 * stage, which puts the whole plan out of scope.
 */
bool buildClassicBindings(const PlanStage* stage,
                          const stage_builder::PlanStageToQsnMap& planStageQsnMap,
                          const cost_based_ranker::EstimateMap& estimates,
                          std::vector<ClassicQErrorRecorder::Binding>* bindings) {
    if (isUnsupportedPlanStage(stage->stageType())) {
        return false;
    }

    if (stage->stageType() == STAGE_MULTI_PLAN) {
        // Only the winning candidate's stages belong to the plan that is executing; the others
        // hold trial statistics for plans that were abandoned.
        const auto* multiPlanStage = static_cast<const MultiPlanStage*>(stage);
        const auto bestPlanIdx = multiPlanStage->bestPlanIdx();
        if (!bestPlanIdx || *bestPlanIdx >= multiPlanStage->getChildren().size()) {
            return false;
        }
        return buildClassicBindings(multiPlanStage->getChildren()[*bestPlanIdx].get(),
                                    planStageQsnMap,
                                    estimates,
                                    bindings);
    }

    // Only consult the stage-to-node mapping for the stage types we measure, and only accept a
    // mapping whose node is of the matching type. Both halves keep a stale or recycled mapping
    // from being dereferenced or believed.
    if (const auto measuredType = measuredNodeTypeForStage(stage->stageType())) {
        if (auto qsnIt = planStageQsnMap.find(stage); qsnIt != planStageQsnMap.end() &&
            qsnIt->second.qsn && qsnIt->second.qsn->getType() == *measuredType) {
            if (auto estimateIt = estimates.find(qsnIt->second.qsn);
                estimateIt != estimates.end() && estimateIt->second) {
                ClassicQErrorRecorder::Binding binding{stage, {}, {}};
                if (resolveObservations(
                        qsnIt->second.qsn, *estimateIt->second, &binding.outer, &binding.indexed)) {
                    bindings->push_back(std::move(binding));
                }
            }
        }
    }

    for (const auto& child : stage->getChildren()) {
        if (!buildClassicBindings(child.get(), planStageQsnMap, estimates, bindings)) {
            return false;
        }
    }
    return true;
}

/** Maps each plan-node id to the outermost QuerySolutionNode carrying it. */
void collectNodeIdToQsn(const QuerySolutionNode* node,
                        absl::flat_hash_map<PlanNodeId, const QuerySolutionNode*>* out) {
    // Node id 0 means "unset" and is shared by every node that was never assigned one.
    if (node->nodeId() != 0) {
        out->try_emplace(node->nodeId(), node);
    }
    for (const auto& child : node->children) {
        collectNodeIdToQsn(child.get(), out);
    }
}

}  // namespace

std::unique_ptr<QErrorRecorder> makeClassicQErrorRecorder(
    OperationContext* opCtx,
    const PlanStage* root,
    const stage_builder::PlanStageToQsnMap& planStageQsnMap,
    const cost_based_ranker::EstimateMap& estimates) {
    if (!root || estimates.empty() || planStageQsnMap.empty() ||
        !query_stats::qErrorHistogramsEnabled(opCtx)) {
        return nullptr;
    }

    std::vector<ClassicQErrorRecorder::Binding> bindings;
    if (!buildClassicBindings(root, planStageQsnMap, estimates, &bindings) || bindings.empty()) {
        return nullptr;
    }
    size_t observationCount = 0;
    for (const auto& binding : bindings) {
        observationCount += binding.outer.size() + binding.indexed.size();
    }
    return std::make_unique<ClassicQErrorRecorder>(
        QueryLifespan::get(opCtx).handle(), std::move(bindings), observationCount);
}

std::unique_ptr<QErrorRecorder> makeSbeQErrorRecorder(
    OperationContext* opCtx,
    const sbe::PlanStage* root,
    const QuerySolution* solution,
    const cost_based_ranker::EstimateMap& estimates) {
    if (!root || !solution || !solution->root() || estimates.empty() ||
        !query_stats::qErrorHistogramsEnabled(opCtx)) {
        return nullptr;
    }

    absl::flat_hash_map<PlanNodeId, const QuerySolutionNode*> nodeIdToQsn;
    collectNodeIdToQsn(solution->root(), &nodeIdToQsn);

    absl::flat_hash_map<PlanNodeId, SbeQErrorRecorder::Binding> bindings;
    for (const auto& [nodeId, qsn] : nodeIdToQsn) {
        auto estimateIt = estimates.find(qsn);
        if (estimateIt == estimates.end() || !estimateIt->second) {
            continue;
        }
        SbeQErrorRecorder::Binding binding;
        if (resolveObservations(qsn, *estimateIt->second, &binding.outer, &binding.indexed)) {
            bindings.emplace(nodeId, std::move(binding));
        }
    }
    if (bindings.empty()) {
        return nullptr;
    }
    size_t observationCount = 0;
    for (const auto& [nodeId, binding] : bindings) {
        observationCount += binding.outer.size() + binding.indexed.size();
    }
    return std::make_unique<SbeQErrorRecorder>(
        QueryLifespan::get(opCtx).handle(), root, std::move(bindings), observationCount);
}

}  // namespace mongo
