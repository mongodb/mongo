// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/db/query/planner_analysis.h"

#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/simple_bsonelement_comparator.h"
#include "mongo/db/exec/document_value/document_metadata_fields.h"
#include "mongo/db/exec/index_path_projection.h"
#include "mongo/db/exec/projection_executor_utils.h"
#include "mongo/db/index/geo/s2_common.h"
#include "mongo/db/index/multikey_paths.h"
#include "mongo/db/index_names.h"
#include "mongo/db/matcher/expression.h"
#include "mongo/db/matcher/expression_geo.h"
#include "mongo/db/matcher/match_expression_walker.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/pipeline/field_path.h"
#include "mongo/db/pipeline/sbe_pushdown_util.h"
#include "mongo/db/query/compiler/dependency_analysis/dependencies.h"
#include "mongo/db/query/compiler/dependency_analysis/match_expression_dependencies.h"
#include "mongo/db/query/compiler/logical_model/projection/projection.h"
#include "mongo/db/query/compiler/logical_model/projection/projection_parser.h"
#include "mongo/db/query/compiler/optimizer/index_bounds_builder/index_bounds_builder.h"
#include "mongo/db/query/compiler/optimizer/index_bounds_builder/interval_evaluation_tree.h"
#include "mongo/db/query/compiler/physical_model/index_bounds/index_bounds.h"
#include "mongo/db/query/compiler/physical_model/interval/interval.h"
#include "mongo/db/query/compiler/physical_model/query_solution/query_solution.h"
#include "mongo/db/query/compiler/physical_model/query_solution/stage_types.h"
#include "mongo/db/query/distinct_access.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/query/index_hint.h"
#include "mongo/db/query/max_estimated_scan_bytes_metrics.h"
#include "mongo/db/query/planner_wildcard_helpers.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/query/query_knobs/query_knob_configuration.h"
#include "mongo/db/query/query_planner_common.h"
#include "mongo/db/query/query_request_helper.h"
#include "mongo/logv2/log.h"
#include "mongo/logv2/log_severity_suppressor.h"
#include "mongo/platform/atomic.h"
#include "mongo/util/assert_util.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <set>
#include <string_view>
#include <vector>

#include <s2cellid.h>

#include <boost/cstdint.hpp>
#include <boost/none.hpp>
#include <boost/optional/optional.hpp>
// IWYU pragma: no_include "boost/container/detail/std_fwd.hpp"
// IWYU pragma: no_include "ext/alloc_traits.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery


namespace mongo {

using std::pair;
using std::string;
using std::unique_ptr;
using std::vector;
namespace {

FetchNode* findBatchedFetchCandidate(QuerySolutionNode& root, bool consumerIgnoresOrder) {
    const auto type = root.getType();
    if (isSortStageType(type)) {
        // Blocking sorts, including top-k sorts, consume all input and establish their own order.
        // Reordering input may change which tied documents are returned, but ties are unordered.
        consumerIgnoresOrder = true;
    } else if (type != STAGE_FETCH && type != STAGE_IXSCAN && type != STAGE_SHARDING_FILTER &&
               !isProjectionStageType(type)) {
        // In particular, skip and limit make results depend on input order, while merge sorts
        // and sorted intersections require ordered inputs. A blocking sort below these stages
        // can establish eligibility again. Do not propagate eligibility through unfamiliar or
        // multi-input stages.
        consumerIgnoresOrder = false;
    }
    if (type == STAGE_FETCH) {
        tassert(13611500, "FETCH must have exactly one child", root.children.size() == 1);
        if (consumerIgnoresOrder && root.children[0]->getType() == STAGE_IXSCAN) {
            auto* scan = static_cast<IndexScanNode*>(root.children[0].get());
            // TODO SERVER-138141 Investigate supporting partial indexes
            if (!scan->filter && !scan->index.multikey && !scan->addKeyMetadata &&
                !scan->index.filterExpr) {
                return static_cast<FetchNode*>(&root);
            }
        }
    }
    for (auto& child : root.children) {
        if (auto* candidate = findBatchedFetchCandidate(*child, consumerIgnoresOrder)) {
            return candidate;
        }
    }
    return nullptr;
}

FetchNode* findBatchedFetchCandidate(const CanonicalQuery& query,
                                     const QueryPlannerParams& params,
                                     QuerySolutionNode& root,
                                     bool preserveInputOrder) {
    // Count and distinct plans retain ordinary FETCH nodes for specialized scan rewrites.
    // TODO SERVER-137225: Remove isCountLike() check.
    if (query.isCountLike() || query.getDistinct()) {
        return nullptr;
    }

    // A sort absorbed into the find must retain index order unless the plan itself has a
    // blocking sort. Later pipeline blockers cannot relax the find's ordering requirement.
    const bool callerConsumesAllAndIgnoresOrder =
        (params.mainCollectionInfo.options & QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE) &&
        !query.getSortPattern() && !preserveInputOrder;
    return findBatchedFetchCandidate(root, callerConsumesAllAndIgnoresOrder);
}

bool enableBatchedFetch(const CanonicalQuery& query,
                        const QueryPlannerParams& params,
                        FetchNode& fetch) {
    if (!query.getExpCtx()->getIfrContext()->getSavedFlagValue(
            feature_flags::gFeatureFlagBatchedIndexScanFetch)) {
        return false;
    }

    fetch.batchingHint = FetchNode::BatchingHint::kAllowBatching;
    static_cast<IndexScanNode*>(fetch.children[0].get())->allowBatching = true;
    // Documents can change after the index scan yields. Keep the residual filter intact: scalar
    // fetches validate the index key, including during classic trials.
    fetch.staleKeyFilter = query.getPrimaryMatchExpression()->clone();
    if (!params.mainCollectionInfo.stats.isTimeseries) {
        fetch.staleKeyFilter =
            expression::assumeImpreciseInternalExprNodesReturnTrue(std::move(fetch.staleKeyFilter));
    }
    return true;
}

}  // namespace

void QueryPlannerAnalysis::applyBatchedFetch(const CanonicalQuery& query,
                                             const QueryPlannerParams& params,
                                             QuerySolution& solution) {
    const bool preserveInputOrder = solution.hasNode(STAGE_STREAMING_GROUP);
    const auto boundary = solution.unextendedRootId();
    auto* dataAccess = solution.root();
    if (boundary != kEmptyPlanNodeId) {
        // Only rewrite the original find plan, not foreign $lookup branches or pipeline sorts.
        while (dataAccess->nodeId() != boundary) {
            QuerySolutionNode::assertSupportsLeftMostBranchTraversal(dataAccess);
            dataAccess = dataAccess->children[0].get();
        }
    }
    auto* candidate = findBatchedFetchCandidate(query, params, *dataAccess, preserveInputOrder);
    solution.eligibleForBatchedIndexScanFetch = candidate != nullptr;
    if (candidate && enableBatchedFetch(query, params, *candidate)) {
        // Refresh only the find subtree: foreign $lookup scans can have runtime-only bounds.
        dataAccess->computeProperties();
    }
}

//
// Helpers for bounds explosion AKA quick-and-dirty SERVER-1205.
//

namespace {

// Rate-limits $lookup rejection logging per foreign namespace.
logv2::KeyedSeveritySuppressor<std::string> maxEstimatedScanBytesRejectionLogSeverity{
    Seconds{1}, logv2::LogSeverity::Info(), logv2::LogSeverity::Debug(2)};

/**
 * Walk the tree 'root' and output all leaf nodes into 'leafNodes'.
 */
void getLeafNodes(QuerySolutionNode* root, vector<QuerySolutionNode*>* leafNodes) {
    if (0 == root->children.size()) {
        leafNodes->push_back(root);
    } else {
        for (size_t i = 0; i < root->children.size(); ++i) {
            getLeafNodes(root->children[i].get(), leafNodes);
        }
    }
}

/**
 * Determines if the query solution node 'node' is a FETCH node with an IXSCAN child node.
 */
bool isFetchNodeWithIndexScanChild(const QuerySolutionNode* node) {
    return (STAGE_FETCH == node->getType() && node->children.size() == 1 &&
            STAGE_IXSCAN == node->children[0]->getType());
}

/**
 * Walks the tree 'root' and outputs all nodes that can be considered for explosion for sort.
 * Outputs FETCH nodes with an IXSCAN node as a child as well as singular IXSCAN leaves without a
 * FETCH as a parent into 'explodableNodes'.
 */
void getExplodableNodes(QuerySolutionNode* root, vector<QuerySolutionNode*>* explodableNodes) {
    if (STAGE_IXSCAN == root->getType() || isFetchNodeWithIndexScanChild(root)) {
        explodableNodes->push_back(root);
    } else {
        for (auto&& childNode : root->children) {
            getExplodableNodes(childNode.get(), explodableNodes);
        }
    }
}

/**
 * Returns the IXSCAN node from the tree 'node' that can be either a IXSCAN node or a FETCH node
 * with an IXSCAN node as a child.
 */
const IndexScanNode* getIndexScanNode(const QuerySolutionNode* node) {
    if (STAGE_IXSCAN == node->getType()) {
        return static_cast<const IndexScanNode*>(node);
    } else if (isFetchNodeWithIndexScanChild(node)) {
        return static_cast<const IndexScanNode*>(node->children[0].get());
    }
    MONGO_UNREACHABLE;
    return nullptr;
}

/**
 * Returns true if every interval in 'oil' is a point, false otherwise.
 */
bool isUnionOfPoints(const OrderedIntervalList& oil) {
    // We can't explode if there are empty bounds. Don't consider the
    // oil a union of points if there are no intervals.
    if (0 == oil.intervals.size()) {
        return false;
    }

    for (size_t i = 0; i < oil.intervals.size(); ++i) {
        if (!oil.intervals[i].isPoint()) {
            return false;
        }
    }

    return true;
}

/**
 * Returns true if we are safe to explode the 'oil' with the corresponding 'iet' that will be
 * evaluated on different input parameters.
 */
bool isOilExplodable(const OrderedIntervalList& oil,
                     const boost::optional<interval_evaluation_tree::IET>& iet) {
    if (!isUnionOfPoints(oil)) {
        return false;
    }

    if (iet) {
        // In order for the IET to be evaluated to the same number of point intervals given any set
        // of input parameters, the IET needs to be either a const node, or an $eq/$in eval node.
        // Having union or intersection may result in different number of point intervals when the
        // IET is evaluated.
        if (const auto* ietEval = iet->cast<interval_evaluation_tree::EvalNode>(); ietEval) {
            return ietEval->matchType() == MatchExpression::EQ ||
                ietEval->matchType() == MatchExpression::MATCH_IN;
        } else if (iet->is<interval_evaluation_tree::ConstNode>()) {
            return true;
        } else {
            return false;
        }
    }

    return true;
}

/**
 * Should we try to expand the index scan(s) in 'solnRoot' to pull out an indexed sort?
 *
 * Returns the node which should be replaced by the merge sort of exploded scans, or nullptr
 * if there is no such node. The result is a pointer to a unique_ptr so that the caller
 * can replace the unique_ptr.
 */
std::unique_ptr<QuerySolutionNode>* structureOKForExplode(
    std::unique_ptr<QuerySolutionNode>* solnRoot) {
    // For now we only explode if we *know* we will pull the sort out.  We can look at
    // more structure (or just explode and recalculate properties and see what happens)
    // but for now we just explode if it's a sure bet.
    //
    // TODO: Can also try exploding if root is AND_HASH (last child dictates order.),
    // or other less obvious cases...

    // Skip over a sharding filter stage.
    if (STAGE_SHARDING_FILTER == (*solnRoot)->getType()) {
        solnRoot = &(*solnRoot)->children[0];
    }

    if (STAGE_IXSCAN == (*solnRoot)->getType()) {
        return solnRoot;
    }

    if (isFetchNodeWithIndexScanChild(solnRoot->get())) {
        return &(*solnRoot)->children[0];
    }

    // If we have a STAGE_OR, we can explode only when all children are either IXSCANs or FETCHes
    // that have an IXSCAN as a child.
    if (STAGE_OR == (*solnRoot)->getType()) {
        for (auto&& child : (*solnRoot)->children) {
            if (STAGE_IXSCAN != child->getType() && !isFetchNodeWithIndexScanChild(child.get())) {
                return nullptr;
            }
        }
        return solnRoot;
    }

    return nullptr;
}

/**
 * A pair of <PointPrefix, PrefixIndices> are returned from the Cartesian product function,
 * where PointPrefix is the list of point intervals that has been exploded, and the PrefixIndices is
 * the list of indices of each point interval in the original union of points OIL.
 *
 * For example, if the index bounds is {a: [[1, 1], [2, 2]], b: [[3, 3], c: [[MinKey, MaxKey]]},
 * then the two PointPrefix are: [[1, 1], [3, 3]] and [[2, 2], [3, 3]].
 * The two PrefixIndices are [0, 0] and [1, 0].
 */
typedef vector<Interval> PointPrefix;
typedef vector<size_t> PrefixIndices;

/**
 * The first 'fieldsToExplode' fields of 'bounds' are points.  Compute the Cartesian product
 * of those fields and place it in 'prefixOut'.
 */
void makeCartesianProduct(const IndexBounds& bounds,
                          size_t fieldsToExplode,
                          vector<pair<PointPrefix, PrefixIndices>>* prefixOut) {
    vector<pair<PointPrefix, PrefixIndices>> prefixForScans;

    // We dump the Cartesian product of bounds into prefixForScans, starting w/the first
    // field's points.
    tassert(11321020, "fieldsToExplode must be greater than 0", fieldsToExplode > 0);
    const OrderedIntervalList& firstOil = bounds.fields[0];
    tassert(11321021, "firstOil.intervals must not be empty", !firstOil.intervals.empty());
    prefixForScans.reserve(firstOil.intervals.size());
    for (size_t i = 0; i < firstOil.intervals.size(); ++i) {
        const Interval& ival = firstOil.intervals[i];
        tassert(11321022, "all ivals must be points", ival.isPoint());
        PointPrefix pfix;
        pfix.push_back(ival);
        PrefixIndices pfixIndices;
        pfixIndices.push_back(i);
        prefixForScans.emplace_back(std::make_pair(std::move(pfix), std::move(pfixIndices)));
    }

    // For each subsequent field...
    for (size_t i = 1; i < fieldsToExplode; ++i) {
        vector<pair<PointPrefix, PrefixIndices>> newPrefixForScans;
        const OrderedIntervalList& oil = bounds.fields[i];
        tassert(11321023, "oil.intervals must not be empty", !oil.intervals.empty());
        // For each point interval in that field (all ivals must be points)...
        for (size_t j = 0; j < oil.intervals.size(); ++j) {
            const Interval& ival = oil.intervals[j];
            tassert(11321024, "all ivals must be points", ival.isPoint());
            // Make a new scan by appending it to all scans in prefixForScans.
            for (size_t k = 0; k < prefixForScans.size(); ++k) {
                auto pfix = prefixForScans[k].first;
                pfix.push_back(ival);
                auto pfixIndicies = prefixForScans[k].second;
                pfixIndicies.push_back(j);
                newPrefixForScans.emplace_back(
                    std::make_pair(std::move(pfix), std::move(pfixIndicies)));
            }
        }
        // And update prefixForScans.
        newPrefixForScans.swap(prefixForScans);
    }

    prefixOut->swap(prefixForScans);
}

/**
 * Takes the provided 'node' (identified by 'nodeIndex'), either an IndexScanNode or FetchNode with
 * a direct child that is an IndexScanNode. Produces a list of new nodes, which are logically
 * equivalent to 'node' if joined by a MergeSort. Inserts these new nodes at the end of
 * 'explosionResult'.
 *
 * 'fieldsToExplode' is a count of how many fields in the scan's bounds are the union of point
 * intervals.  This is computed beforehand and provided as a small optimization.
 *
 * Example:
 *
 * For the query find({a: {$in: [1,2]}}).sort({b: 1}) using the index {a:1, b:1}:
 * 'node' will be a scan with multi-interval bounds a: [[1, 1], [2, 2]], b: [MinKey, MaxKey]
 * 'sort' will be {b: 1}
 * 'fieldsToExplode' will be 1 (as only one field isUnionOfPoints).
 *
 * The return value is whether the original index scan needs to be deduplicated.
 *
 * On return, 'explosionResult' will contain the following two scans:
 * a: [[1, 1]], b: [MinKey, MaxKey]
 * a: [[2, 2]], b: [MinKey, MaxKey]
 */
bool explodeNode(const QuerySolutionNode* node,
                 const size_t nodeIndex,
                 const BSONObj& sort,
                 size_t fieldsToExplode,
                 vector<std::unique_ptr<QuerySolutionNode>>* explosionResult) {
    // Get the 'isn' from either the FetchNode or IndexScanNode.
    const IndexScanNode* isn = getIndexScanNode(node);

    // Turn the compact bounds in 'isn' into a bunch of points...
    vector<pair<PointPrefix, PrefixIndices>> prefixForScans;
    makeCartesianProduct(isn->bounds, fieldsToExplode, &prefixForScans);

    for (size_t i = 0; i < prefixForScans.size(); ++i) {
        const PointPrefix& prefix = prefixForScans[i].first;
        const PrefixIndices& prefixIndices = prefixForScans[i].second;
        tassert(11321025,
                fmt::format("'prefix.size()' must be equal to 'fieldsToExplode', but {} != {}",
                            prefix.size(),
                            fieldsToExplode),
                prefix.size() == fieldsToExplode);
        tassert(
            11321026,
            fmt::format("'prefixIndices.size()' must be equal to 'fieldsToExplode', but {} != {}",
                        prefixIndices.size(),
                        fieldsToExplode),
            prefixIndices.size() == fieldsToExplode);

        // Copy boring fields into new child.
        auto child = std::make_unique<IndexScanNode>(isn->nss, isn->index);
        child->direction = isn->direction;
        child->addKeyMetadata = isn->addKeyMetadata;
        child->queryCollator = isn->queryCollator;

        // Set up the IET of children when the original index scan has IET.
        if (!isn->iets.empty()) {
            // Set the explosion index for the exploded IET so that they can be evaluated to the
            // correct point interval. When present, the caller should already have verified that
            // the IETs are the correct shape (i.e. derived from an $in or $eq predicate) so that
            // they are safe to explode.
            for (size_t pidx = 0; pidx < prefixIndices.size(); pidx++) {
                tassert(11321027,
                        fmt::format(
                            "pidx={} is outside the iets bounds (size={})", pidx, isn->iets.size()),
                        pidx < isn->iets.size());
                const auto& iet = isn->iets[pidx];
                auto needsExplodeNode = [&]() {
                    if (const auto* ietEval = iet.cast<interval_evaluation_tree::EvalNode>();
                        ietEval) {
                        return ietEval->matchType() == MatchExpression::MATCH_IN;
                    } else if (const auto* ietConst =
                                   iet.cast<interval_evaluation_tree::ConstNode>();
                               ietConst) {
                        return ietConst->oil.intervals.size() > 1;
                    }
                    MONGO_UNREACHABLE;
                }();

                if (needsExplodeNode) {
                    auto ietExplode =
                        interval_evaluation_tree::IET::make<interval_evaluation_tree::ExplodeNode>(
                            iet, std::make_pair(nodeIndex, pidx), prefixIndices[pidx]);
                    child->iets.push_back(std::move(ietExplode));
                } else {
                    child->iets.push_back(std::move(iet));
                }
            }
            // Copy the rest of the unexploded IETs directly into the new child.
            for (size_t pidx = prefixIndices.size(); pidx < isn->iets.size(); pidx++) {
                child->iets.push_back(isn->iets[pidx]);
            }
        }

        // Copy the filter, if there is one.
        if (const auto isnFilter = isn->filter.get()) {
            child->filter = isnFilter->clone();
        }

        // Create child bounds.
        child->bounds.fields.resize(isn->bounds.fields.size());
        for (size_t j = 0; j < fieldsToExplode; ++j) {
            child->bounds.fields[j].intervals.push_back(prefix[j]);
            child->bounds.fields[j].name = isn->bounds.fields[j].name;
        }
        for (size_t j = fieldsToExplode; j < isn->bounds.fields.size(); ++j) {
            child->bounds.fields[j] = isn->bounds.fields[j];
        }

        // If the explosion is on a FetchNode, make a copy and add the 'isn' as a child.
        if (STAGE_FETCH == node->getType()) {
            auto origFetchNode = static_cast<const FetchNode*>(node);
            auto newFetchNode = std::make_unique<FetchNode>(origFetchNode->nss);

            // Copy the FETCH's filter, if it exists.
            if (const auto origFetchFilter = origFetchNode->filter.get()) {
                newFetchNode->filter = origFetchFilter->clone();
            }

            // Add the 'child' IXSCAN under the FETCH stage, and the FETCH stage to the result set.
            newFetchNode->children.push_back(std::move(child));
            explosionResult->push_back(std::move(newFetchNode));
        } else {
            explosionResult->push_back(std::move(child));
        }
    }

    return isn->shouldDedup;
}

void geoSkipValidationOn(const std::set<std::string_view>& twoDSphereFields,
                         QuerySolutionNode* solnRoot) {
    // If there is a GeoMatchExpression in the tree on a field with a 2dsphere index,
    // we can skip validation since it was validated on insertion. This only applies to
    // 2dsphere index version >= 3.
    //
    // This does not mean that there is necessarily an IXSCAN using this 2dsphere index,
    // only that there exists a 2dsphere index on this field.
    const auto skipValidationIfGeoOn2dSphereField = [&](MatchExpression* expr) {
        if (!expr) {
            return;
        }
        std::string_view nodeField = expr->path();
        if (expr->matchType() == MatchExpression::GEO &&
            twoDSphereFields.find(nodeField) != twoDSphereFields.end()) {
            GeoMatchExpression* gme = static_cast<GeoMatchExpression*>(expr);
            gme->setCanSkipValidation(true);
        }
    };

    skipValidationIfGeoOn2dSphereField(solnRoot->filter.get());

    // A $geoNear node carries a second, document-level predicate that was pushed down from the
    // FETCH which used to sit above it (see pushResidualFilterIntoGeoNear). It is evaluated on the
    // fetched document just like 'filter' was, so the same reasoning applies to it.
    if (auto* residualFilter = getGeoNearDocFilter(*solnRoot); residualFilter) {
        skipValidationIfGeoOn2dSphereField(residualFilter->get());
    }

    for (auto&& child : solnRoot->children) {
        geoSkipValidationOn(twoDSphereFields, child.get());
    }
}

/**
 * If any field is missing from the list of fields the projection wants, we are not covered.
 */
auto providesAllFields(const OrderedPathSet& fields, const QuerySolutionNode& solnRoot) {
    for (auto&& field : fields) {
        if (!solnRoot.hasField(field))
            return false;
    }
    return true;
}

/**
 * If 'solnRoot' is returning index key data from a single index, returns the associated index key
 * pattern. Otherwise, returns an empty object.
 */
auto produceCoveredKeyObj(QuerySolutionNode* solnRoot) {
    vector<QuerySolutionNode*> leafNodes;
    getLeafNodes(solnRoot, &leafNodes);

    // Both the IXSCAN and DISTINCT stages provide covered key data.
    if (1 == leafNodes.size()) {
        if (STAGE_IXSCAN == leafNodes[0]->getType()) {
            IndexScanNode* ixn = static_cast<IndexScanNode*>(leafNodes[0]);
            return ixn->index.keyPattern;
        } else if (STAGE_DISTINCT_SCAN == leafNodes[0]->getType()) {
            DistinctNode* dn = static_cast<DistinctNode*>(leafNodes[0]);
            return dn->index.keyPattern;
        }
    }
    return BSONObj();
}

/**
 * Adds a stage to generate the sort key metadata if there's no sort stage but we have a sortKey
 * meta-projection.
 */
std::unique_ptr<QuerySolutionNode> addSortKeyGeneratorStageIfNeeded(
    const CanonicalQuery& query, bool hasSortStage, std::unique_ptr<QuerySolutionNode> solnRoot) {
    if (!hasSortStage && query.metadataDeps()[DocumentMetadataFields::kSortKey]) {
        auto keyGenNode = std::make_unique<SortKeyGeneratorNode>();
        // If the query has no sort spec, see if the DISTINCT_SCAN still requires a sort.
        const auto& sortSpec = query.getFindCommandRequest().getSort();
        keyGenNode->sortSpec =
            sortSpec.isEmpty() && query.getDistinct() && query.getDistinct()->getSortRequirement()
            ? query.getDistinct()->getSerializedSortRequirement()
            : sortSpec;
        keyGenNode->children.push_back(std::move(solnRoot));
        return keyGenNode;
    }
    return solnRoot;
}

/**
 * When a projection needs to be added to the solution tree, this function chooses between the
 * default implementation and one of the fast paths.
 *
 * If 'projectionOverride' is specified, use this instead of a projection set on the canonical
 * query.
 *
 * If 'mayProvideAdditionalFields' is set to false, we will always project exactly the fields in
 * the specification. If it is set to true, we will set up the plan to do the minimum amount of
 * work to include the fields in the specification without excluding any additional fields, i.e. the
 * plan may return fields that are not present in the projection specification.
 */
std::unique_ptr<QuerySolutionNode> analyzeProjection(
    const CanonicalQuery& query,
    std::unique_ptr<QuerySolutionNode> solnRoot,
    const bool hasSortStage,
    boost::optional<projection_ast::Projection> projectionOverride = boost::none,
    bool mayProvideAdditionalFields = false) {
    LOGV2_DEBUG(20949, 5, "PROJECTION: Current plan", "plan"_attr = redact(solnRoot->toString()));

    tassert(1085250,
            "No projection detected when choosing projection implementation",
            projectionOverride || query.getProj());

    const auto& projection = projectionOverride ? *projectionOverride : *query.getProj();

    tassert(9305901,
            "Can only permit additional fields when projection is strictly inclusive",
            !mayProvideAdditionalFields || projection.isInclusionOnly());

    // If the projection requires the entire document we add a fetch stage if not present. Otherwise
    // we add a fetch stage if we are not covered.
    if (!solnRoot->fetched() &&
        (projection.requiresDocument() ||
         !providesAllFields(projection.getRequiredFields(), *solnRoot))) {
        auto fetch = std::make_unique<FetchNode>(query.nss());
        fetch->children.push_back(std::move(solnRoot));
        solnRoot = std::move(fetch);
    }

    if (mayProvideAdditionalFields && solnRoot->fetched()) {
        // If we have a FETCH stage, all fields are provided, so we can return here since we're
        // guaranteed to provide the fields in the projection.
        return addSortKeyGeneratorStageIfNeeded(query, hasSortStage, std::move(solnRoot));
    }

    // With the previous fetch analysis we know we have all the required fields. We know we have a
    // projection specified, so we may need a projection node in the tree for any or multiple of the
    // following reasons:
    // - We have provided too many fields. Maybe we have the full document from a FETCH, or the
    //   index scan is compound and has an extra field or two, or maybe some fields were needed
    //   internally that the client didn't request.
    // - We have a projection which computes new values using expressions - a "computed projection".
    // - Finally, we could have the right data, but not in the format required to return to the
    //   client. As one example: The format of data returned in index keys is meant for internal
    //   consumers and is not returnable to a user.

    // A generic "ProjectionNodeDefault" will take care of any of the three, but is slower due to
    // its generic nature. We will attempt to avoid that for some "fast paths" first.
    // All fast paths can only apply to "simple" projections - see the implementation for details.
    if (projection.isSimple()) {
        const bool isInclusionOnly = projection.isInclusionOnly();
        // A ProjectionNodeSimple fast-path for plans that have a materialized object from a FETCH
        // stage or collscan.
        if (solnRoot->fetched()) {
            return std::make_unique<ProjectionNodeSimple>(
                addSortKeyGeneratorStageIfNeeded(query, hasSortStage, std::move(solnRoot)),
                query.getPrimaryMatchExpression(),
                projection);
        }

        if (isInclusionOnly) {
            auto coveredKeyObj = produceCoveredKeyObj(solnRoot.get());
            if (!coveredKeyObj.isEmpty()) {
                // Final fast path: ProjectionNodeCovered for plans with an index scan that the
                // projection can cover.
                return std::make_unique<ProjectionNodeCovered>(
                    addSortKeyGeneratorStageIfNeeded(query, hasSortStage, std::move(solnRoot)),
                    query.getPrimaryMatchExpression(),
                    projection,
                    std::move(coveredKeyObj));
            }
        }
    }

    // No fast path available, we need to add this generic projection node.
    return std::make_unique<ProjectionNodeDefault>(
        addSortKeyGeneratorStageIfNeeded(query, hasSortStage, std::move(solnRoot)),
        query.getPrimaryMatchExpression(),
        projection);
}

/**
 * Ensure our distinct() plan is able to provide & materialize the fields we require by potentially
 * adding a FETCH, PROJECTION_COVERED, or PROJECTION_DEFAULT stage.
 */
std::unique_ptr<QuerySolutionNode> analyzeDistinct(const CanonicalQuery& query,
                                                   std::unique_ptr<QuerySolutionNode> solnRoot,
                                                   const bool hasSortStage) {
    LOGV2_DEBUG(9305900, 5, "DISTINCT: Current plan", "plan"_attr = redact(solnRoot->toString()));
    tassert(9305902,
            "Unexpected projection on canonical query when applying projection optimization to "
            "distinct",
            !query.getProj());

    const auto& distinct = *query.getDistinct();
    auto projectionBSON = distinct.getProjectionSpec();
    if (!projectionBSON) {
        // This was likely called from aggregation: add a FETCH stage to make sure we provide all
        // fields.
        if (!solnRoot->fetched()) {
            auto fetch = std::make_unique<FetchNode>(query.nss());
            fetch->children.push_back(std::move(solnRoot));
            solnRoot = std::move(fetch);
        }
        return addSortKeyGeneratorStageIfNeeded(query, hasSortStage, std::move(solnRoot));
    }

    auto projection = projection_ast::parseAndAnalyze(query.getExpCtx(),
                                                      *projectionBSON,
                                                      ProjectionPolicies::findProjectionPolicies(),
                                                      /*shouldOptimize=*/true);
    // We don't actually have a projection on the query, so we use a projection specification
    // generated for this distinct() to determine if we need a FETCH or if this query can be
    // covered.
    return analyzeProjection(query,
                             std::move(solnRoot),
                             hasSortStage,
                             std::move(projection),
                             /*mayProvideAdditionalFields=*/true);
}

/**
 * Given the solution tree 'root', attempts to push a projection at the root of the tree beneath a
 * SORT node. Returns the tree with this optimization applied, or the unmodified tree if the
 * optimization was not legal.
 *
 * Applying the projection before the sort is beneficial when it reduces the amount of data that
 * needs to be sorted.
 */
std::unique_ptr<QuerySolutionNode> tryPushdownProjectBeneathSort(
    std::unique_ptr<QuerySolutionNode> root) {
    if (!isProjectionStageType(root->getType())) {
        // There's no projection to push down.
        return root;
    }

    auto projectNode = static_cast<ProjectionNode*>(root.get());
    if (projectNode->proj.hasExpressions()) {
        // If the projection has any expressions, then we refrain from moving it underneath the
        // sort. It's possible that the addition of computed fields increases the size of the data
        // to sort, in which case it would be better to sort first and then project.
        return root;
    }

    // There could be a situation when there is a SKIP stage between PROJECT and SORT:
    //   PROJECT => SKIP => SORT
    // In this case we still want to push PROJECT beneath SORT.
    bool hasSkipBetween = false;
    QuerySolutionNode* sortNodeCandidate = projectNode->children[0].get();
    if (sortNodeCandidate->getType() == STAGE_SKIP) {
        hasSkipBetween = true;
        sortNodeCandidate = sortNodeCandidate->children[0].get();
    }

    if (!isSortStageType(sortNodeCandidate->getType())) {
        return root;
    }

    auto sortNode = static_cast<SortNode*>(sortNodeCandidate);

    // Don't perform this optimization if the sort is a top-k sort. We would be wasting work
    // computing projections for documents that are discarded since they are not in the top-k set.
    if (sortNode->limit > 0) {
        return root;
    }

    // It is only legal to push down the projection it if preserves all of the fields on which we
    // need to sort.
    for (auto&& sortComponent : sortNode->pattern) {
        if (!projectNode->hasField(std::string{sortComponent.fieldNameStringData()})) {
            return root;
        }
    }

    // Perform the swap. We are starting with the following structure:
    //   PROJECT => SORT => CHILD
    // Or if there is a SKIP stage between PROJECT and SORT:
    //   PROJECT => SKIP => SORT => CHILD
    //
    // This needs to be transformed to the following:
    //   SORT => PROJECT => CHILD
    // Or to the following in case of SKIP:
    //   SKIP => SORT => PROJECT => CHILD
    //
    // First, detach the bottom of the tree. This part is CHILD in the comment above.
    std::unique_ptr<QuerySolutionNode> restOfTree = std::move(sortNode->children[0]);
    tassert(11321028,
            fmt::format("Expected sortNode to have exactly one child, but found {}",
                        sortNode->children.size()),
            sortNode->children.size() == 1u);
    sortNode->children.clear();

    // Next, detach the input from the projection and assume ownership of it.
    // The projection input is either this structure:
    //   SORT
    // Or this if we have SKIP:
    //   SKIP => SORT
    tassert(11321029,
            fmt::format("Expected projectNode to have exactly one child, but found {}",
                        projectNode->children.size()),
            projectNode->children.size() == 1u);
    std::unique_ptr<QuerySolutionNode> ownedProjectionInput = std::move(projectNode->children[0]);
    projectNode->children.clear();
    sortNode = nullptr;

    // Attach the lower part of the tree as the child of the projection.
    // We want to get the following structure:
    //   PROJECT => CHILD
    std::unique_ptr<QuerySolutionNode> ownedProjectionNode = std::move(root);
    ownedProjectionNode->children.push_back(std::move(restOfTree));

    // Attach the projection as the child of the sort stage.
    if (hasSkipBetween) {
        // In this case 'ownedProjectionInput' points to the structure:
        //   SKIP => SORT
        // And to attach PROJECT => CHILD to it, we need to access children of SORT stage.
        ownedProjectionInput->children[0]->children.push_back(std::move(ownedProjectionNode));
    } else {
        // In this case 'ownedProjectionInput' points to the structure:
        //   SORT
        // And we can just add PROJECT => CHILD to its children.
        ownedProjectionInput->children.push_back(std::move(ownedProjectionNode));
    }

    // Re-compute properties so that they reflect the new structure of the tree.
    ownedProjectionInput->computeProperties();

    return ownedProjectionInput;
}

bool canUseSimpleSort(const QuerySolutionNode& solnRoot, const CanonicalQuery& cq) {
    // The simple sort stage discards any metadata other than sort key metadata. It can only be used
    // if there are no metadata dependencies, or the only metadata dependency is a 'kSortKey'
    // dependency.
    const bool metadataDepsCompatible = cq.metadataDeps().none() ||
        (cq.metadataDeps().count() == 1u && cq.metadataDeps()[DocumentMetadataFields::kSortKey]);

    return solnRoot.fetched() && metadataDepsCompatible &&
        // For performance, the simple sort stage discards any incoming record ids. Carrying the
        // record ids along through the sorting process is wasted work when these ids will never be
        // consumed later in the execution of the query. If the record ids are needed, however, then
        // we can't use the simple sort stage.
        !cq.getForceGenerateRecordId();
}

boost::optional<const projection_ast::Projection*> attemptToGetProjectionFromQuerySolution(
    const QuerySolutionNode& projectNodeCandidate) {
    switch (projectNodeCandidate.getType()) {
        case StageType::STAGE_PROJECTION_DEFAULT:
            return &static_cast<const ProjectionNodeDefault*>(&projectNodeCandidate)->proj;
        case StageType::STAGE_PROJECTION_SIMPLE:
            return &static_cast<const ProjectionNodeSimple*>(&projectNodeCandidate)->proj;
        default:
            return boost::none;
    }
}

/**
 * Returns true if 'setL' is a non-strict subset of 'setR'.
 *
 * The types of the sets are permitted to be different to allow checking something with compatible
 * but different types e.g. std::set<std::string>, StringMap.
 */
template <typename SetL, typename SetR>
bool isSubset(const SetL& setL, const SetR& setR) {
    return setL.size() <= setR.size() &&
        std::all_of(setL.begin(), setL.end(), [&setR](auto&& lElem) {
               return setR.find(lElem) != setR.end();
           });
}

void removeInclusionProjectionBelowGroupRecursive(QuerySolutionNode* solnRoot) {
    if (solnRoot == nullptr) {
        return;
    }

    // Look for a GROUP or STREAMING_GROUP node whose immediate child is a PROJECTION whose effects
    // are invisible and can be eliminated. This is true when every field the group reads is passed
    // through unchanged by the projection (i.e. isFieldRetainedExactly returns true for each
    // required field). This covers both simple inclusion projections and mixed projections that
    // have computed fields alongside plain pass-throughs, as long as the group only touches the
    // pass-through fields. Eliminating the projection keeps a STREAMING_GROUP valid, as its child
    // provides at least the sort order that the projection did.
    const auto stageType = solnRoot->getType();
    if (stageType == StageType::STAGE_GROUP || stageType == StageType::STAGE_STREAMING_GROUP) {
        auto groupNode = static_cast<GroupNode*>(solnRoot);

        QuerySolutionNode* projectNodeCandidate = groupNode->children[0].get();
        if (auto projection = attemptToGetProjectionFromQuerySolution(*projectNodeCandidate);
            // The group must not require the full document (e.g. $$ROOT).
            projection && !groupNode->needWholeDocument &&
            // Either the group has no field dependencies (e.g. $count), so any projection is
            // safe to drop, or every field the group reads is passed through unchanged by the
            // projection.
            std::all_of(groupNode->requiredFields.begin(),
                        groupNode->requiredFields.end(),
                        [&proj = projection.value()](const std::string& f) {
                            return proj->isFieldRetainedExactly(f);
                        })) {
            // Attach the projectNode's child directly as the groupNode's child, eliminating the
            // project node.
            groupNode->children[0] = std::move(projectNodeCandidate->children[0]);
        }
    }

    // Keep traversing the tree in search of GROUP and STREAMING_GROUP stages.
    for (size_t i = 0; i < solnRoot->children.size(); ++i) {
        removeInclusionProjectionBelowGroupRecursive(solnRoot->children[i].get());
    }
}

// Returns true if 'index' is a wildcard index whose projection covers 'foreignField'.
bool wildcardIndexProjectionCoversField(const IndexEntry& index, const std::string& foreignField) {
    auto* wildcardProjection = index.indexPathProjection;
    tassert(
        6408201, "wildcardProjection must be non-null for Wildcard Indexes", wildcardProjection);
    return projection_executor_utils::applyProjectionToOneField(wildcardProjection->exec(),
                                                                foreignField);
}

// Returns true if 'index' is a single-path, non-partial wildcard index covering 'foreignField'.
// Compound and partial wildcard indexes are excluded: DILJ's runtime guards don't account for
// documents a partial filter would exclude, and compound wildcard indexes aren't supported here.
bool isSinglePathWildcardIndexCoveringField(const IndexEntry& index,
                                            const std::string& foreignField) {
    if (index.type != INDEX_WILDCARD || index.keyPattern.nFields() != 1 || index.filterExpr) {
        return false;
    }
    return wildcardIndexProjectionCoversField(index, foreignField);
}

// Returns true if the partial filter expression of 'index' (if any) is compatible with using the
// index for the right side of a $lookup pushed into SBE. At runtime the Dynamic Indexed Loop Join
// decides per local key whether the index covers it by evaluating the filter against the foreign
// field. For this to be sound, the filter must reference exactly the foreign field and the foreign
// field is constrained to be non-dotted. The reasons are below.
bool isPartialFilterCompatibleWithLookupPushdown(boost::intrusive_ptr<ExpressionContext> expCtx,
                                                 const IndexEntry& index,
                                                 const std::string& foreignField) {
    // Not a partial index, no constraint needed.
    if (!index.filterExpr) {
        return true;
    }

    // The foreign field must be non-dotted. To evaluate the partial filter against a dotted foreign
    // field, we have to materialize a nested object matching the path at runtime for each local
    // key; we avoid that cost and complexity, so dotted foreign fields fall back to the classic
    // engine.
    if (foreignField.find('.') != std::string::npos) {
        return false;
    }

    // The DILJ evaluates the partial filter at runtime via generateFilter(), so the filter must be
    // an expression SBE can compile. The partial-index grammar permits operators that the SBE
    // filter builder does not support (notably $geoWithin / $geoIntersects). Such indexes fall back
    // to the classic engine.
    auto matchExpCtx = ExpressionContextBuilder{}.build();
    auto swMatchExp = MatchExpressionParser::parse(index.filterExpr->serialize(), matchExpCtx);
    tassert(11651501, "Match expression should be parsable.", swMatchExp.isOK());

    const auto& queryKnob = expCtx->getQueryKnobConfiguration();
    const SbeCompatibility minRequiredCompatibility =
        getMinRequiredSbeCompatibility(queryKnob.getInternalQueryFrameworkControlForOp());
    if (matchExpCtx->getSbeCompatibility() < minRequiredCompatibility) {
        return false;
    }

    // If the filter referenced any other field, two foreign documents sharing the same
    // foreign-field value could differ on index membership, and the per-key decision would be
    // unsound.
    DepsTracker deps;
    dependency_analysis::addDependencies(index.filterExpr, &deps);
    return !deps.needWholeDocument && deps.fields.size() == 1 &&
        *deps.fields.begin() == foreignField;
}

// Determines whether 'index' is eligible for executing the right side of a pushed down $lookup over
// 'foreignField'. If eligible, the collation should also be checked with
// 'isIndexCollationCompatible': a collation-compatible index with no partial filter can use INLJ
// in SBE, while a sparse, collation-incompatible, and/or (compatibly) partial-filtered index must
// use DILJ. Wildcard indexes are always sparse, so an eligible wildcard index always routes to
// DILJ.
bool isIndexEligibleForRightSideOfLookupPushdown(boost::intrusive_ptr<ExpressionContext> expCtx,
                                                 const IndexEntry& index,
                                                 const std::string& foreignField) {
    if (index.type == INDEX_WILDCARD) {
        return isSinglePathWildcardIndexCoveringField(index, foreignField);
    }
    return (index.type == INDEX_BTREE || index.type == INDEX_HASHED) &&
        index.keyPattern.firstElement().fieldName() == foreignField &&
        isPartialFilterCompatibleWithLookupPushdown(expCtx, index, foreignField);
}

// Returns true if 'index' can be used for the right side of a $lookup in the classic engine but
// not in SBE. This applies to:
//   - Compound or partial wildcard indexes covering the foreign field: classic can leverage these
//     but SBE cannot. A single-path, non-partial wildcard index is handled by
//     'isIndexEligibleForRightSideOfLookupPushdown' instead.
//   - Partial B-tree/hashed indexes on the foreign field whose filter references a field other
//     than the foreign field: SBE's DILJ can only evaluate a partial filter that depends solely on
//     the foreign-field value, so these are handled by classic.
bool isIndexEligibleForRightSideOfLookupOnlyInClassic(
    boost::intrusive_ptr<ExpressionContext> expCtx,
    const IndexEntry& index,
    const std::string& foreignField) {
    if (index.type == INDEX_WILDCARD) {
        if (!wildcardIndexProjectionCoversField(index, foreignField)) {
            return false;
        }
        // Single-path, non-partial wildcard indexes are handled by
        // 'isIndexEligibleForRightSideOfLookupPushdown' instead; compound or partial ones stay
        // classic-only.
        return index.keyPattern.nFields() != 1 || index.filterExpr;
    }
    return (index.type == INDEX_BTREE || index.type == INDEX_HASHED) &&
        index.keyPattern.firstElement().fieldName() == foreignField && index.filterExpr &&
        !isPartialFilterCompatibleWithLookupPushdown(expCtx, index, foreignField);
}

// Determines whether 'index' has collation compatible with the collation used for the local
// collection.
bool isIndexCollationCompatible(const IndexEntry& index, const CollatorInterface* collator) {
    return CollatorInterface::collatorsMatch(collator, index.collator);
}

bool isShardedCollScan(QuerySolutionNode* solnRoot) {
    return solnRoot->getType() == StageType::STAGE_SHARDING_FILTER &&
        solnRoot->children.size() == 1 &&
        solnRoot->children[0]->getType() == StageType::STAGE_COLLSCAN;
}

bool shouldReverseScanForSort(QuerySolutionNode* solnRoot,
                              const QueryPlannerParams& params,
                              const BSONObj& hintObj,
                              const BSONObj& sortObj) {
    // We cannot reverse this scan if its direction is specified by a $natural hint.
    const bool isCollscan =
        solnRoot->getType() == StageType::STAGE_COLLSCAN || isShardedCollScan(solnRoot);
    const bool hasNaturalHint =
        hintObj[query_request_helper::kNaturalSortField].ok() && !params.querySettingsApplied;
    const bool hasQuerySettingsEnforcedDirection =
        params.mainCollectionInfo.collscanDirection.has_value();
    if (isCollscan && (hasNaturalHint || hasQuerySettingsEnforcedDirection)) {
        return false;
    }

    // The only collection scan that includes a sort order in 'providedSorts' is a scan on a
    // clustered collection.
    const BSONObj reverseSort = QueryPlannerCommon::reverseSortObj(sortObj);
    return solnRoot->providedSorts().contains(reverseSort);
}
}  // namespace

bool QueryPlannerAnalysis::isEligibleForHashJoin(const QueryKnobConfiguration& knobs,
                                                 const CollectionInfo& foreignCollInfo) {
    return !knobs.getDisableLookupExecutionUsingHashJoin() && foreignCollInfo.exists &&
        foreignCollInfo.stats.noOfRecords <=
        knobs.getCollectionMaxNoOfDocumentsToChooseHashJoin() &&
        foreignCollInfo.stats.approximateDataSizeBytes <=
        knobs.getCollectionMaxDataSizeBytesToChooseHashJoin() &&
        foreignCollInfo.stats.storageSizeBytes <=
        knobs.getCollectionMaxStorageSizeBytesToChooseHashJoin();
}

// static
std::unique_ptr<QuerySolution> QueryPlannerAnalysis::removeInclusionProjectionBelowGroup(
    std::unique_ptr<QuerySolution> soln) {
    removeInclusionProjectionBelowGroupRecursive(soln->root());
    return soln;
}

// static
void QueryPlannerAnalysis::removeImpreciseInternalExprFilters(const QueryPlannerParams& params,
                                                              QuerySolutionNode& root) {
    if (params.mainCollectionInfo.stats.isTimeseries) {
        // For timeseries collections, the imprecise filters are able to get rid of an entire
        // bucket's worth of data, and save us from unpacking potentially thousands of documents.
        // In this case, we decide not to prune the imprecise filters.
        return;
    }

    // In principle we could do this optimization for TEXT queries, but for simplicity we do not
    // today.
    const auto stageType = root.getType();
    if (stageType == StageType::STAGE_TEXT_OR || stageType == STAGE_TEXT_MATCH) {
        return;
    }

    // Remove the imprecise predicates on nodes after a fetch. For nodes before a fetch, the
    // imprecise filters may be able to save us the significant work of doing a fetch. In such
    // cases, we assume the imprecise filter is always worth applying.
    if (root.fetched() && root.filter) {
        root.filter =
            expression::assumeImpreciseInternalExprNodesReturnTrue(std::move(root.filter));
    }

    // $geoNear nodes carry a second, document-level predicate pushed down from the FETCH that
    // used to sit above them (see pushResidualFilterIntoGeoNear). It is evaluated on the fetched
    // document, so the same reasoning applies to it as to 'filter' on a fetched node.
    if (auto* residualFilter = getGeoNearDocFilter(root); residualFilter && *residualFilter) {
        *residualFilter =
            expression::assumeImpreciseInternalExprNodesReturnTrue(std::move(*residualFilter));
    }

    for (auto& child : root.children) {
        removeImpreciseInternalExprFilters(params, *child);
    }
}

// Checks if there is an index that can be used if the $lookup is pushed to SBE. Returns a tuple of
// an eligible index (or boost::none if none exists) and whether it's collation-compatible with the
// query. A non-sparse, collation-compatible index with no partial filter uses INLJ; otherwise DILJ
// is used. Wildcard indexes are always sparse-like, so an eligible wildcard index always uses DILJ.
std::tuple<boost::optional<IndexEntry>, bool> determineForeignIndexForRightSideOfLookupPushdown(
    boost::intrusive_ptr<ExpressionContext> expCtx,
    const std::string& foreignField,
    std::vector<IndexEntry> indexes,
    const CollatorInterface* collator) {
    // Wildcard indexes omit documents missing the indexed path just like a sparse index, even
    // though their catalog 'sparse' flag isn't set until expanded for a specific field below.
    auto isEffectivelySparse = [](const IndexEntry& index) {
        return index.sparse || index.type == INDEX_WILDCARD;
    };
    std::sort(indexes.begin(), indexes.end(), [&](const IndexEntry& left, const IndexEntry& right) {
        if (!CollatorInterface::collatorsMatch(left.collator, right.collator)) {
            if (CollatorInterface::collatorsMatch(left.collator, collator)) {
                return true;
            }
            if (CollatorInterface::collatorsMatch(collator, right.collator)) {
                return false;
            }
        }

        // Prefer non-partial indexes, so that when a full index is available it is chosen and the
        // more efficient Indexed Loop Join strategy can be used instead of Dynamic Indexed Loop
        // Join.
        const bool leftPartial = static_cast<bool>(left.filterExpr);
        const bool rightPartial = static_cast<bool>(right.filterExpr);
        if (leftPartial != rightPartial) {
            return !leftPartial;
        }

        // Prefer a non-sparse index over a sparse (or sparse-like, i.e. wildcard) one, since it
        // can use the faster INLJ instead of DILJ.
        if (isEffectivelySparse(left) != isEffectivelySparse(right)) {
            return !isEffectivelySparse(left);
        }
        const auto nFieldsLeft = left.keyPattern.nFields();
        const auto nFieldsRight = right.keyPattern.nFields();
        if (nFieldsLeft != nFieldsRight) {
            return nFieldsLeft < nFieldsRight;
        } else if (left.type != right.type) {
            // Here we rely on the fact that 'INDEX_BTREE < INDEX_HASHED'.
            return left.type < right.type;
        }
        // This is a completely arbitrary tie breaker to make the selection algorithm
        // deterministic.
        return left.keyPattern.woCompare(right.keyPattern) < 0;
    });
    // Indexes with compatible collation are at the front.
    for (const auto& index : indexes) {
        if (!isIndexEligibleForRightSideOfLookupPushdown(expCtx, index, foreignField)) {
            continue;
        }
        if (index.type == INDEX_WILDCARD) {
            // The raw wildcard IndexEntry's keyPattern is a placeholder (e.g. {"$**": 1}); expand
            // it into a concrete {foreignField: 1} entry so downstream code can treat it like any
            // other eligible index.
            std::vector<IndexEntry> expanded;
            wildcard_planning::expandWildcardIndexEntry(index, {foreignField}, &expanded);
            if (expanded.empty()) {
                // The wildcard index cannot answer 'foreignField'; try the next candidate.
                continue;
            }
            return {expanded[0], isIndexCollationCompatible(expanded[0], collator)};
        }
        return {index, isIndexCollationCompatible(index, collator)};
    }

    return {boost::none, false};
}

// static
bool QueryPlannerAnalysis::canUseIndexForRightSideOfLookupOnlyInClassic(
    const boost::intrusive_ptr<ExpressionContext>& expCtx,
    const std::string& foreignField,
    const std::vector<IndexEntry>& fullIndexList) {

    bool foundClassicOnlyIndex = false;

    for (size_t i = 0; i < fullIndexList.size(); ++i) {
        const auto& index = fullIndexList[i];
        LOGV2_DEBUG(
            6408200, 3, "Relevant index", "indexNumber"_attr = i, "index"_attr = index.toString());

        if (isIndexEligibleForRightSideOfLookupPushdown(expCtx, index, foreignField)) {
            // SBE can use this index (via INLJ, DINLJ, or HJ), so there is no reason to prefer
            // classic.
            return false;
        }

        if (isIndexEligibleForRightSideOfLookupOnlyInClassic(expCtx, index, foreignField)) {
            foundClassicOnlyIndex = true;
        }
    }
    return foundClassicOnlyIndex;
}

// static
QueryPlannerAnalysis::Strategy QueryPlannerAnalysis::determineLookupStrategy(
    const CanonicalQuery& query,
    const NamespaceString& foreignCollName,
    const std::string& foreignField,
    const std::map<NamespaceString, CollectionInfo>& collectionsInfo) {
    auto allowDiskUse = query.getExpCtx()->getAllowDiskUse();
    auto collator = query.getCollator();
    const auto& knobs = query.getExpCtx()->getQueryKnobConfiguration();

    auto foreignCollItr = collectionsInfo.find(foreignCollName);
    if (foreignCollItr == collectionsInfo.end() || !foreignCollItr->second.exists) {  // NOLINT
        return {EqLookupNode::LookupStrategy::kNonExistentForeignCollection, boost::none};
    }

    const auto scanDirection =
        foreignCollItr->second.collscanDirection.value_or(NaturalOrderHint::Direction::kForward);

    // Check if an eligible index exists for indexed loop join strategy.
    const auto [foreignIndex, collationCompatibleForDilj] =
        determineForeignIndexForRightSideOfLookupPushdown(
            query.getExpCtx(), foreignField, foreignCollItr->second.indexes, collator);

    const auto lookupStrategy = [&]() -> EqLookupNode::LookupStrategy {
        // A non-sparse index with compatible collation and without a partial filter can be used
        // directly via INLJ. A sparse index or an index with partial filter cannot (both omit
        // some foreign docs in the index), so it must fall through to HashJoin or the dynamic
        // indexed loop join, which decide safety at run time.
        if (foreignIndex && collationCompatibleForDilj && !foreignIndex->sparse &&
            !foreignIndex->filterExpr) {
            return EqLookupNode::LookupStrategy::kIndexedLoopJoin;
        }
        // Reject all remaining strategies (kDynamicIndexedLoopJoin, kHashJoin,
        // kNestedLoopJoin) when COLLECTION_EXCEEDS_SCAN_BYTES is set. kDynamicIndexedLoopJoin is
        // included because it has a runtime nested-loop fallback that scans the full foreign
        // collection when local key values are strings/arrays/objects; we cannot rule that out at
        // plan time.
        if (foreignCollItr->second.options & QueryPlannerParams::COLLECTION_EXCEEDS_SCAN_BYTES) {
            if (QueryPlannerCommon::isMaxEstimatedScanBytesDryRun(foreignCollItr->second)) {
                LOGV2(10130234,
                      "maxEstimatedScanBytesDryRun: $lookup foreign collection scan would be "
                      "rejected by maxEstimatedScanBytes",
                      "namespace"_attr = foreignCollName.toStringForErrorMsg(),
                      "estimatedSize"_attr =
                          foreignCollItr->second.maxEstimatedScanBytesCollectionSize,
                      "threshold"_attr = foreignCollItr->second.maxEstimatedScanBytesThreshold);
                maxEstimatedScanBytesMetrics::maxEstimatedScanDryRunWouldReject.increment();
            } else {
                LOGV2_DEBUG(
                    13466403,
                    maxEstimatedScanBytesRejectionLogSeverity(foreignCollName.toStringForErrorMsg())
                        .toInt(),
                    "Query rejected by maxEstimatedScanBytes: $lookup foreign collection "
                    "scan "
                    "requires an unbounded COLLSCAN on a collection that exceeds the "
                    "configured size threshold",
                    "namespace"_attr = foreignCollName.toStringForErrorMsg(),
                    "estimatedSize"_attr =
                        foreignCollItr->second.maxEstimatedScanBytesCollectionSize,
                    "threshold"_attr = foreignCollItr->second.maxEstimatedScanBytesThreshold);
                maxEstimatedScanBytesMetrics::maxEstimatedScanRejected.increment();
                uasserted(ErrorCodes::NoQueryExecutionPlans,
                          "Query rejected by maxEstimatedScanBytes: plan requires an unbounded "
                          "COLLSCAN on a collection that exceeds the configured size threshold");
            }
        }
        const bool tableScanForbidden = foreignCollItr->second.options &
            (QueryPlannerParams::NO_TABLE_SCAN | QueryPlannerParams::STRICT_NO_TABLE_SCAN);
        uassert(ErrorCodes::NoQueryExecutionPlans,
                "No foreign index and table scan disallowed",
                !tableScanForbidden);

        if (allowDiskUse && isEligibleForHashJoin(knobs, foreignCollItr->second)) {
            // No index with compatible collation. Use HashJoin.
            return EqLookupNode::LookupStrategy::kHashJoin;
        }

        if (foreignIndex) {
            // The eligible index has an incompatible collation, is sparse, and/or has a partial
            // filter. Use the dynamic indexed loop join, which decides per local key at run time
            // whether the index can be used (collation-independent type, non-null/-missing key for
            // a sparse index, and/or a local value that satisfies the partial filter expression) or
            // a collection scan is required.
            return EqLookupNode::LookupStrategy::kDynamicIndexedLoopJoin;
        }

        return EqLookupNode::LookupStrategy::kNestedLoopJoin;
    }();

    LOGV2_DEBUG(8155503,
                2,
                "Using Lookup Strategy",
                "strategy"_attr = EqLookupNode::serializeLookupStrategy(lookupStrategy));

    // $natural hinted scan direction is not relevant for IndexedLoopJoin, but is passed here
    // for consistency.
    if (foreignIndex) {
        return {lookupStrategy, std::move(foreignIndex), scanDirection, collationCompatibleForDilj};
    }
    return {lookupStrategy, boost::none, scanDirection};
}

// static
void QueryPlannerAnalysis::analyzeGeo(const QueryPlannerParams& params,
                                      QuerySolutionNode* solnRoot) {
    // Get field names of all 2dsphere indexes with version >= 3.
    std::set<std::string_view> twoDSphereFields;
    for (const IndexEntry& indexEntry : params.mainCollectionInfo.indexes) {
        if (indexEntry.type != IndexType::INDEX_2DSPHERE) {
            continue;
        }

        // Partial indexes don't validate unmatched documents on insertion, so they cannot
        // guarantee every stored value was already validated.
        if (indexEntry.filterExpr) {
            continue;
        }

        S2IndexingParams params;
        index2dsphere::initialize2dsphereParams(indexEntry.infoObj, indexEntry.collator, &params);

        if (params.indexVersion < S2_INDEX_VERSION_3) {
            continue;
        }

        for (auto& elt : indexEntry.keyPattern) {
            if (elt.type() == BSONType::string && elt.String() == "2dsphere") {
                twoDSphereFields.insert(elt.fieldName());
            }
        }
    }
    if (twoDSphereFields.size() > 0) {
        geoSkipValidationOn(twoDSphereFields, solnRoot);
    }
}

namespace {
/**
 * If 'solnRoot' is a FETCH whose only job is to apply a residual filter over a $geoNear node, push
 * that filter into the $geoNear node's 'residualFilter' and drop the FETCH.
 * Trailing $match expressions are currently not merged into geo stages.
 * TODO SERVER-134855: adjust this comment once this is possible.
 *
 * This is result-equivalent: the same MatchExpression is evaluated against the same documents,
 * just lower in the tree. The geo node already reports fetched() == true and provides all fields,
 * so removing the FETCH above it is legal. NearStage evaluates 'residualFilter' after the distance
 * check for the current interval, so the predicate still sees exactly the documents the FETCH
 * above would have seen -- which matters because a predicate such as $expr can throw on a
 * document. The win is that documents the predicate rejects no longer pay for BSON ownership or
 * the distance sorter inside the near stage.
 *
 * Note this deliberately uses 'residualFilter', not 'filter': GeoNear2DStage routes
 * GeoNearParams::filter to its covered IndexScan as a KEY-level filter, which masserts on a
 * predicate naming a field that is not in the index key pattern.
 */
void pushResidualFilterIntoGeoNear(std::unique_ptr<QuerySolutionNode>& solnRoot) {
    if (solnRoot->getType() != STAGE_FETCH || !solnRoot->filter || solnRoot->children.size() != 1) {
        return;
    }

    QuerySolutionNode* child = solnRoot->children[0].get();
    const StageType childType = child->getType();
    if (childType != STAGE_GEO_NEAR_2D && childType != STAGE_GEO_NEAR_2DSPHERE) {
        return;
    }

    // This is the only place that ever populates 'residualFilter', and it runs once per solution,
    // so the node cannot already carry one.
    auto setDocFilter = [&](auto* geoNode) {
        tassert(13351401,
                "$geoNear node already has a residual document filter",
                !geoNode->residualFilter);
        geoNode->residualFilter = std::move(solnRoot->filter);
    };

    if (childType == STAGE_GEO_NEAR_2D) {
        setDocFilter(static_cast<GeoNear2DNode*>(child));
    } else {
        setDocFilter(static_cast<GeoNear2DSphereNode*>(child));
    }

    // Replace the FETCH with its (now filtering) child.
    solnRoot = std::move(solnRoot->children[0]);
}
}  // namespace

// static
void QueryPlannerAnalysis::rewriteGeo(std::unique_ptr<QuerySolutionNode>& solnRoot) {
    pushResidualFilterIntoGeoNear(solnRoot);
}

BSONObj QueryPlannerAnalysis::getSortPattern(const BSONObj& indexKeyPattern) {
    BSONObjBuilder sortBob;
    BSONObjIterator kpIt(indexKeyPattern);
    while (kpIt.more()) {
        BSONElement elt = kpIt.next();
        if (elt.type() == BSONType::string) {
            break;
        }
        // The canonical check as to whether a key pattern element is "ascending" or
        // "descending" is (elt.number() >= 0). This is defined by the Ordering class.
        int sortOrder = (elt.number() >= 0) ? 1 : -1;
        sortBob.append(elt.fieldName(), sortOrder);
    }
    return sortBob.obj();
}

// static
bool QueryPlannerAnalysis::explodeForSort(const CanonicalQuery& query,
                                          std::unique_ptr<QuerySolutionNode>* solnRoot) {
    // Upper bound the number of scan leaves is capped at, so it can't overflow and wrap past the
    // cap.
    static constexpr size_t kMaxValue = std::numeric_limits<size_t>::max();

    vector<QuerySolutionNode*> explodableNodes;

    std::unique_ptr<QuerySolutionNode>* toReplace = structureOKForExplode(solnRoot);
    if (!toReplace)
        return false;

    // Find explodable nodes in the subtree rooted at 'toReplace'.
    getExplodableNodes(toReplace->get(), &explodableNodes);

    const BSONObj& desiredSort = query.getFindCommandRequest().getSort();

    // How many scan leaves will result from our expansion?
    size_t totalNumScans = 0;

    // The value of entry i is how many scans we want to blow up for explodableNodes[i]. We
    // calculate this in the loop below and might as well reuse it if we blow up that scan.
    vector<size_t> fieldsToExplode;

    // The sort order we're looking for has to possibly be provided by each of the index scans
    // upon explosion.
    for (auto&& explodableNode : explodableNodes) {
        // We can do this because structureOKForExplode is only true if the leaves are index
        // scans.
        IndexScanNode* isn = const_cast<IndexScanNode*>(getIndexScanNode(explodableNode));
        const IndexBounds& bounds = isn->bounds;

        // Not a point interval prefix, can't try to rewrite.
        if (bounds.isSimpleRange) {
            return false;
        }

        if (isn->index.multikey && isn->index.multikeyPaths.empty()) {
            // The index is multikey but has no path-level multikeyness metadata. In this case,
            // the index can never provide a sort.
            return false;
        }

        // How many scans will we create if we blow up this ixscan?
        size_t numScans = 1;

        // Skip every field that is a union of point intervals. When the index scan is
        // parameterized, we need to check IET instead of the index bounds alone because we need
        // to make sure the same number of exploded index scans will result given any set of
        // input parameters. So that when the plan is recovered from cache and parameterized, we
        // will be sure to have the same number of sort merge branches.
        BSONObjIterator kpIt(isn->index.keyPattern);
        size_t boundsIdx = 0;
        while (kpIt.more()) {
            const auto& oil = bounds.fields[boundsIdx];
            boost::optional<interval_evaluation_tree::IET> iet;
            if (!isn->iets.empty()) {
                tassert(11321030,
                        fmt::format("boundsIdx={} falls outside the iets bounds (size={})",
                                    boundsIdx,
                                    isn->iets.size()),
                        boundsIdx < isn->iets.size());
                iet = isn->iets[boundsIdx];
            }
            if (!isOilExplodable(oil, iet)) {
                break;
            }

            // If multiplying would overflow size_t, use the max value so the cap below still
            // catches it.
            const size_t numIntervals = oil.intervals.size();
            if (numIntervals != 0 && numScans > kMaxValue / numIntervals) {
                numScans = kMaxValue;
            } else {
                numScans *= numIntervals;
            }

            kpIt.next();
            ++boundsIdx;
        }

        // There's no sort order left to gain by exploding.  Just go home.  TODO: verify nothing
        // clever we can do here.
        if (!kpIt.more()) {
            return false;
        }

        // Only explode if there's at least one field to explode for this scan.
        if (0 == boundsIdx) {
            return false;
        }

        // The rest of the fields define the sort order we could obtain by exploding
        // the bounds.
        BSONObjBuilder resultingSortBob;
        while (kpIt.more()) {
            auto elem = kpIt.next();
            if (isn->multikeyFields.find(elem.fieldNameStringData()) != isn->multikeyFields.end()) {
                // One of the indexed fields providing the sort is multikey. It is not correct
                // for a field with multikey components to provide a sort, so break out of this
                // loop and look to see if the resulting sort we can provide is able to satisfy
                // the desired sort.
                break;
            }
            resultingSortBob.append(elem);
        }

        // See if it's the order we're looking for.
        BSONObj possibleSort = resultingSortBob.obj();
        if (!desiredSort.isPrefixOf(possibleSort, SimpleBSONElementComparator::kInstance)) {
            // We can't get the sort order from the index scan. See if we can
            // get the sort by reversing the scan.
            BSONObj reversePossibleSort = QueryPlannerCommon::reverseSortObj(possibleSort);
            if (!desiredSort.isPrefixOf(reversePossibleSort,
                                        SimpleBSONElementComparator::kInstance)) {
                // Can't get the sort order from the reversed index scan either. Give up.
                return false;
            } else {
                // We can get the sort order we need if we reverse the scan.
                QueryPlannerCommon::reverseScans(isn);
            }
        }

        // An index whose collation does not match the query's cannot provide a sort if sort-by
        // fields can contain collatable values.
        if (!CollatorInterface::collatorsMatch(isn->index.collator, query.getCollator())) {
            auto fieldsWithStringBounds =
                IndexScanNode::getFieldsWithStringBounds(bounds, isn->index.keyPattern);
            for (auto&& element : desiredSort) {
                if (fieldsWithStringBounds.count(element.fieldNameStringData()) > 0) {
                    // The field can contain collatable values and therefore we cannot use the
                    // index to provide the sort.
                    return false;
                }
            }
        }

        // Do some bookkeeping to see how many ixscans we'll create total. If addition would
        // overflow size_t, use the max value so the cap below still catches it.
        if (totalNumScans > kMaxValue - numScans) {
            totalNumScans = kMaxValue;
        } else {
            totalNumScans += numScans;
        }

        // And for this scan how many fields we expand.
        fieldsToExplode.push_back(boundsIdx);
    }

    // Too many ixscans spoil the performance.
    if (totalNumScans >
        static_cast<size_t>(
            query.getExpCtx()->getQueryKnobConfiguration().getMaxScansToExplodeForOp())) {
        (*solnRoot)->hitScanLimit = true;
        LOGV2_DEBUG(
            20950,
            5,
            "Could expand ixscans to pull out sort order but resulting scan count is too high",
            "numScans"_attr = totalNumScans);
        return false;
    }

    // If we're here, we can (probably?  depends on how restrictive the structure check is)
    // get our sort order via ixscan blow-up.
    auto merge = std::make_unique<MergeSortNode>();
    merge->sort = desiredSort;

    // When there's a single IX_SCAN explodable, we're guaranteed that the exploded nodes all
    // take different point prefixes so they should produce disjoint results. As such, there's
    // no need to deduplicate. We don't have this guarantee if there're multiple explodable
    // IX_SCAN under an OR node because the index bounds might intersect. Furthermore, we always
    // need to deduplicate if some original index scans need to deduplicate, for example a
    // multikey index.
    merge->dedup = explodableNodes.size() > 1;
    for (size_t i = 0; i < explodableNodes.size(); ++i) {
        if (explodeNode(explodableNodes[i], i, desiredSort, fieldsToExplode[i], &merge->children)) {
            merge->dedup = true;
        }
    }

    merge->computeProperties();

    *toReplace = std::move(merge);

    return true;
}

/**
 * This function is used to check if the given index pattern and direction in the traversal
 * preference can be used to satisfy the given sort pattern (specifically for time series
 * collections). Evaluates to true if the traversalPreference is a prefix of the indexPattern, with
 * ignoredFields skipped over.
 *
 * indexPattern should be the sort order supported by the index, with unsupported and ignored fields
 * removed.
 * ignoredFields should be a list of fields that don't contribute to the overall sort order of the
 * index, ex fields with equality predicates that aren't collated or multikey. These fields should
 * have already been removed from indexPattern and can be ignored in the traversalPreference.
 */
bool QueryPlannerAnalysis::sortMatchesTraversalPreference(
    const TraversalPreference& traversalPreference,
    const BSONObj& indexPattern,
    const std::set<std::string>& ignoredFields) {
    BSONObjIterator sortIter(traversalPreference.sortPattern);
    BSONObjIterator indexIter(indexPattern);
    while (sortIter.more()) {
        BSONElement sortPart = sortIter.next();
        // Skip over ignored fields in the traversal preference.
        if (ignoredFields.contains(std::string(sortPart.fieldNameStringData()))) {
            continue;
        }
        if (!indexIter.more()) {
            // The sort still has more, so it cannot be a prefix of the index.
            return false;
        }

        BSONElement indexPart = indexIter.next();
        tassert(10091001,
                fmt::format("Ignored field {} found in index sort pattern.",
                            indexPart.fieldNameStringData()),
                !ignoredFields.contains(std::string(indexPart.fieldNameStringData())));

        if (!sortPart.isNumber() || !indexPart.isNumber()) {
            return false;
        }

        // If the field doesn't match or the directions don't match, we return false.
        if (strcmp(sortPart.fieldName(), indexPart.fieldName()) != 0 ||
            (sortPart.safeNumberInt() > 0) != (indexPart.safeNumberInt() > 0)) {
            return false;
        }
    }
    return true;
}

bool QueryPlannerAnalysis::analyzeNonBlockingSort(const QueryPlannerParams& params,
                                                  const BSONObj& sortObj,
                                                  const BSONObj& hintObj,
                                                  const bool reverseScanIfNeeded,
                                                  QuerySolutionNode* solnRoot) {
    if (sortObj.isEmpty()) {
        return true;
    }

    // If the sort is $natural, we ignore it, assuming that the caller has detected that and
    // outputted a collscan to satisfy the desired order.
    if (sortObj[query_request_helper::kNaturalSortField]) {
        return true;
    }

    // See if solnRoot gives us the sort.  If so, we're done.
    auto providedSorts = solnRoot->providedSorts();
    if (providedSorts.contains(sortObj)) {
        return true;
    }

    // Sort is not provided.  See if we provide the reverse of our sort pattern.
    // If so, we can reverse the scan direction(s).
    if (reverseScanIfNeeded && shouldReverseScanForSort(solnRoot, params, hintObj, sortObj)) {
        QueryPlannerCommon::reverseScans(solnRoot);
        LOGV2_DEBUG(20951,
                    5,
                    "Reversing ixscan to provide sort",
                    "newPlan"_attr = redact(solnRoot->toString()));
        return true;
    }

    return false;
}

// static
std::unique_ptr<QuerySolutionNode> QueryPlannerAnalysis::analyzeSort(
    const CanonicalQuery& query,
    const QueryPlannerParams& params,
    std::unique_ptr<QuerySolutionNode> solnRoot,
    bool* blockingSortOut) {
    *blockingSortOut = false;

    const FindCommandRequest& findCommand = query.getFindCommandRequest();
    if (params.traversalPreference) {
        // If we've been passed a traversal preference, we might want to reverse the order we
        // scan the data to avoid a blocking sort later in the pipeline.
        auto providedSorts = solnRoot->providedSorts();

        BSONObj solnSortPattern;
        if (solnRoot->getType() == StageType::STAGE_COLLSCAN || isShardedCollScan(solnRoot.get())) {
            // If a collection scan was selected, check if we should reverse the scan direction. We
            // use (clusterField: 1) as the sort order since timeseries collections are always
            // clustered, so collection scans return records in clustering key order.
            // For timeseries collections the clustering key is _id, but since _id is prefixed with
            // minTime this is equivalent to sorting by minTime.
            // A typical traversal preference that satisfies this case is
            // (minTime: 1, direction: -1) for a query sort pattern of (timeField: -1)
            BSONObjBuilder builder;
            builder.append(params.traversalPreference->clusterField, 1);
            solnSortPattern = builder.obj();
        } else {
            solnSortPattern = providedSorts.getBaseSortPattern();
        }

        if (sortMatchesTraversalPreference(params.traversalPreference.value(),
                                           solnSortPattern,
                                           providedSorts.getIgnoredFields()) &&
            QueryPlannerCommon::scanDirectionsEqual(solnRoot.get(),
                                                    -params.traversalPreference->direction)) {
            QueryPlannerCommon::reverseScans(solnRoot.get(), true);
            return solnRoot;
        }
    }

    const BSONObj& sortObj = findCommand.getSort();

    // See if solnRoot gives us the sort.  If so, we're done.
    if (analyzeNonBlockingSort(
            params, sortObj, findCommand.getHint(), /*reverseScanIfNeeded=*/true, solnRoot.get())) {
        return solnRoot;
    }

    // Sort not provided, can't reverse scans to get the sort.  One last trick: We can "explode"
    // index scans over point intervals to an OR of sub-scans in order to pull out a sort.
    // Let's try this.
    if (explodeForSort(query, &solnRoot)) {
        return solnRoot;
    }

    // If we're here, we need to add a sort stage.

    bool sortIsCovered = false;
    if (!solnRoot->fetched()) {
        sortIsCovered = std::all_of(sortObj.begin(), sortObj.end(), [&](BSONElement e) {
            // Meta expression sort components (e.g. {$meta: "randVal"}) cannot be covered by
            // index keys for they require metadata generation which only happens after a fetch.
            // The element value is an object ({$meta: ...}) rather than a numeric direction.
            if (!e.isNumber()) {
                return false;
            }
            // Note that hasField() will return 'false' in the case that this field is a
            // string and there is a non-simple collation on the index. This will lead to
            // encoding of the field from the document on fetch, despite having read the
            // encoded value from the index.
            return solnRoot->hasField(e.fieldName());
        });

        if (!sortIsCovered) {
            auto fetch = std::make_unique<FetchNode>(query.nss());
            fetch->children.push_back(std::move(solnRoot));
            solnRoot = std::move(fetch);
        }
    }

    std::unique_ptr<SortNode> sortNode;
    // When setting the limit on the sort, we need to consider both
    // the limit N and skip count M. The sort should return an ordered list
    // N + M items so that the skip stage can discard the first M results.
    size_t sortLimit = findCommand.getLimit() ? static_cast<size_t>(*findCommand.getLimit()) +
            static_cast<size_t>(findCommand.getSkip().value_or(0))
                                              : 0;
    const uint64_t maxMemoryUsageBytes =
        query.getExpCtx()->getQueryKnobConfiguration().getQueryMaxBlockingSortMemoryUsageBytes();
    if (canUseSimpleSort(*solnRoot, query)) {
        sortNode = std::make_unique<SortNodeSimple>(std::move(solnRoot),
                                                    sortObj,
                                                    sortLimit,
                                                    LimitSkipParameterization::Disabled,
                                                    maxMemoryUsageBytes);
    } else {
        sortNode = std::make_unique<SortNodeDefault>(std::move(solnRoot),
                                                     sortObj,
                                                     sortLimit,
                                                     LimitSkipParameterization::Disabled,
                                                     maxMemoryUsageBytes);
    }
    sortNode->addSortKeyMetadata = query.metadataDeps()[DocumentMetadataFields::kSortKey];
    sortNode->sortIsCovered = sortIsCovered;
    solnRoot = std::move(sortNode);

    *blockingSortOut = true;

    return solnRoot;
}

std::unique_ptr<QuerySolution> QueryPlannerAnalysis::analyzeDataAccess(
    const CanonicalQuery& query,
    const QueryPlannerParams& params,
    std::unique_ptr<QuerySolutionNode> solnRoot) {
    auto soln = std::make_unique<QuerySolution>();

    soln->indexFilterApplied = params.indexFiltersApplied;

    rewriteGeo(solnRoot);

    solnRoot->computeProperties();

    analyzeGeo(params, solnRoot.get());

    const FindCommandRequest& findCommand = query.getFindCommandRequest();

    // solnRoot finds all our results.  Let's see what transformations we must perform to the
    // data.

    const bool isDistinctScanMultiplanningEnabled =
        query.getExpCtx()->isFeatureFlagShardFilteringDistinctScanEnabled();

    // If we're answering a query on a sharded system, we need to drop documents that aren't
    // logically part of our shard.
    //
    // See if we need to fetch information for our shard key.
    // NOTE: Solution nodes only list ordinary, non-transformed index keys for now
    if ((isDistinctScanMultiplanningEnabled || !query.getDistinct()) &&
        (params.mainCollectionInfo.options & QueryPlannerParams::INCLUDE_SHARD_FILTER)) {
        if (!solnRoot->fetched()) {
            // See if we need to fetch information for our shard key.
            // NOTE: Solution nodes only list ordinary, non-transformed index keys for now

            bool fetch = false;
            for (auto&& shardKeyField : params.shardKey) {
                auto fieldAvailability = solnRoot->getFieldAvailability(shardKeyField.fieldName());
                if (fieldAvailability == FieldAvailability::kNotProvided) {
                    // One of the shard key fields is not provided by an index. We need to fetch
                    // the full documents prior to shard filtering.
                    fetch = true;
                    break;
                }
                if (fieldAvailability == FieldAvailability::kHashedValueProvided &&
                    shardKeyField.valueStringDataSafe() != IndexNames::HASHED) {
                    // The index scan provides the hash of a field, but the shard key field is
                    // _not_ hashed. We need to fetch prior to shard filtering in order to
                    // recover the raw value of the field.
                    fetch = true;
                    break;
                }
            }

            if (fetch) {
                auto fetchNode = std::make_unique<FetchNode>(query.nss());
                fetchNode->children.push_back(std::move(solnRoot));
                solnRoot = std::move(fetchNode);
            }
        }

        auto sfn = std::make_unique<ShardingFilterNode>();
        sfn->children.push_back(std::move(solnRoot));
        solnRoot = std::move(sfn);
    }

    bool hasSortStage = false;
    solnRoot = analyzeSort(query, params, std::move(solnRoot), &hasSortStage);

    // This can happen if we need to create a blocking sort stage and we're not allowed to.
    if (!solnRoot) {
        return nullptr;
    }

    // A solution can be blocking if it has a blocking sort stage or
    // a hashed AND stage.
    bool hasAndHashStage = solnRoot->hasNode(STAGE_AND_HASH);
    soln->hasBlockingStage = hasSortStage || hasAndHashStage;

    if (findCommand.getSkip()) {
        auto skip = std::make_unique<SkipNode>(
            std::move(solnRoot), *findCommand.getSkip(), LimitSkipParameterization::Disabled);
        solnRoot = std::move(skip);
    }

    // Project the results.
    if (findCommand.getReturnKey()) {
        // We don't need a projection stage if returnKey was requested since the intended
        // behavior is that the projection is ignored when returnKey is specified.
        solnRoot = std::make_unique<ReturnKeyNode>(
            addSortKeyGeneratorStageIfNeeded(query, hasSortStage, std::move(solnRoot)),
            query.getProj() ? query.getProj()->extractSortKeyMetaFields()
                            : std::vector<FieldPath>{});
    } else if (query.getProj()) {
        solnRoot = analyzeProjection(query, std::move(solnRoot), hasSortStage);
    } else if (isDistinctScanMultiplanningEnabled && query.getDistinct()) {
        // While projections take priority, if we don't have one explicitly on the command, we
        // can choose to add a projection or a fetch if we know our index can cover the distinct
        // query but we want to be able to materialize the results as BSON in the executor.
        solnRoot = analyzeDistinct(query, std::move(solnRoot), hasSortStage);
    } else {
        // Even if there's no projection, the client may want sort key metadata.
        solnRoot = addSortKeyGeneratorStageIfNeeded(query, hasSortStage, std::move(solnRoot));

        // If there's no projection, we must fetch, as the user wants the entire doc.
        if (!solnRoot->fetched() && !query.isCountLike()) {
            auto fetch = std::make_unique<FetchNode>(query.nss());
            fetch->children.push_back(std::move(solnRoot));
            solnRoot = std::move(fetch);
        }
    }

    // When there is both a blocking sort and a limit, the limit will be enforced by the
    // blocking sort. Otherwise, we will have to enforce the limit ourselves since it's not
    // handled inside SORT.
    if (!hasSortStage && findCommand.getLimit()) {
        auto limit = std::make_unique<LimitNode>(
            std::move(solnRoot), *findCommand.getLimit(), LimitSkipParameterization::Disabled);
        solnRoot = std::move(limit);
    }

    solnRoot = tryPushdownProjectBeneathSort(std::move(solnRoot));

    if (!shouldDeferBatchedFetch(query)) {
        if (auto* candidate =
                findBatchedFetchCandidate(query, params, *solnRoot, /*preserveInputOrder=*/false)) {
            soln->eligibleForBatchedIndexScanFetch = true;
            enableBatchedFetch(query, params, *candidate);
        }
    }

    QueryPlannerAnalysis::removeImpreciseInternalExprFilters(params, *solnRoot);

    soln->setRoot(std::move(solnRoot));

    // Try to convert the query solution to have a DISTINCT_SCAN.
    if (isDistinctScanMultiplanningEnabled && query.getDistinct()) {
        // Finalizing a distinct scan plan means pushing FETCH and SHARDING_FILTER stages to the
        // distinct scan. If the plan is already using a distinct scan, a failure in
        // finalizing it means we might be left with an invalid plan.
        const bool mustFinalizeDistinctScan = soln->hasNode(STAGE_DISTINCT_SCAN);
        const bool didFinalizeDistinctScan =
            finalizeDistinctScan(query,
                                 params,
                                 soln.get(),
                                 query.getDistinct()->getKey(),
                                 query.getDistinct()->isDistinctScanDirectionFlipped());
        tassert(9488000,
                "Couldn't finalize a distinct scan plan",
                !mustFinalizeDistinctScan || didFinalizeDistinctScan);
    }

    if (query.isCountLike()) {
        turnIxscanIntoCount(soln.get());
    }

    return soln;
}


bool QueryPlannerAnalysis::isCountScan(QuerySolution* soln) {
    return STAGE_COUNT_SCAN == soln->root()->getType();
}

bool QueryPlannerAnalysis::turnIxscanIntoCount(QuerySolution* soln) {
    QuerySolutionNode* root = soln->root();

    // Root should be an ixscan or fetch w/o any filters.
    if (!(STAGE_FETCH == root->getType() || STAGE_IXSCAN == root->getType())) {
        return false;
    }

    if (STAGE_FETCH == root->getType() && nullptr != root->filter.get()) {
        return false;
    }

    // If the root is a fetch, its child should be an ixscan
    if (STAGE_FETCH == root->getType() && STAGE_IXSCAN != root->children[0]->getType()) {
        return false;
    }

    IndexScanNode* isn = (STAGE_FETCH == root->getType())
        ? static_cast<IndexScanNode*>(root->children[0].get())
        : static_cast<IndexScanNode*>(root);

    // No filters allowed and side-stepping isSimpleRange for now.  TODO: do we ever see
    // isSimpleRange here?  because we could well use it.  I just don't think we ever do see
    // it.

    if (nullptr != isn->filter.get() || isn->bounds.isSimpleRange) {
        return false;
    }

    // Make sure the bounds are OK.
    BSONObj startKey;
    bool startKeyInclusive;
    BSONObj endKey;
    bool endKeyInclusive;

    auto makeCountScan = [&isn](BSONObj& csnStartKey,
                                bool startKeyInclusive,
                                BSONObj& csnEndKey,
                                bool endKeyInclusive,
                                std::vector<interval_evaluation_tree::IET> iets) {
        // Since count scans return no data, they are always forward scans. Index scans, on the
        // other hand, may need to scan the index in reverse order in order to obtain a sort. If
        // the index scan direction is backwards, then we need to swap the start and end of the
        // count scan bounds.
        if (isn->direction < 0) {
            csnStartKey.swap(csnEndKey);
            std::swap(startKeyInclusive, endKeyInclusive);
        }

        auto csn = std::make_unique<CountScanNode>(isn->nss, isn->index);
        csn->startKey = csnStartKey;
        csn->startKeyInclusive = startKeyInclusive;
        csn->endKey = csnEndKey;
        csn->endKeyInclusive = endKeyInclusive;
        csn->iets = std::move(iets);
        return csn;
    };

    if (!IndexBoundsBuilder::isSingleInterval(
            isn->bounds, &startKey, &startKeyInclusive, &endKey, &endKeyInclusive)) {
        return false;
    }

    // Make the count node that we replace the fetch + ixscan with.
    auto csn = makeCountScan(startKey, startKeyInclusive, endKey, endKeyInclusive, isn->iets);
    // Takes ownership of 'cn' and deletes the old root.
    soln->setRoot(std::move(csn));
    return true;
}

}  // namespace mongo
