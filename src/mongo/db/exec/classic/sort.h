// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonobj.h"
#include "mongo/db/exec/classic/plan_stage.h"
#include "mongo/db/exec/classic/working_set.h"
#include "mongo/db/exec/plan_stats.h"
#include "mongo/db/exec/sort_executor.h"
#include "mongo/db/index/sort_key_generator.h"
#include "mongo/db/memory_tracking/memory_usage_tracker.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/query/compiler/logical_model/sort_pattern/sort_pattern.h"
#include "mongo/db/query/compiler/physical_model/query_solution/stage_types.h"
#include "mongo/util/modules.h"
#include "mongo/util/scopeguard.h"

#include <cstdint>
#include <memory>

#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo {

/**
 * Sorts the input received from the child according to the sort pattern provided. If
 * 'addSortKeyMetadata' is true, then also attaches the sort key as metadata. This could be consumed
 * downstream for a sort-merge on a merging node, or by a $meta:"sortKey" expression.
 *
 * Concrete implementations derive from this abstract base class by implementing methods for
 * spooling and unspooling.
 */
class SortStage : public PlanStage {
public:
    static constexpr const char* kStageType = "SORT";

    SortStage(boost::intrusive_ptr<ExpressionContext> expCtx,
              WorkingSet* ws,
              SortPattern sortPattern,
              bool addSortKeyMetadata,
              std::unique_ptr<PlanStage> child);

    /**
     * Loads the WorkingSetMember pointed to by 'wsid' into the set of objects being sorted. This
     * should be called repeatedly until all documents are loaded, followed by a single call to
     * 'loadingDone()'. Illegal to call after 'loadingDone()' has been called.
     */
    virtual void spool(WorkingSetID wsid) = 0;

    /**
     * Indicates that all documents to be sorted have been loaded via 'spool()'. This method must
     * not be called more than once.
     */
    virtual void loadingDone() = 0;

    /**
     * Returns an id referring to the next WorkingSetMember in the sorted stream of results.
     *
     * If there is another WSM, the id is returned via the out-parameter and the return value is
     * PlanStage::ADVANCED. If there are no more documents remaining in the sorted stream, returns
     * PlanStage::IS_EOF, and 'out' is left unmodified.
     *
     * Illegal to call before 'loadingDone()' has been called.
     */
    virtual StageState unspool(WorkingSetID* out) = 0;

    StageState doWork(WorkingSetID* out) final;

    std::unique_ptr<PlanStageStats> getStats() final;

    void attachNewYieldPolicy(PlanYieldPolicy* yieldPolicy) final;

    [[MONGO_MOD_PRIVATE]] uint64_t numYieldPolicyYieldsForTest() const {
        return _numYieldPolicyYields;
    }

    [[MONGO_MOD_PRIVATE]] const SimpleMemoryUsageTracker& getMemoryUsageTracker_forTest() const {
        return _memoryTracker;
    }

protected:
    class ClassicStageSortInterruptChecker final : public SortInterruptChecker {
    public:
        explicit ClassicStageSortInterruptChecker(SortStage* stage) : _stage(stage) {}

    private:
        void checkForInterrupt() final {
            _stage->checkForInterruptAndYield();
        }

        SortStage* _stage;
    };

    // Not owned by us.
    WorkingSet* _ws;

    const SortKeyGenerator _sortKeyGen;

    const bool _addSortKeyMetadata;

    SimpleMemoryUsageTracker _memoryTracker;

    // Set while forced spilling is executing on a potentially saved executor.
    bool _forceSpillInProgress = false;

private:
    void checkForInterruptAndYield();

    // Owns any active input before a yield. Classic saves children before the current stage, so
    // this must happen before PlanYieldPolicy starts saving the plan.
    virtual void makeActiveInputOwned() = 0;

    PlanYieldPolicy* _yieldPolicy = nullptr;

    // Counts only yields initiated by this stage, unlike CommonStats::yields which also counts
    // saves initiated by ancestor stages.
    uint64_t _numYieldPolicyYields = 0;

    // Whether or not we have finished loading data into '_sortExecutor'.
    bool _populated = false;
};

/**
 * Generic sorting implementation which can handle sorting any WorkingSetMember, including those
 * that have RecordIds, metadata, or which represent index keys.
 */
class SortStageDefault final : public SortStage {
public:
    SortStageDefault(boost::intrusive_ptr<ExpressionContext> expCtx,
                     WorkingSet* ws,
                     SortPattern sortPattern,
                     uint64_t limit,
                     uint64_t maxMemoryUsageBytes,
                     bool addSortKeyMetadata,
                     std::unique_ptr<PlanStage> child);

    void spool(WorkingSetID wsid) final;

    void loadingDone() final;

    StageState unspool(WorkingSetID* out) final;

    StageType stageType() const final {
        return STAGE_SORT_DEFAULT;
    }

    bool isEOF() const final {
        return _sortExecutor.isEOF();
    }

    const SpecificStats* getSpecificStats() const final {
        return &_sortExecutor.stats();
    }

    uint64_t spilledKeyValuePairsForTest() const {
        return _sortExecutor.spilledKeyValuePairsForTest();
    }

    void doForceSpill() final {
        _forceSpillInProgress = true;
        ScopeGuard forceSpillGuard([this] { _forceSpillInProgress = false; });
        _sortExecutor.forceSpill();
    }

private:
    void makeActiveInputOwned() final {
        if (_activeInput) {
            _activeInput->makeOwned();
        }
    }

    SortExecutor<SortableWorkingSetMember> _sortExecutor;
    SortableWorkingSetMember* _activeInput = nullptr;
};

/**
 * Optimized sorting implementation which can be used for WorkingSetMembers in a fetched state that
 * have no metadata. This implementation is faster but less general than WorkingSetMemberSortStage.
 *
 * For performance, this implementation discards record ids and returns WorkingSetMembers in the
 * OWNED_OBJ state. Therefore, this sort implementation cannot be used if the plan requires the
 * record id to be preserved (e.g. for update or delete plans, where an ancestor stage needs to
 * refer to the record in order to perform a write).
 */
class SortStageSimple final : public SortStage {
public:
    SortStageSimple(boost::intrusive_ptr<ExpressionContext> expCtx,
                    WorkingSet* ws,
                    SortPattern sortPattern,
                    uint64_t limit,
                    uint64_t maxMemoryUsageBytes,
                    bool addSortKeyMetadata,
                    std::unique_ptr<PlanStage> child);

    void spool(WorkingSetID wsid) final;

    void loadingDone() final;

    StageState unspool(WorkingSetID* out) final;

    StageType stageType() const final {
        return STAGE_SORT_SIMPLE;
    }

    bool isEOF() const final {
        return _sortExecutor.isEOF();
    }

    const SpecificStats* getSpecificStats() const final {
        return &_sortExecutor.stats();
    }

    void doForceSpill() final {
        _forceSpillInProgress = true;
        ScopeGuard forceSpillGuard([this] { _forceSpillInProgress = false; });
        _sortExecutor.forceSpill();
    }

private:
    void makeActiveInputOwned() final {
        if (_activeInput) {
            _activeInput->makeOwned();
        }
    }

    SortExecutor<BSONObj> _sortExecutor;
    BSONObj* _activeInput = nullptr;
};

}  // namespace mongo
