// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/config.h"
#include "mongo/db/exec/plan_stage_timer.h"
#include "mongo/db/exec/sbe/stages/plan_stats.h"
#include "mongo/db/exec/sbe/util/debug_print.h"
#include "mongo/db/exec/sbe/values/slot.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/exec/sbe/vm/vm.h"
#include "mongo/db/exec/scoped_timer.h"
#include "mongo/db/exec/trial_run_tracker.h"
#include "mongo/db/memory_tracking/memory_usage_tracker.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/plan_yield_policy_sbe.h"
#include "mongo/db/query/query_execution_knobs_gen.h"
#include "mongo/db/query/query_integration_knobs_gen.h"
#include "mongo/db/query/query_optimization_knobs_gen.h"
#include "mongo/util/modules.h"
#include "mongo/util/str.h"

#include <string_view>

namespace mongo {

namespace sbe {

struct CompileCtx;
class PlanStage;
enum class PlanState { ADVANCED, IS_EOF };

/**
 * Provides methods to detach and re-attach to an operation context, which derived classes may
 * override to perform additional actions when these events occur.
 *
 * Parameter 'T' is the typename of the class derived from this class. It's used to implement the
 * curiously recurring template pattern and access the internal state of the derived class.
 */
template <typename T>
class CanSwitchOperationContext {
public:
    CanSwitchOperationContext() = default;

    /**
     * Detaches from the OperationContext and releases any storage-engine state.
     *
     * It is only legal to call this when in a "saved" state. While in the "detached" state, it is
     * only legal to call reattachToOperationContext or the destructor. It is not legal to call
     * detachFromOperationContext() while already in the detached state.
     *
     * Propagates to all children, then calls doDetachFromOperationContext().
     */
    void detachFromOperationContext() {
        invariant(_opCtx);

        auto stage = static_cast<T*>(this);
        for (auto&& child : stage->_children) {
            child->detachFromOperationContext();
        }

        stage->doDetachFromOperationContext();
        _opCtx = nullptr;
    }

    /**
     * Reattaches to the OperationContext and reacquires any storage-engine state.
     *
     * It is only legal to call this in the "detached" state. On return, the cursor is left in a
     * "saved" state, so callers must still call restoreState to use this object.
     *
     * Propagates to all children, then calls doReattachToOperationContext().
     */
    void attachToOperationContext(OperationContext* opCtx) {
        invariant(opCtx);
        invariant(!_opCtx);

        auto stage = static_cast<T*>(this);
        for (auto&& child : stage->_children) {
            child->attachToOperationContext(opCtx);
        }

        _opCtx = opCtx;
        stage->doAttachToOperationContext(opCtx);
    }

protected:
    OperationContext* _opCtx{nullptr};
};

/**
 * Provides methods to save and restore the state of the object which derives from this class
 * when corresponding events are generated as a response to a change in the underlying data source.
 * Derived classes may override these methods to perform additional actions when these events occur.
 *
 * Parameter 'T' is the typename of the class derived from this class. It's used to implement the
 * curiously recurring template pattern and access the internal state of the derived class.
 */
template <typename T>
class CanChangeState {
public:
    CanChangeState() = default;

    /**
     * Ensures that accessor owns the underlying BSON value, which can be potentially owned by
     * storage.
     */
    void prepareForYielding(value::OwnedValueAccessor& accessor, bool isAccessible) {
        if (isAccessible) {
            auto [tag, value] = accessor.getViewOfValue();
            if (shouldCopyValue(tag)) {
                accessor.makeOwned();
            }
        } else {
#if defined(MONGO_CONFIG_DEBUG_BUILD)
            auto [tag, val] = value::getPoisonValue();
            accessor.reset(value::TagValueView{tag, val});
#endif
        }
    }

    /**
     * Ensures that accessor owns the underlying BSON value, which can be potentially owned by
     * storage.
     */
    void prepareForYielding(value::BSONObjValueAccessor& accessor, bool isAccessible) {
        if (isAccessible) {
            auto [tag, value] = accessor.getViewOfValue();
            if (shouldCopyValue(tag)) {
                accessor.makeOwned();
            }
        } else {
#if defined(MONGO_CONFIG_DEBUG_BUILD)
            auto [tag, val] = value::getPoisonValue();
            accessor.reset(value::TagValueView{tag, val});
#endif
        }
    }

