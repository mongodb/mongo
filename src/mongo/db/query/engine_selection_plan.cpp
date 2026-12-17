// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#include "mongo/db/query/engine_selection_plan.h"

#include "mongo/db/feature_flag.h"
#include "mongo/db/incremental_feature_rollout.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/query/query_solution_analyzer.h"
#include "mongo/logv2/log.h"
#include "mongo/util/fail_point.h"

#include <string_view>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo {

using namespace query_solution_analyzer;

// Test-only failpoint that overrides plan-based engine selection using index names. When active,
// if the winning plan's IXSCAN uses the index named "sbe", SBE is forced; if it uses
// the index named "classic", classic is forced. This overrides the normal rules
// (GROUP/LOOKUP -> SBE, etc.) and exists solely to let JS tests exercise cross-engine replanning
// where a cached plan for one engine is evicted and replaced by one that uses the other engine.
MONGO_FAIL_POINT_DEFINE(engineSelectionOverrideByIndexName);

namespace {

// Builds a state machine rule that matches the enabled local-side data access patterns for
// $lookup-$unwind (LU), gated by the three local access-plan IFR flags.
StateMachine makeLookupUnwindRule(IncrementalFeatureRolloutContext& ifrContext) {
    const bool collscanEnabled =
        ifrContext.getSavedFlagValue(feature_flags::gFeatureFlagSbeEqLookupUnwindLocalCollscan);
    const bool ixscanFetchEnabled =
        ifrContext.getSavedFlagValue(feature_flags::gFeatureFlagSbeEqLookupUnwindLocalIxscanFetch);
    const bool complexEnabled = ifrContext.getSavedFlagValue(
        feature_flags::gFeatureFlagSbeEqLookupUnwindLocalComplexDataAccessPlans);
    static constexpr int kMaxBranchesInSbe = 100;

    StateMachine sm;
    int state = sm.getStartState();

    if (collscanEnabled) {
        state = sm.addState(sm.getStartState(), STAGE_COLLSCAN, 0);
        sm.addMatch(state);
    }

    // Both ixscanFetch and complex patterns share a FETCH transition from the start state, so they
    // are grouped here to ensure that transition is added only once.
    if (ixscanFetchEnabled || complexEnabled) {
        const int fetch_state = sm.addState(sm.getStartState(), STAGE_FETCH, 0);

        // Ixscan + Fetch
        if (ixscanFetchEnabled) {
            state = sm.addState(fetch_state, STAGE_IXSCAN, 0);
            sm.addMatch(state);
        }

        if (complexEnabled) {
            // Ixscan + Sort (SortNodeDefault) + Fetch
            {
                state = sm.addState(
                    fetch_state, STAGE_SORT_DEFAULT, 0, PredicateType::kSortWithoutAbsorbedLimit);
                state = sm.addState(state, STAGE_IXSCAN, 0);
                sm.addMatch(state);
            }

            // Ixscan + Or + Fetch
            {
                state = sm.addState(fetch_state, STAGE_OR, 0);
                state = sm.addState(state, STAGE_IXSCAN, Range(0, kMaxBranchesInSbe));
                sm.addMatch(state);
            }

            // Ixscan + SortedMerge + Fetch
            {
                state = sm.addState(fetch_state, STAGE_SORT_MERGE, 0);
                state = sm.addState(state, STAGE_IXSCAN, Range(0, kMaxBranchesInSbe));
                sm.addMatch(state);
            }
        }
    }
    return sm;
}

// Builds a state machine rule that matches a forward, unbounded COLLSCAN over
// a non-clustered collection, which may apply a filter, optionally under a SORT.
StateMachine makeCollScanFindLayerRule() {
    static constexpr auto kCollScanPredicate = PredicateType::kForwardUnboundedNonClusteredCollScan;

    StateMachine sm;
    sm.addMatch(sm.addState(sm.getStartState(), STAGE_COLLSCAN, 0, kCollScanPredicate));

    const int sortDefaultState = sm.addState(sm.getStartState(), STAGE_SORT_DEFAULT, 0);
    sm.addMatch(sm.addState(sortDefaultState, STAGE_COLLSCAN, 0, kCollScanPredicate));

    const int sortSimpleState = sm.addState(sm.getStartState(), STAGE_SORT_SIMPLE, 0);
    sm.addMatch(sm.addState(sortSimpleState, STAGE_COLLSCAN, 0, kCollScanPredicate));

    sm.shrinkToFit();
    return sm;
}

/**
 * Returns true if the main collection has enough documents for a collection scan to run in SBE on
 * its own.
 */
bool isEligibleForCollScanInSbe(const QueryKnobConfiguration& knobs,
                                const CollectionPtr& mainCollection) {
    const long long minNumRecords = knobs.getMinCollSizeForSbeCollScan();
    return minNumRecords == 0 ||
        (mainCollection &&
         mainCollection->getRecordStore()->approximateNumRecords() >= minNumRecords);
}

/**
 * This pattern matches when SBE must be used for the input plan. The matched node points to the
 * top of the section that will be pushed down to SBE.
 *
 * An $LU stage is only pushed down if it is the first SBE-eligible stage. When an $LU is pushed
 * down, no further stages are pushed.
 *
 * When no pipeline stage requires SBE, a find layer matched by makeCollScanFindLayerRule() is still
 * pushed down on its own if `featureFlagCollscansInSbe` is enabled and the collection has at least
 * internalQueryMinCollSizeForSbeCollScan documents, leaving every stage above it in classic.
 */
class PlanPushdownSelector {
public:
    PlanPushdownSelector(bool containsLuPattern,
                         bool isCollScanFindLayer,
                         const QuerySolutionNode* dataAccessNode,
                         IncrementalFeatureRolloutContext& ifrContext)
        : _containsLuPattern(containsLuPattern),
          _isCollScanFindLayer(isCollScanFindLayer),
          _dataAccessNode(dataAccessNode),
          _ifrContext(ifrContext) {}

