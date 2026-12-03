// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/exec/sbe/stages/stages.h"
#include "mongo/db/exec/sbe/util/debug_print.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/query/compiler/optimizer/cost_based_ranker/estimates_storage.h"
#include "mongo/db/query/compiler/physical_model/query_solution/query_solution.h"
#include "mongo/db/query/explain_options.h"
#include "mongo/db/query/explain_policy.h"
#include "mongo/db/query/plan_cache/plan_cache_debug_info.h"
#include "mongo/db/query/plan_explainer.h"
#include "mongo/db/query/plan_ranking/plan_selection_strategy.h"
#include "mongo/db/query/plan_summary_stats.h"
#include "mongo/db/query/q_error_recorder_factory.h"
#include "mongo/db/query/sbe_plan_ranker.h"
#include "mongo/db/query/stage_builder/sbe/builder_data.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/duration.h"
#include "mongo/util/modules.h"

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <boost/none.hpp>
#include <boost/optional/optional.hpp>

namespace mongo {

/**
 * Helper class to structure information needed to display 'rejected' SBE plans for join
 * optimization.
 */
struct JoinOptPlan {
    // Note: these fields are owned here.
    std::unique_ptr<QuerySolution> soln;
    std::unique_ptr<sbe::PlanStage> stage;
    stage_builder::PlanStageData data;
};

class PlanExplainerSBEBase : public PlanExplainer {
public:
    PlanExplainerSBEBase(const sbe::PlanStage* root,
                         const stage_builder::PlanStageData* data,
                         const QuerySolution* solution,
                         bool isMultiPlan,
                         bool isCachedPlan,
                         boost::optional<size_t> cachedPlanHash,
                         std::shared_ptr<const plan_cache_debug_info::DebugInfoSBE> debugInfo,
                         RemoteExplainVector* remoteExplains,
                         bool usedJoinOpt = false,
                         cost_based_ranker::EstimateMap estimates = {},
                         std::vector<JoinOptPlan> rejectedPlans = {},
                         boost::optional<PlanSelectionStrategy> planSelectionStrategy = boost::none,
                         boost::optional<size_t> preExtensionWinningPlanHash = boost::none);

    bool isSbeExplainer() const final {
        return true;
    }
    bool areThereRejectedPlansToExplain() const final {
        return _isMultiPlan;
    }
    bool isFromCache() const {
        return _isFromPlanCache;
    }
    bool matchesCachedPlan() const;
    std::string getPlanSummary() const final;
    std::vector<std::string> getExplainPlanSummary() const final;
    void doGetSummaryStats(PlanSummaryStats* statsOut) const final;
    boost::optional<PlanSelectionStrategy> getPlanSelectionStrategy() const final {
        return _planSelectionStrategy;
    }
    void getSecondarySummaryStats(const NamespaceString& secondaryColl,
                                  PlanSummaryStats* statsOut) const override;

    /**
     * Describes the single SBE plan this explainer holds, in the legacy node shape. The V3 shape
     * is assembled by PlanExplainerClassicRuntimePlannerForSBE.
     */
    std::vector<ExplainPlanEntry> getPlanEntries(
        const ExplainPolicy& policy,
        PlanStatsFormat format,
        PlanSelectionStrategy decidingPlanRanker) const override;