    void prepareForYielding(value::MaterializedRow& row, bool isAccessible) {
        if (isAccessible) {
            for (size_t idx = 0; idx < row.size(); idx++) {
                auto [tag, value] = row.getViewOfValue(idx);
                if (shouldCopyValue(tag)) {
                    row.makeOwned(idx);
                }
            }
        } else {
#if defined(MONGO_CONFIG_DEBUG_BUILD)
            auto [tag, val] = value::getPoisonValue();
            for (size_t idx = 0; idx < row.size(); idx++) {
                row.reset(idx, value::TagValueView{tag, val});
            }
#endif
        }
    }

    /**
     * Notifies the stage that the underlying data source may change.
     *
     * It is illegal to call work() or isEOF() when a stage is in the "saved" state. May be called
     * before the first call to open(), before execution of the plan has begun.
     *
     * The 'disableSlotAccess' parameter indicates whether this stage is allowed to discard slot
     * state before saving.
     *
     * Propagates to all children, then calls doSaveState().
     *
     */
    void saveState(bool disableSlotAccess = false) {
        auto stage = static_cast<T*>(this);
        stage->_commonStats.yields++;

        if (disableSlotAccess) {
            stage->disableSlotAccess();
        }

        stage->doSaveState();
        // Save the children in a right to left order so dependent stages (i.e. one using correlated
        // slots) are saved first.
        auto& children = stage->_children;
        for (auto idx = children.size(); idx-- > 0;) {
            children[idx]->saveState(disableSlotAccess ? shouldOptimizeSaveState(idx) : false);
        }

#if defined(MONGO_CONFIG_DEBUG_BUILD)
        _saveState = SaveState::kSaved;
#endif
    }

    /**
     * Notifies the stage that underlying data is stable again and prepares for calls to work().
     *
     * Can only be called while the stage in is the "saved" state.
     *
     * Propagates to all children, then calls doRestoreState().
     *
     * Throws a UserException on failure to restore due to a conflicting event such as a
     * collection drop. May throw a WriteConflictException, in which case the caller may choose to
     * retry.
     */
    void restoreState() {
        auto stage = static_cast<T*>(this);
        stage->_commonStats.unyields++;
#if defined(MONGO_CONFIG_DEBUG_BUILD)
        invariant(_saveState == SaveState::kSaved);
#endif

        for (auto&& child : stage->_children) {
            child->restoreState();
        }

        stage->doRestoreState();
#if defined(MONGO_CONFIG_DEBUG_BUILD)
        stage->_saveState = SaveState::kActive;
#endif
    }

protected:
    // We do not want to incur the overhead of tracking information about saved-ness
    // per stage. This information is only used for sanity checking, so we only run these
    // checks in debug builds.
#if defined(MONGO_CONFIG_DEBUG_BUILD)
    enum class SaveState {
        // The "active" state is when the plan can access storage and operations like
        // open(), getNext(), close() are permitted.
        kActive,

        // In the "saved" state, the plan is completely detached from the storage engine, but
        // cannot be executed. In order to bring the plan back into an active state, restoreState()
        // must be called.
        kSaved
    };
    SaveState _saveState{SaveState::kActive};
#endif

    virtual bool shouldOptimizeSaveState(size_t idx) const {
        return false;
    }

    static bool shouldCopyValue(value::TypeTags tag) {
        if (isShallowType(tag)) {
            return false;
        }
        switch (tag) {
            case value::TypeTags::StringBig:
            case value::TypeTags::Array:
            case value::TypeTags::InternalHashSet:
            case value::TypeTags::Object:
            case value::TypeTags::ObjectId:
            case value::TypeTags::RecordId:
                return false;

            default:
                return true;
        }
    }
};

template <typename T>
class CanTrackStats;

/**
 * An abstract class to be used for traversing a plan-stage tree.
 */
class PlanStageVisitor {
public:
    virtual ~PlanStageVisitor() = default;