    void preVisit(RuleEngine&, const GroupNode& node, size_t) {
        preVisitBase(node);
        setSbeStatus(SbeStatus::kEnabled, node);
    }

    void preVisit(RuleEngine&, const EqLookupNode& node, size_t) {
        preVisitBase(node);

        if (!node.unwindSpec) {
            // $lookup case.
            setSbeStatus(SbeStatus::kEnabled, node);
            return;
        }

        // $lookup + $unwind case.
        if (_canPushDownLu(node)) {
            // This LU node becomes the top of the SBE section, regardless of what
            // is above it. We only push down LU on it's own, no further stages.
            _cutPoint = &node;
            setSbeStatus(SbeStatus::kEnabled, node);
        } else {
            // Reset the cut point, since if this LU is not eligible for pushdown
            // we cannot push this or anything above to SBE. As we keep traversing
            // down we may find stages to push down.
            setSbeStatus(SbeStatus::kDisabled, node);
            _cutPoint = nullptr;
        }
    }

    void preVisit(RuleEngine& engine, const QuerySolutionNode& node, size_t) {
        preVisitBase(node);
    }

    void finish(RuleEngine& engine) {
        // If we decided to enable SBE during traversal, match on the cut point. Otherwise,
        // our final check before we fail to match is to check if the find layer is SBE
        // eligible on its own (collscan).
        if (_sbeStatus == SbeStatus::kEnabled && _cutPoint) {
            engine.match(_cutPoint);
        } else if (_isCollScanFindLayer &&
                   _ifrContext.getSavedFlagValue(feature_flags::gFeatureFlagCollscansInSbe)) {
            LOGV2_DEBUG(14125700,
                        5,
                        "Engine selection: pushing down the collection scan find layer on its own",
                        "node"_attr = redact(_dataAccessNode->toString()));
            engine.match(_dataAccessNode);
        }
    }

private:
    enum class SbeStatus { kDisabled, kEnabled };

    void setSbeStatus(SbeStatus newStatus, const QuerySolutionNode& currentNode) {
        static const auto statusToString = [](SbeStatus status) {
            return status == SbeStatus::kEnabled ? "enabled" : "disabled";
        };

        if (_sbeStatus != newStatus) {
            LOGV2_DEBUG(13022700,
                        5,
                        "Engine selection: _sbeStatus changed during QSN analysis",
                        "oldValue"_attr = statusToString(_sbeStatus),
                        "newValue"_attr = statusToString(newStatus),
                        "node"_attr = redact(currentNode.toString()));
            _sbeStatus = newStatus;
        }
    }

    // Allows LU to be pushed down if:
    //  - The LU is directly above the local access path with no other stages (group/lookup) in
    //    between.
    //  - The local access path is an approved plan pattern.
    //  - The "as" path is a top-level field and the $unwind has no 'includeArrayIndex', so that
    //    the LU's only change to the local document is setting one top-level field.
    //  - The flag of the join strategy is on.
    //  - The efficient result materializer flag is on, so the executor builds the LU's result.
    bool _canPushDownLu(const EqLookupNode& node) const {
        return _containsLuPattern && node.children[0].get() == _dataAccessNode &&
            node.joinField.getPathLength() == 1 && !node.unwindSpec->indexPath &&
            _isStrategyEnabled(node.lookupStrategy) &&
            _ifrContext.getSavedFlagValue(
                feature_flags::gFeatureFlagSbeEfficientBoundaryMaterialization);
    }