    static BSONObj buildExecPlanDebugInfo(const sbe::PlanStage* root,
                                          const stage_builder::PlanStageData* data,
                                          size_t lengthCap,
                                          bool printBytecode) {
        tassert(10111200, "encountered unexpected missing sbe plan stage root", root);
        tassert(10111201, "encountered unexpected missing sbe plan stage data", data);
        BSONObjBuilder bob;
        std::string slots = data->debugString(lengthCap);
        if (static_cast<size_t>(bob.len()) + slots.size() > lengthCap) {
            bob.append("warning", "exceeded explain BSON size cap");
            return bob.obj();
        }
        bob.append("slots", slots);
        if (static_cast<size_t>(bob.len()) >= lengthCap) {
            bob.append("warning", "exceeded explain BSON size cap");
            return bob.obj();
        }
        // TODO can put lengthCap on debugPrintInfo as well.
        sbe::DebugPrintInfo debugPrintInfo = {.printBytecode = printBytecode};
        std::string stages = sbe::DebugPrinter().print(*root, debugPrintInfo);
        if (static_cast<size_t>(bob.len()) + stages.size() > lengthCap) {
            bob.append("warning", "exceeded explain BSON size cap");
            return bob.obj();
        }
        bob.append("stages", stages);
        return bob.obj();
    }

protected:
    /**
     * See PlanExplainerImpl::makeQErrorRecorder. Note that '_isMultiPlan' is not the condition to
     * test: it is true whenever a classic runtime planner ran, including when it only measured a
     * CBR-chosen plan's 'works' for the plan cache. The selection strategy is what says who
     * actually picked the winner.
     */
    std::unique_ptr<QErrorRecorder> makeQErrorRecorder(OperationContext* opCtx) const final {
        if (_isFromPlanCache || !isQErrorEligiblePlanSelectionStrategy()) {
            return nullptr;
        }
        return makeSbeQErrorRecorder(opCtx, _root, _solution, _estimates);
    }

    boost::optional<BSONArray> buildRemotePlanInfo() const;

    // These fields are are owned elsewhere (e.g. the PlanExecutor or CandidatePlan).
    const sbe::PlanStage* _root{nullptr};
    const stage_builder::PlanStageData* _rootData{nullptr};

    // This field is owned here and has keys corresponding to nodes in PlanExplainer::_solution.
    cost_based_ranker::EstimateMap _estimates;

    const bool _isMultiPlan{false};
    const bool _isFromPlanCache{false};
    const bool _usedJoinOpt{false};
    const boost::optional<PlanSelectionStrategy> _planSelectionStrategy{boost::none};
    const boost::optional<size_t> _cachedPlanHash{boost::none};
    // Winning solution's hash before pipeline extension; see PlanExplainerData. Reported as
    // 'solutionHashUnstable' so the winning plan can be re-selected with forcedPlanSolutionHash.
    const boost::optional<size_t> _preExtensionWinningPlanHash{boost::none};
    // Pre-computed debugging info so we don't necessarily have to collect them from QuerySolution.
    // All plans recovered from the same cached entry share the same debug info.
    const std::shared_ptr<const plan_cache_debug_info::DebugInfoSBE> _debugInfo;
    const RemoteExplainVector* _remoteExplains;

    // Plans enumerated by join optimization that weren't chosen for execution.
    std::vector<JoinOptPlan> _rejectedPlansForJoinOpt;
};
class PlanExplainerClassicRuntimePlannerForSBE final : public PlanExplainerSBEBase {
public:
    PlanExplainerClassicRuntimePlannerForSBE(
        const sbe::PlanStage* root,
        const stage_builder::PlanStageData* data,
        const QuerySolution* solution,
        bool isMultiPlan,
        bool isCachedPlan,
        boost::optional<size_t> cachedPlanHash,
        std::shared_ptr<const plan_cache_debug_info::DebugInfoSBE> debugInfo,
        std::unique_ptr<PlanStage> classicRuntimePlannerStage,
        RemoteExplainVector* remoteExplains,
        bool usedJoinOpt = false,
        std::vector<JoinOptPlan> rejectedPlans = {},
        boost::optional<PlanExplainerData> maybeExplainData = boost::none,
        boost::optional<PlanSelectionStrategy> planSelectionStrategy = boost::none);

    PlanStatsDetails getWinningPlanTrialStats() const final;

    /**
     * The per-plan view for a query run through SBE.
     */
    std::vector<ExplainPlanEntry> getPlanEntries(
        const ExplainPolicy& policy,
        PlanStatsFormat format,
        PlanSelectionStrategy decidingPlanRanker) const final;