    friend class CanTrackStats<PlanStage>;

protected:
    /**
     * Visits one plan-stage during a traversal over the plan-stage tree.
     */
    virtual void visit(const PlanStage* stage) = 0;
};

/**
 * Prescribes whether a stage tracks intermediate rows during a trial run. Join stages use this to
 * declare that they implement a join operator in a join-optimized plan.
 */
enum class IntermediateTrackingBehavior { kNone, kTrackIntermediateRows };

/**
 * Provides methods to obtain execution statistics specific to a plan stage.
 *
 * Parameter 'T' is the typename of the class derived from this class. It's used to implement the
 * curiously recurring template pattern and access the internal state of the derived class.
 */
template <typename T>
class CanTrackStats {
public:
    // Bit flags to indicate what stats are tracked when a TrialRunTracker is attached.
    enum TrialRunTrackingType : uint32_t {
        NoTracking = 0x0,
        TrackReads = 1 << 0,
        TrackResults = 1 << 1,
        // Set on join stages that implement a join operator in a join-optimized plan.
        TrackIntermediateRows = 1 << 2,
    };

    // Bit mask to accumulate what stats are tracked when a TrialRunTracker is attached.
    using TrialRunTrackingTypeMask = uint32_t;

    CanTrackStats(std::string_view stageType,
                  PlanNodeId nodeId,
                  bool participateInTrialRunTracking,
                  TrialRunTrackingType trackingType)
        : _commonStats(stageType, nodeId),
          _participateInTrialRunTracking(participateInTrialRunTracking),
          _trackingType(trackingType) {
        tassert(8804701,
                "Expect individual stages to track only reads or intermediate rows, as results "
                "are tracked in the base CanTrackStats code",
                trackingType == TrialRunTrackingType::NoTracking ||
                    trackingType == TrialRunTrackingType::TrackReads ||
                    trackingType == TrialRunTrackingType::TrackIntermediateRows);
    }

    /**
     * Returns a tree of stats. If the stage has any children it must propagate the request for
     * stats to them. If 'includeDebugInfo' is set to 'true' the stage may include some additional
     * debug info, opaque to the caller, which will be available via 'PlanStageStats::debugInfo'
     * member.
     */
    virtual std::unique_ptr<PlanStageStats> getStats(bool includeDebugInfo) const = 0;

    /**
     * Get stats specific to this stage. Some stages may not have specific stats, in which
     * case they return nullptr. The pointer is *not* owned by the caller.
     *
     * The returned pointer is only valid when the corresponding stage is also valid.
     * It must not exist past the stage. If you need the stats to outlive the stage,
     * use the getStats(...) method above.
     */
    virtual const SpecificStats* getSpecificStats() const = 0;

    /**
     * Get the CommonStats for this stage. The pointer is *not* owned by the caller.
     *
     * The returned pointer is only valid when the corresponding stage is also valid.
     * It must not exist past the stage. If you need the stats to outlive the stage,
     * use the getStats(...) method above.
     */
    const CommonStats* getCommonStats() const {
        return &_commonStats;
    }

    /**
     * Populates plan 'summary' object by walking through the entire PlanStage tree and for each
     * node whose plan node ID equals to the given 'nodeId', or if 'nodeId' is 'kEmptyPlanNodeId',
     * invoking 'acceptVisitor(visitor)' on the SpecificStats instance obtained by calling
     * 'getSpecificStats()'.
     */
    template <bool IsConst>
    void accumulate(PlanNodeId nodeId, PlanStatsVisitor<IsConst>* visitor) const {
        if (auto stats = getSpecificStats();
            stats && (nodeId == kEmptyPlanNodeId || _commonStats.nodeId == nodeId)) {
            stats->acceptVisitor(visitor);
        }

        auto stage = static_cast<const T*>(this);
        for (auto&& child : stage->_children) {
            child->accumulate(nodeId, visitor);
        }
    }

    /**
     * Implements a pre-order traversal over the plan-stage tree starting from this node. The
     * visitor parameter plays the role of an accumulator during this traversal.
     */
    void accumulate(PlanStageVisitor& visitor) const {
        auto stage = static_cast<const T*>(this);
        visitor.visit(stage);
        for (auto&& child : stage->_children) {
            child->accumulate(visitor);
        }
    }