    // Returns true if the IFR flag for the given LU join strategy is enabled, meaning the strategy
    // is eligible for SBE pushdown.
    bool _isStrategyEnabled(EqLookupNode::LookupStrategy strategy) const {
        switch (strategy) {
            case EqLookupNode::LookupStrategy::kHashJoin:
                return _ifrContext.getSavedFlagValue(
                    feature_flags::gFeatureFlagSbeEqLookupUnwindHashJoin);
            case EqLookupNode::LookupStrategy::kIndexedLoopJoin:
                return _ifrContext.getSavedFlagValue(
                    feature_flags::gFeatureFlagSbeEqLookupUnwindIndexedLoopJoin);
            case EqLookupNode::LookupStrategy::kNestedLoopJoin:
                return _ifrContext.getSavedFlagValue(
                    feature_flags::gFeatureFlagSbeEqLookupUnwindNestedLoopJoin);
            case EqLookupNode::LookupStrategy::kDynamicIndexedLoopJoin:
                return _ifrContext.getSavedFlagValue(
                    feature_flags::gFeatureFlagSbeEqLookupUnwindDynamicIndexedLoopJoin);
            // The foreign collection doesn't exist, so the join produces no rows — semantically
            // equivalent to NLJ with an empty inner side. Gate it by the same flag so operators
            // can disable both failure modes together.
            case EqLookupNode::LookupStrategy::kNonExistentForeignCollection:
                return _ifrContext.getSavedFlagValue(
                    feature_flags::gFeatureFlagSbeEqLookupUnwindNestedLoopJoin);
        }
        MONGO_UNREACHABLE;
    }

    // 'true' when the solution tree contains a LookupUnwind access plan pattern, 'false' otherwise.
    bool _containsLuPattern = false;

    // 'true' when the find layer is a collscan or collscan-sort over a collection with at least
    // internalQueryMinCollSizeForSbeCollScan documents.
    bool _isCollScanFindLayer = false;

    // The root of the data access plan, which the pipeline stages were added on top of.
    const QuerySolutionNode* _dataAccessNode;

    // Used to read strategy IFR flags with per-operation snapshot semantics.
    IncrementalFeatureRolloutContext& _ifrContext;

    // Indicates whether the query (either as a whole or after a cut) must be executed in SBE or
    // not. It's set to true by nodes that trigger SBE usage (e.g. GroupNode or EqLookupNode;
    // both $lookup and $lookup+$unwind are represented as EqLookupNode).
    SbeStatus _sbeStatus = SbeStatus::kDisabled;

    // Represents the topmost QSN that must run in SBE. This is chosen so as to leave out the nodes
    // with disabled patterns.
    const QuerySolutionNode* _cutPoint = nullptr;

    void preVisitBase(const QuerySolutionNode& node) {
        if (!_cutPoint) {
            _cutPoint = &node;
        }
    }
};

static_assert(HasPreVisit<PlanPushdownSelector, GroupNode>);
static_assert(HasPreVisit<PlanPushdownSelector, EqLookupNode>);
static_assert(HasPreVisit<PlanPushdownSelector, QuerySolutionNode>);
static_assert(HasFinish<PlanPushdownSelector>);

/**
 * This rule matches:
 * 1. A query solution that has at least one DISTINCT_SCAN node.
 */
class DistinctScanRule {
public:
    void preVisit(RuleEngine& engine, const DistinctNode& node, size_t) {
        engine.match(&node);
    }
};
static_assert(HasPreVisit<DistinctScanRule, DistinctNode>);

/**
 * This rule matches:
 * 1. A query solution that has at least one IXSCAN, whose selected key pattern contains both a
 * hashed index and a dotted path for it (SERVER-99889).
 */
class HashedIndexScanPatternRule {
public:
    void preVisit(RuleEngine& engine, const IndexScanNode& node, size_t) {
        if (indexHasHashedPathPrefixOfNonHashedPath(node.index.keyPattern)) {
            engine.match(&node);
        }
    }
};
static_assert(HasPreVisit<HashedIndexScanPatternRule, IndexScanNode>);

/**
 * Test-only rule that matches when the plan contains an IXSCAN whose catalog name equals
 * 'targetIndexName'. Used by the engineSelectionOverrideByIndexName failpoint.
 */
class IndexNameRule_ForTest {
public:
    explicit IndexNameRule_ForTest(std::string_view targetIndexName)
        : _targetIndexName(targetIndexName) {}

