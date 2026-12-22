// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/optimizer/parallelism_planner/parallelism_planner.h"

#include "mongo/db/query/compiler/optimizer/parallelism_planner/op_selector.h"
#include "mongo/db/query/compiler/optimizer/parallelism_planner/required_distribution.h"
#include "mongo/db/query/query_request_helper.h"
#include "mongo/db/repl/read_concern_args.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo::parallelism_planner {

namespace {

/**
 * For a plan that is a single chain of nodes, returns a pointer to the shallowest node that is
 * parallelizable and has only parallelizable nodes below it. Returns nullptr if no such node
 * exists.
 */
const QuerySolutionNode* parallelPrefixRoot(const QuerySolutionNode& root) {
    const QuerySolutionNode* prefix = nullptr;
    for (const QuerySolutionNode* currNode = &root; currNode;
         currNode = currNode->children.empty() ? nullptr : currNode->children[0].get()) {
        // Nodes with multiple children (e.g. index intersection) are not yet supported.
        if (currNode->children.size() > 1) {
            return nullptr;
        }

        switch (currNode->parallelEligibility()) {
            case ParallelEligibility::kDisallowed:
                return nullptr;
            case ParallelEligibility::kSerialOnly:
                prefix = nullptr;
                break;
            case ParallelEligibility::kParallelizable:
                if (!prefix) {
                    prefix = currNode;
                }
                break;
        }
    }
    // A serial-only node resets the prefix to nullptr, so it is only set if it reaches down to the
    // leaf.
    return prefix;
}

/**
 * Whether the find command has a '$natural' hint or sort. A backward scan is already excluded by
 * CollectionScanNode's eligibility.
 */
bool requestsNaturalOrder(const CanonicalQuery& cq) {
    const auto& findCommand = cq.getFindCommandRequest();
    return findCommand.getHint()[query_request_helper::kNaturalSortField] ||
        findCommand.getSort()[query_request_helper::kNaturalSortField];
}

/**
 * Returns a ParallelPlanReason indicating why the plan should or should not be parallelized.
 */
ParallelPlanReason shouldParallelize(const CanonicalQuery& cq,
                                     const MultipleCollectionAccessor& collections,
                                     bool querySettingsApplied,
                                     const QuerySolution& solution) {
    const auto& expCtx = cq.getExpCtx();
    const auto& knobs = expCtx->getQueryKnobConfiguration();
    if (!knobs.isParallelQueryEnabled() || knobs.getMaxDegreeOfParallelism() <= 1) {
        return ParallelPlanReason::kQueryKnob;
    }

    // Linearizable reads must run serially on the primary, so do not build a parallel plan.
    if (repl::ReadConcernArgs::get(expCtx->getOperationContext()).getLevel() ==
        repl::ReadConcernLevel::kLinearizableReadConcern) {
        return ParallelPlanReason::kLinearizableReadConcern;
    }

    // The parallel plan cannot yet track where a pipeline extension starts. A non-leading $match
    // is pushed down as an extension and would otherwise look eligible.
    // TODO SERVER-138512 Support for extensions.
    if (!solution.root() || solution.hasExtension()) {
        return ParallelPlanReason::kUnsupportedNode;
    }

    // A '$natural' hint or sort asks for the scan order that a parallel plan would not preserve.
    // Query settings index hints may do so too (e.g. allowedIndexes: [{$natural: 1}]), so stay
    // serial whenever any were applied.
    if (requestsNaturalOrder(cq) || querySettingsApplied) {
        return ParallelPlanReason::kRequiresNaturalOrder;
    }

    // A singleBatch query returns at most one batch, so it does not benefit from parallel workers.
    if (cq.getFindCommandRequest().getSingleBatch()) {
        return ParallelPlanReason::kSingleBatch;
    }

    // The catalog gate: only parallelize if the main collection exists and its data size exceeds
    // the minimum threshold.
    const auto& mainCollection = collections.getMainCollection();
    if (!mainCollection) {
        return ParallelPlanReason::kCollectionSize;
    }
    // A capped collection returns documents in insertion order without a sort, which a parallel
    // plan would not preserve.
    if (mainCollection->isCapped()) {
        return ParallelPlanReason::kRequiresNaturalOrder;
    }
    if (!knobs.isBypassParallelGatesEnabled() &&
        mainCollection->dataSize(cq.getExpCtx()->getOperationContext()) <
            knobs.getParallelQueryMinCollectionSizeBytes()) {
        return ParallelPlanReason::kCollectionSize;
    }
    return ParallelPlanReason::kPassedHeuristicGates;
}

/**
 * Returns the parallel plan for 'serialRoot' for the prefix of the plan which is parallelizable.
 *
 * Nodes above 'parallelEligiblePrefix' are left unchanged and run serially.
 */
std::unique_ptr<QuerySolutionNode> buildParallelPlan(
    const QuerySolutionNode& serialRoot,
    const QuerySolutionNode& parallelEligiblePrefix,
    const ParallelismPlannerContext& ctx) {
    tassert(13623301, "buildParallelPlan() called with a serial context", ctx.maxDoP() > 1);

    auto root = serialRoot.clone();

    // Walk the serial plan and its copy together, down to the copy of the prefix.
    const QuerySolutionNode* serial = &serialRoot;
    std::unique_ptr<QuerySolutionNode>* slot = &root;
    while (serial != &parallelEligiblePrefix) {
        tassert(13797000,
                "the parallel prefix is not in the plan, or its copy does not have the same shape",
                serial->children.size() == 1 && (*slot)->children.size() == 1);
        serial = serial->children[0].get();
        slot = &(*slot)->children[0];
    }
    std::unique_ptr<QuerySolutionNode>& cloneParallelPrefix = *slot;

    // Phase 1: Select parallel physical operators.
    selectPhysicalOperators(cloneParallelPrefix, ctx);

    // Phase 2: Annotate each node with the distribution it produces, inserting exchange operators
    // wherever a child does not satisfy its parent's requirement.
    planDistribution(*cloneParallelPrefix, ctx);

    // The prefix must be unpartitioned, as whatever consumes it, whether the serial suffix or the
    // query result, expects a single stream.
    const auto prefixType = cloneParallelPrefix->distribution().type;
    tassert(13623103,
            "a replicated plan root cannot be gathered",
            prefixType != DistributionType::Replicated);
    if (prefixType != DistributionType::Unpartitioned) {
        cloneParallelPrefix = insertExchangeFor(std::move(cloneParallelPrefix),
                                                RequiredDistribution::unpartitioned());
    }
    return root;
}

}  // namespace