    /**
     * Returns the stats of the stage at the top of the data access plan: the first stage, in
     * pre-order, that implements a QuerySolutionNode at or below 'runtimePlanningRootNodeId', the
     * root the solution had before pipeline stages were pushed down. This is the stage that
     * attachToTrialRunTracker() marks with 'TrackResults', and like it this skips subtrees that do
     * not participate in trial runs, such as the foreign side of a $lookup. Returns nullptr if
     * there is no such stage.
     */
    const CommonStats* getAccessPlanRootStats(PlanNodeId runtimePlanningRootNodeId) const {
        if (!_participateInTrialRunTracking) {
            return nullptr;
        }
        if (_commonStats.nodeId <= runtimePlanningRootNodeId) {
            return &_commonStats;
        }
        auto stage = static_cast<const T*>(this);
        for (auto&& child : stage->_children) {
            if (auto stats = child->getAccessPlanRootStats(runtimePlanningRootNodeId)) {
                return stats;
            }
        }
        return nullptr;
    }

    void detachFromTrialRunTracker() {
        _tracker = nullptr;
        auto stage = static_cast<T*>(this);
        for (auto&& child : stage->_children) {
            child->detachFromTrialRunTracker();
        }
    }

    /**
     * Recursively traverses the plan tree and attaches the trial run tracker to nodes that do the
     * tracking.
     */
    TrialRunTrackingTypeMask attachToTrialRunTracker(
        TrialRunTracker* tracker,
        PlanNodeId runtimePlanningRootNodeId = kEmptyPlanNodeId,
        bool foundPlanningRoot = false) {
        TrialRunTrackingTypeMask result = TrialRunTrackingType::NoTracking;
        if (!_participateInTrialRunTracking) {
            return result;
        }

        if (runtimePlanningRootNodeId != kEmptyPlanNodeId) {
            // RuntimePlanningRootNodeId determines a root of a QuerySolution sub-tree that was used
            // in runtime planning. Stage builders are allowed to do any optimizations when
            // converting QuerySolution to SBE plan, such as dropping or combining nodes,
            // so 'runtimePlanningRootNodeId' itself may not be present in the plan.
            // However, for replanning to work we require the
            // following property: a part of the query solution that was used in runtime planning
            // should correspond to a single sub-tree in the resulting SBE plan.

            bool isPlanningNode = _commonStats.nodeId <= runtimePlanningRootNodeId;
            if (foundPlanningRoot) {
                tassert(8523904,
                        "There should be no stages that implements QSNs after planning root in the "
                        "planning sub-tree",
                        isPlanningNode);
            } else if (isPlanningNode) {
                foundPlanningRoot = true;
                _trackingType |= TrialRunTrackingType::TrackResults;
            }
        }

        auto stage = static_cast<T*>(this);
        size_t childrenWithPlanningRoot = 0;
        for (auto&& child : stage->_children) {
            auto childAttachResult = child->attachToTrialRunTracker(
                tracker, runtimePlanningRootNodeId, foundPlanningRoot);
            if (childAttachResult & TrialRunTrackingType::TrackResults) {
                ++childrenWithPlanningRoot;
                tassert(8523905,
                        "A part of the query that participated in runtime planning should be "
                        "implemented as a single sub-tree in SBE plan",
                        childrenWithPlanningRoot <= 1);
            }
            result |= childAttachResult;
        }

        return result | doAttachToTrialRunTracker(tracker, result);
    }

    /**
     * Force this stage to collect timing info during its execution. Must not be called after
     * execution has started.
     */
    void markShouldCollectTimingInfo(QueryExecTimerPrecision precision) {
        tassert(11093508,
                "Execution should not have started",
                durationCount<Microseconds>(_commonStats.executionTime.executionTimeEstimate) == 0);

        _commonStats.executionTime.precision = precision;

        auto stage = static_cast<T*>(this);
        for (auto&& child : stage->_children) {
            child->markShouldCollectTimingInfo(precision);
        }
    }

    void disableSlotAccess(bool recursive = false) {
        auto stage = static_cast<T*>(this);
        stage->_slotsAccessible = false;
        if (recursive) {
            for (auto& child : stage->_children) {
                child->disableSlotAccess(true);
            }
        }
    }

    void disableTrialRunTracking() {
        _participateInTrialRunTracking = false;
    }

    bool slotsAccessible() const {
        return _slotsAccessible;
    }

    const boost::optional<SimpleMemoryUsageTracker>& getMemoryTracker() const {
        return _memoryTracker;
    }

protected:
    bool participateInTrialRunTracking() const {
        return _participateInTrialRunTracking;
    }