    void preVisit(RuleEngine& engine, const IndexScanNode& node, size_t) {
        if (node.index.identifier.catalogName == _targetIndexName) {
            engine.match(&node);
        }
    }

private:
    std::string_view _targetIndexName;
};
static_assert(HasPreVisit<IndexNameRule_ForTest, IndexScanNode>);

/**
 * This rule matches:
 * 1. A query solution that has at least one AND_HASH or AND_SORTED node. (SERVER-90818).
 */
class AndHashOrSortedRule {
public:
    void preVisit(RuleEngine& engine, const AndSortedNode& node, size_t) {
        engine.match(&node);
    }
    void preVisit(RuleEngine& engine, const AndHashNode& node, size_t) {
        engine.match(&node);
    }
};
static_assert(HasPreVisit<AndHashOrSortedRule, AndSortedNode>);
static_assert(HasPreVisit<AndHashOrSortedRule, AndHashNode>);
}  // namespace

bool isPlanSbeCompatible(const QuerySolution* solution) {
    const QuerySolutionNode* incompatibleNode = treeSearch(
        solution->root(), DistinctScanRule(), HashedIndexScanPatternRule(), AndHashOrSortedRule());
    if (incompatibleNode) {
        LOGV2_DEBUG(13022704,
                    5,
                    "SBE-incompatible node found",
                    "node"_attr = redact(incompatibleNode->toString()));
    }
    return !incompatibleNode;
}

EngineSelectionResult engineSelectionForPlan(const QuerySolution* solution,
                                             const QuerySolutionNode* dataAccessNode,
                                             const CollectionPtr& mainCollection,
                                             const QueryKnobConfiguration& knobs,
                                             IncrementalFeatureRolloutContext& ifrContext) {
    LOGV2_DEBUG(11986305,
                1,
                "Plan-based engine selection logic invoked.",
                "solution"_attr = redact(solution->toString()));

    // Test-only: when the failpoint is active, override engine selection based on the index name
    // used by the winning plan's IXSCAN. An IXSCAN named "sbe" forces SBE; an IXSCAN named
    // "classic" forces classic. This takes precedence over all other rules.
    if (auto scoped = engineSelectionOverrideByIndexName.scoped();
        MONGO_unlikely(scoped.isActive())) {
        if (treeMatchesAny(
                solution->root(), /*allowEarlyExit=*/true, IndexNameRule_ForTest("sbe"))) {
            return {EngineChoice::kSbe, solution->root()};
        }
        if (treeMatchesAny(
                solution->root(), /*allowEarlyExit=*/true, IndexNameRule_ForTest("classic"))) {
            return {EngineChoice::kClassic, nullptr};
        }
    }

    // TODO SERVER-129910 statically generate LU rule.
    const auto luRule = makeLookupUnwindRule(ifrContext);
    const bool containsLuPattern =
        treeMatchesAny(dataAccessNode, /*allowEarlyExit=*/true, StateMachineMatcher(luRule));
    LOGV2_DEBUG(13022705,
                5,
                "Engine selection analyzed plan for LU pattern",
                "containsLuPattern"_attr = containsLuPattern);

    // TODO SERVER-141235 merge LU and collscan QSN analysis into one pass.
    static const StateMachine kCollScanFindLayerRule = makeCollScanFindLayerRule();
    const bool isCollScanFindLayer = isEligibleForCollScanInSbe(knobs, mainCollection) &&
        treeMatchesAny(dataAccessNode,
                       /*allowEarlyExit=*/true,
                       StateMachineMatcher(kCollScanFindLayerRule));

    const QuerySolutionNode* planPushdownRoot = treeSearch(
        solution->root(),
        PlanPushdownSelector(containsLuPattern, isCollScanFindLayer, dataAccessNode, ifrContext));

    if (planPushdownRoot) {
        LOGV2_DEBUG(13022706,
                    5,
                    "SBE chosen during plan-based engine selection",
                    "root"_attr = redact(planPushdownRoot->toString()));
    } else {
        LOGV2_DEBUG(13022707, 5, "Classic chosen during plan-based engine selection");
    }

    return {planPushdownRoot ? EngineChoice::kSbe : EngineChoice::kClassic, planPushdownRoot};
}

bool indexHasHashedPathPrefixOfNonHashedPath(const BSONObj& keyPattern) {
    boost::optional<std::string_view> hashedPath;
    for (const auto& elt : keyPattern) {
        if (elt.valueStringDataSafe() == "hashed") {
            // Indexes may only contain one hashed field.
            hashedPath = elt.fieldNameStringData();
            break;
        }
    }
    if (hashedPath == boost::none) {
        // No hashed fields in the index.
        return false;
    }
    // Check if 'hashedPath' is a path prefix for any field in the index.
    for (const auto& elt : keyPattern) {
        if (expression::isPathPrefixOf(hashedPath.get(), elt.fieldNameStringData())) {
            return true;
        }
    }
    return false;
}

}  // namespace mongo