    boost::optional<CeSamplingMetadataMap> getCeSamplingMetadata() const override;
    boost::optional<FieldStatsMetadataMap> getFieldStatsMetadata() const override;
    boost::optional<uint32_t> getJoinPlanCacheKeyHash() const override;
    boost::optional<std::vector<NamespaceString>> getJoinCollectionsWithoutPageCount()
        const override;
    boost::optional<PlanRankerReason> getPlanRankerReason() const override {
        return _planRankerReason;
    }

private:
    /**
     * The legacy-shaped per-plan view: the SBE winner as PlanExplainerSBEBase describes it,
     * followed by the rejected candidates.
     */
    std::vector<ExplainPlanEntry> _getPlanEntriesLegacy(const ExplainPolicy& policy) const;

    /**
     * Serializes 'solution' into a V3 plan entry using the QuerySolution-derived node shape. Used
     * for the plans that never ran a multi-planning trial, so the entry carries no trial
     * statistics.
     */
    ExplainPlanEntry makeQsnPlanEntry(const QuerySolution& solution,
                                      const ExplainPolicy& policy,
                                      const cost_based_ranker::EstimateMap& estimates) const;

    /**
     * Attaches the SBE-only, winner-only content (the compiled SBE tree) to the first entry of
     * 'entries'. A no-op on an empty vector.
     */
    void attachWinnerSbeInfo(const ExplainPolicy& policy,
                             std::vector<ExplainPlanEntry>& entries) const;

    // Using a pointer to a MultiPlanStage, we can create a classic PlanExplainerImpl from which we
    // can extract the necessary information regarding the classic multi-planner's trial period
    // using the same format as we would for the classic engine.
    const std::unique_ptr<PlanStage> _classicRuntimePlannerStage;
    boost::optional<CeSamplingMetadataMap> _ceSamplingMetadata;
    boost::optional<FieldStatsMetadataMap> _fieldStatsMetadata;
    boost::optional<uint32_t> _joinPlanCacheKeyHash;
    // Copied out of the incoming PlanExplainerData for the same reason as the two fields above: the
    // data is moved into the embedded classic explainer, which does not exist on every path.
    boost::optional<PlanRankerReason> _planRankerReason;
    boost::optional<std::vector<NamespaceString>> _joinCollectionsWithoutPageCount;
    // Do not call getCeSamplingMetadata() on this explainer; it returns boost::none because
    // ceSamplingMetadata is copied into _ceSamplingMetadata above. Callers should use
    // getCeSamplingMetadata() on PlanExplainerClassicRuntimePlannerForSBE instead.
    const std::unique_ptr<PlanExplainer> _classicRuntimePlannerExplainer;
};

/**
 * Renders 'stats' into 'bob' in the same shape explain uses for the "executionStages" field of its
 * "executionStats" section. 'topLevelBob' is the builder for the whole explain output, and is only
 * read, to stop recursing once the output has grown past the explain size limit; pass 'bob' itself
 * if there is no enclosing object.
 *
 * Exposed for testing and benchmarking purposes.
 */
void statsToBSON(const sbe::PlanStageStats* stats,
                 BSONObjBuilder* bob,
                 const BSONObjBuilder* topLevelBob);

// Exposed only for testing purposes.
void statsToBSON(const QuerySolutionNode* node,
                 BSONObjBuilder* bob,
                 const BSONObjBuilder* topLevelBob,
                 const cost_based_ranker::EstimateMap& estimates = {},
                 std::uint32_t currentDepth = 0);

/**
 * Serializes the QuerySolution tree rooted at 'node' in the V3 explain node shape.
 *
 * 'topLevelBob' tracks the size of the overall explain object for the size guard.
 */
void statsToBsonV3(const QuerySolutionNode* node,
                   const ExplainPolicy& explainPolicy,
                   const cost_based_ranker::EstimateMap& estimates,
                   BSONObjBuilder* bob,
                   const BSONObjBuilder* topLevelBob,
                   std::uint32_t currentDepth = 0);
}  // namespace mongo