    /**
     * The intermediate-row tracking behavior of this stage, inferred from its tracking type.
     */
    IntermediateTrackingBehavior intermediateTrackingBehavior() const {
        return (_trackingType & TrialRunTrackingType::TrackIntermediateRows)
            ? IntermediateTrackingBehavior::kTrackIntermediateRows
            : IntermediateTrackingBehavior::kNone;
    }

    bool hasTrialRunTracker() const {
        return _tracker != nullptr;
    }

    /**
     * If trial run tracker is attached, increments the read metric and terminates the trial run
     * with a special exception if metric has reached the limit.
     */
    void trackRead() {
        tassert(8796901,
                str::stream() << "Stage " << _commonStats.stageType
                              << " tracks reads but tracking type is " << _trackingType,
                (_trackingType & TrialRunTrackingType::TrackReads));
        if (_tracker && _tracker->trackProgress<TrialRunTracker::kNumReads>(1)) {
            uasserted(ErrorCodes::QueryTrialRunCompleted,
                      str::stream() << "Trial run early exit in " << _commonStats.stageType);
        }
    }

    /** Reports a spill and terminates the trial run if the kNumSpills metric breaches. */
    void trackSpill() {
        if (_tracker && _tracker->trackProgress<TrialRunTracker::kNumSpills>(1)) {
            uasserted(ErrorCodes::QueryTrialRunCompleted,
                      str::stream() << "Trial run early exit in " << _commonStats.stageType);
        }
    }

    PlanState trackPlanState(PlanState state) {
        if (state == PlanState::IS_EOF) {
            _commonStats.isEOF = true;
            _slotsAccessible = false;
        } else {
            _commonStats.advances++;
            _slotsAccessible = true;

            if (_tracker) {
                if (_trackingType & TrialRunTrackingType::TrackResults) {
                    bool trackerResult = _tracker->trackProgress<TrialRunTracker::kNumResults>(1);
                    tassert(8523903,
                            "TrialRunTracker should not terminate plans on reaching kNumResults",
                            !trackerResult);
                }

                if (_trackingType & TrialRunTrackingType::TrackIntermediateRows) {
                    if (_tracker->trackProgress<TrialRunTracker::kNumIntermediateRows>(1)) {
                        uasserted(ErrorCodes::QueryTrialRunCompleted,
                                  str::stream()
                                      << "Trial run early exit in " << _commonStats.stageType);
                    }
                }
            }
        }
        return state;
    }

    void trackClose() {
        _commonStats.closes++;
        _slotsAccessible = false;
    }

    /**
     * Returns an optional timer which is used to collect time spent executing the current stage.
     * May return boost::none if it is not necessary to collect timing info.
     */
    boost::optional<ScopedTimer> getOptTimer(OperationContext* opCtx) {
        return maybeMakeScopedTimer(opCtx,
                                    _commonStats.executionTime.precision,
                                    &_commonStats.executionTime.executionTimeEstimate);
    }

    CommonStats _commonStats;

    boost::optional<SimpleMemoryUsageTracker> _memoryTracker{boost::none};

private:
    // Attaches the trial run tracker to this specific node if needed.
    TrialRunTrackingTypeMask doAttachToTrialRunTracker(
        TrialRunTracker* tracker, TrialRunTrackingTypeMask childrenAttachResult) {
        TrialRunTrackingTypeMask result = TrialRunTrackingType::NoTracking;
        if (_trackingType & TrialRunTrackingType::TrackReads) {
            _tracker = tracker;
            result |= TrialRunTrackingType::TrackReads;
        }
        if (_trackingType & TrialRunTrackingType::TrackResults) {
            _tracker = tracker;
            result |= TrialRunTrackingType::TrackResults;
        }
        if (_trackingType & TrialRunTrackingType::TrackIntermediateRows) {
            _tracker = tracker;
            result |= TrialRunTrackingType::TrackIntermediateRows;
        }
        return result;
    }

    /**
     * In general, accessors can be accessed only after getNext returns a row. It is most definitely
     * not OK to access accessors in ANY other state; e.g. closed, not yet opened, after EOF. We
     * need this tracker to support unfortunate consequences of the internal yielding feature. Once
     * that feature is retired we can then simply revisit all stages and simplify them.
     */
    bool _slotsAccessible{false};

    // Flag which determines whether this node and its children can participate in trial run
    // tracking. A stage and its children are not eligible for trial run tracking when they are
    // planned deterministically (that is, the amount of work they perform is independent of
    // other parts of the tree which are multiplanned).
    bool _participateInTrialRunTracking{true};