std::unique_ptr<QuerySolution> addParallelPlan(const CanonicalQuery& cq,
                                               const MultipleCollectionAccessor& collections,
                                               bool querySettingsApplied,
                                               std::unique_ptr<QuerySolution>&& solution) {
    const auto reason = shouldParallelize(cq, collections, querySettingsApplied, *solution);
    if (reason != ParallelPlanReason::kPassedHeuristicGates) {
        solution->setParallelPlanExplain({ParallelPlanDecision::kSerial, reason});
        return std::move(solution);
    }

    // Extract the eligible parallel prefix if one exists.
    const auto* prefixRoot = parallelPrefixRoot(*solution->root());
    if (!prefixRoot) {
        solution->setParallelPlanExplain(
            {ParallelPlanDecision::kSerial, ParallelPlanReason::kUnsupportedNode});
        return std::move(solution);
    }
    const ParallelismPlannerContext ctx(
        cq.getExpCtx()->getQueryKnobConfiguration().getMaxDegreeOfParallelism());

    // Copy the serial plan, with its parallelizable prefix planned to run on the workers below a
    // gather.
    solution->setParallelRoot(buildParallelPlan(*solution->root(), *prefixRoot, ctx));

    // There is no cost model yet to compare the plans, so having passed every gate is the whole
    // case for the parallel plan.
    solution->setParallelPlanExplain({ParallelPlanDecision::kParallel, reason});

    LOGV2_DEBUG(13623400,
                3,
                "Built a parallel plan",
                "query"_attr = redact(cq.toStringShort()),
                "maxDoP"_attr = ctx.maxDoP(),
                "plan"_attr = redact(solution->parallelRoot()->toString()));
    return std::move(solution);
}

}  // namespace mongo::parallelism_planner