    // Determines what stats are tracked during trial by this specific node.
    TrialRunTrackingTypeMask _trackingType{TrialRunTrackingType::NoTracking};

    // If provided, used during a trial run to accumulate certain execution stats. Once the trial
    // run is complete, this pointer is reset to nullptr.
    TrialRunTracker* _tracker{nullptr};
};

/**
 * Evaluates the query-memory load-shedding decision. This is deliberately *not* inlined here:
 * stages.h is included widely, and inlining the call would force every includer to depend on the
 * query_memory_load_shedding library.
 */
void checkForQueryMemoryLoadShedding(OperationContext* opCtx);

/**
 * Provides a method which can be used to check if the current operation has been interrupted.
 * Maintains an internal state to maintain the interrupt check period. Also responsible for
 * triggering yields if this object has been configured with a yield policy.
 *
 * When yielding is enabled, we use the following rules to determine when SBE is required to yield:
 *
 * 1) Stages that are sources of iteration (scan, coscan, unwind, sort, group, spool) should
 *    perform a yield check at least once per unit of work / getNext().
 *
 * 2) Prolonged blocking computation (like sorting) should also periodically perform a yield check.
 *
 * 3) Stages that are not sources of iteration (project, nlj, filter, limit, union, merge) don't
 *    need to perform a yield check as long as they call subtree methods that do.
 *
 * "Source of iteration" refers to a stage's ability to iterate over more than 1 row for each input
 * row (if it exists). Note: filter, nlj stages do introduce a loop, but it is not a source of
 * iteration, as each input row maps to 0-1 output rows rather than 0-N output rows like unwind.
 *
 * Two yielding models were considered, and the second one was adopted for SBE:
 *
 * 1) Strong: "Every call to getNext() must result in at least one yield check." We don't satisfy
 *    that model today because of unwindy stages, which do not perform yielding when iterating over
 *    their inner loop. If they did, then we would be able to prove by structural induction that
 *    when a stage calls a child getNext(), then it itself is not required to perform a yield check
 *    to satisfy that invariant
 *
 * 2) Weak: "Every O(1) calls to getNext() must result in a least one yield check." We do satisfy
 *    that model today if we assume the size of unwind is O(1). As above, the inductive proof works
 *    and stages that call a child getNext() are not required to perform a yield check themselves.
 *
 * In the Weak model, the constant in O(1) is basically limited by the sizes of arrays (which are
 * limited by the document size limit), craziness of scalar expressions, and craziness of the
 * pipeline (like chaining many unwinds together). The pipeline itself also has a limited maximum
 * size, so in fact the amount of work by non-sources of iteration is indeed bounded by O(1).
 */
template <typename T>
class CanInterrupt {
public:
    static constexpr int kInterruptCheckPeriod = 128;

    /**
     * This object will always be responsible for interrupt checking, but it can also optionally be
     * responsible for yielding. In order to enable yielding, the caller should pass a non-null
     * 'PlanYieldPolicySBE' pointer. Yielding may be disabled by providing a nullptr.
     */
    explicit CanInterrupt(PlanYieldPolicySBE* yieldPolicy) : _yieldPolicy(yieldPolicy) {}

    /**
     * Checks for interrupt if necessary. If yielding has been enabled for this object, then also
     * performs a yield if necessary.
     */
    void checkForInterruptAndYield(OperationContext* opCtx) {
        checkForInterruptAndYield(opCtx, _yieldPolicy);
    }

    /**
     * Checks for interrupt and yields if necessary using 'yieldPolicy' instead of this object's
     * yield policy.
     */
    void checkForInterruptAndYield(OperationContext* opCtx, PlanYieldPolicy* yieldPolicy) {
        invariant(opCtx);

        if (!yieldPolicy) {
            // Yielding has been disabled, but interrupt checking can never be disabled (all
            // SBE operations must be interruptible). When yielding is enabled, it is responsible
            // for interrupt checking, but when disabled we do it ourselves.
            checkForInterruptNoYield(opCtx);
        } else if (yieldPolicy->shouldYieldOrInterrupt(opCtx)) {
            uassertStatusOK(
                yieldPolicy->yieldOrInterrupt(opCtx, nullptr, RestoreContext::RestoreType::kYield));
        }
    }

    /**
     * Checks for interrupt if necessary. This will never yield regardless of the yielding policy.
     * Should only be used in special cases, e.g. needed for performance or to avoid bad edge cases.
     */
    void checkForInterruptNoYield(OperationContext* opCtx) {
        invariant(opCtx);

        if (--_interruptCounter == 0) {
            _interruptCounter = kInterruptCheckPeriod;
            opCtx->checkForInterrupt();
            // Evaluate the query-memory load shedding decision. We also do this in
            // PlanYieldPolicy::yieldOrInterrupt for the yielding path.
            checkForQueryMemoryLoadShedding(opCtx);
        }
    }

    void attachNewYieldPolicy(PlanYieldPolicySBE* yieldPolicy) {
        auto stage = static_cast<T*>(this);
        for (auto&& child : stage->_children) {
            child->attachNewYieldPolicy(yieldPolicy);
        }

        if (_yieldPolicy) {
            _yieldPolicy = yieldPolicy;
        }
    }

    bool hasYieldPolicy() const {
        return _yieldPolicy != nullptr;
    }

protected:
    PlanYieldPolicySBE* _yieldPolicy{nullptr};

private:
    int _interruptCounter = kInterruptCheckPeriod;
};

/**
 * This is an abstract base class of all plan stages in SBE.
 */
class PlanStage : public CanSwitchOperationContext<PlanStage>,
                  public CanChangeState<PlanStage>,
                  public CanTrackStats<PlanStage>,
                  public CanInterrupt<PlanStage> {
public:
    using Vector = absl::InlinedVector<std::unique_ptr<PlanStage>, 2>;

    PlanStage(std::string_view stageType,
              PlanYieldPolicySBE* yieldPolicy,
              PlanNodeId nodeId,
              bool participateInTrialRunTracking,
              TrialRunTrackingType trackingType = TrialRunTrackingType::NoTracking)
        : CanTrackStats{stageType, nodeId, participateInTrialRunTracking, trackingType},
          CanInterrupt{yieldPolicy} {}

    virtual ~PlanStage() = default;

    /**
     * The idiomatic C++ pattern of object cloning. Plan stages must be fully copyable as every
     * thread in parallel execution needs its own private copy.
     */
    virtual std::unique_ptr<PlanStage> clone() const = 0;

    /**
     * Creates `dop` clones of the stage, sharing any needed data structure that would allow them to
     * collectively work to achieve their task. Returns an empty vector if the stage doesn't support
     * parallel execution.
     */
    virtual std::vector<std::unique_ptr<PlanStage>> cloneForParallelExecution(CompileCtx& ctx,
                                                                              size_t dop) const {
        return std::vector<std::unique_ptr<PlanStage>>();
    }

    /**
     * Prepare this SBE PlanStage tree for execution. Must be called once, and must be called
     * prior to open(), getNext(), close(), saveState(), or restoreState(),
     */
    virtual void prepare(CompileCtx& ctx) = 0;

    /**
     * Returns a slot accessor for a given slot id. This method is only called during the prepare
     * phase.
     */
    virtual value::SlotAccessor* getAccessor(CompileCtx& ctx, value::SlotId slot) = 0;

    /**
     * Opens the plan tree and makes it ready for subsequent open(), getNext(), and close() calls.
     * The expectation is that a plan stage acquires resources (e.g. memory buffers) during the open
     * call and avoids resource acquisition in getNext().
     *
     * When reOpen flag is true then the plan stage should reinitialize already acquired resources
     * (e.g. re-hash, re-sort, re-seek, etc), but it can avoid reinitializing things that do not
     * contain state and are not destroyed by close(), since close() is not called before a reopen.
     *
     * open() is not all-or-nothing. If open() throws, the plan stage may be left in a "partially
     * open" state. The only legal operations on a partially-open stage are to destroy it (let the
     * destructor run), or to call close() and then destroy it.
     */
    virtual void open(bool reOpen) = 0;

    /**
     * The stage spills its data and asks from all its children to spill their data as well.
     * Can only be called while the stage is in the "saved" state.
     */
    void forceSpill(PlanYieldPolicy* yieldPolicy) {
#if defined(MONGO_CONFIG_DEBUG_BUILD)
        invariant(_saveState == SaveState::kSaved);
#endif
        if (yieldPolicy && yieldPolicy->shouldYieldOrInterrupt(_opCtx)) {
            uassertStatusOK(yieldPolicy->yieldOrInterrupt(
                _opCtx, nullptr, RestoreContext::RestoreType::kYield));
        }
        doForceSpill(yieldPolicy);
        for (const auto& child : _children) {
            child->forceSpill(yieldPolicy);
        }
    }

    /**
     * Moves to the next position. If the end is reached then return EOF otherwise ADVANCED. Callers
     * are not required to call getNext until EOF. They can stop consuming results at any time. Once
     * EOF is reached it will stay at EOF unless reopened.
     */
    virtual PlanState getNext() = 0;

    /**
     * Releases any resources acquired by open(). This method is idempotent: it is safe to call
     * close() multiple times, and safe to call close() on a stage that was never opened. Callers
     * are not required to call close() before destroying a plan stage, but are encouraged to do so
     * whenever they have a plan that is no longer actively executing and want to release runtime
     * resources (e.g. storage-engine cursors, memory buffers) without destroying the plan tree
     * itself (for example, call close() before collecting explain output so that runtime resources
     * are released while the plan tree remains available for inspection).
     */
    virtual void close() = 0;

    virtual void doDebugPrint(std::vector<DebugPrinter::Block>& ret,
                              DebugPrintInfo& debugPrintInfo) const = 0;

    std::vector<DebugPrinter::Block> debugPrint(DebugPrintInfo& debugPrintInfo) const {
        ScopeGuard guard([&] { debugPrintInfo.callDepth--; });
        if (++debugPrintInfo.callDepth > debugPrintInfo.maxCallDepth) {
            return {DebugPrinter::Block("warning: exceeded depth limit")};
        }
        auto stats = getCommonStats();
        std::string str = str::stream() << '[' << stats->nodeId << "] " << stats->stageType;

        std::vector<DebugPrinter::Block> ret{DebugPrinter::Block(str)};
        doDebugPrint(ret, debugPrintInfo);
        return ret;
    }

    static void debugPrintBytecode(std::vector<DebugPrinter::Block>& blocks,
                                   const std::unique_ptr<vm::CodeFragment>& code,
                                   const char* title) {
        if (!code) {
            return;
        }

        tassert(10629900, "Expected non-null title", title != nullptr);
        blocks.emplace_back(DebugPrinter::Block(title));
        DebugPrinter::addNewLine(blocks);
        std::istringstream codeStr(code->toString(vm::CodeFragment::PrintFormat::Stable));
        std::string line;
        while (std::getline(codeStr, line)) {
            blocks.emplace_back(DebugPrinter::Block(line));
            DebugPrinter::addNewLine(blocks);
        }
    }

    /**
     * Estimates the compile-time size of the current plan stage and its children (SBE Plan
     * subtree). The compile-time size is the size of the SBE subtree before it has been prepared or
     * executed.
     */
    virtual size_t estimateCompileTimeSize() const = 0;

    friend class CanSwitchOperationContext<PlanStage>;
    friend class CanChangeState<PlanStage>;
    friend class CanTrackStats<PlanStage>;
    friend class CanInterrupt<PlanStage>;

    /**
     * Returns this stage's children.
     *
     * This accessor is intended for plan construction / rewrites prior to execution. Callers must
     * not add/remove children or move ownership out of the returned container.
     */
    const Vector& children() const {
        return _children;
    }
    Vector& children() {
        return _children;
    }

private:
    /**
     * Spills the stage's data to disk. Stages that can spill their own data need to override this
     * method.
     */
    virtual void doForceSpill(PlanYieldPolicy*) {}

protected:
    // Derived classes can optionally override these methods.
    virtual void doSaveState() {}
    virtual void doRestoreState() {}
    virtual void doDetachFromOperationContext() {}
    virtual void doAttachToOperationContext(OperationContext* opCtx) {}

    Vector _children;
};

template <typename T, typename... Args>
inline std::unique_ptr<PlanStage> makeS(Args&&... args) {
    return std::make_unique<T>(std::forward<Args>(args)...);
}

template <typename... Ts>
inline auto makeSs(Ts&&... pack) {
    PlanStage::Vector stages;

    (stages.emplace_back(std::forward<Ts>(pack)), ...);

    return stages;
}

}  // namespace sbe
}  // namespace mongo
