// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once


#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/exec/collection_scan_common.h"
#include "mongo/db/fts/fts_query.h"
#include "mongo/db/matcher/expression.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/accumulation_statement.h"
#include "mongo/db/pipeline/expression.h"
#include "mongo/db/pipeline/field_path.h"
#include "mongo/db/query/collation/collator_interface.h"
#include "mongo/db/query/compiler/dependency_analysis/dependencies.h"
#include "mongo/db/query/compiler/dependency_analysis/expression_dependencies.h"
#include "mongo/db/query/compiler/logical_model/projection/projection.h"
#include "mongo/db/query/compiler/logical_model/sort_pattern/sort_pattern.h"
#include "mongo/db/query/compiler/metadata/index_entry.h"
#include "mongo/db/query/compiler/optimizer/index_bounds_builder/interval_evaluation_tree.h"
#include "mongo/db/query/compiler/optimizer/join/join_predicate.h"
#include "mongo/db/query/compiler/physical_model/index_bounds/index_bounds.h"
#include "mongo/db/query/compiler/physical_model/query_solution/distribution_desc.h"
#include "mongo/db/query/compiler/physical_model/query_solution/eof_node_type.h"
#include "mongo/db/query/compiler/physical_model/query_solution/stage_types.h"
#include "mongo/db/query/index_hint.h"
#include "mongo/db/query/plan_cache/classic_plan_cache.h"
#include "mongo/db/query/plan_enumerator/plan_enumerator_explain_info.h"
#include "mongo/db/query/record_id_bound.h"
#include "mongo/db/query/record_id_range_list.h"
#include "mongo/db/query/timeseries/bucket_spec.h"
#include "mongo/db/query/util/named_enum.h"
#include "mongo/db/shard_role/shard_catalog/clustered_collection_options_gen.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/modules.h"
#include "mongo/util/str.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <iterator>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <boost/none.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>
// IWYU pragma: no_include "ext/alloc_traits.h"

namespace mongo {
using namespace std::literals::string_view_literals;

class GeoNearExpression;

/**
 * Represents the granularity at which a field is available in a query solution node. Note that the
 * order of the fields represents increasing availability.
 */
enum class FieldAvailability {
    // The field is not provided.
    kNotProvided,

    // The field is provided as a hash of raw data instead of the raw data itself. For example, this
    // can happen when the field is a hashed field in an index.
    kHashedValueProvided,

    // The field is completely provided.
    kFullyProvided,
};

std::ostream& operator<<(std::ostream& os, FieldAvailability value);

/**
 * Where a node may appear in a plan built by the parallelism planner.
 */
enum class ParallelEligibility {
    // The node is not allowed anywhere in a parallel plan, even the 'serial' suffix.
    kDisallowed,

    // The node runs correctly above the gather, but is not run on the workers themselves.
    kSerialOnly,

    // The node may run inside the parallel section.
    kParallelizable,
};

/**
 * Represents the set of sort orders satisfied by the data returned from a particular
 * QuerySolutionNode.
 */
class ProvidedSortSet {
public:
    ProvidedSortSet(BSONObj pattern, std::set<std::string> ignoreFields)
        : _baseSortPattern(std::move(pattern)), _ignoredFields(std::move(ignoreFields)) {}
    ProvidedSortSet(BSONObj pattern)
        : _baseSortPattern(std::move(pattern)), _ignoredFields(std::set<std::string>()) {}
    ProvidedSortSet() = default;

    /**
     * Returns true if the 'input' sort order is provided.
     *
     * Note: This function is sensitive to direction, i.e, if a pattern {a: 1} is provided, {a: -1}
     * may not be provided.
     */
    bool contains(BSONObj input) const;
    BSONObj getBaseSortPattern() const {
        return _baseSortPattern;
    }
    const std::set<std::string>& getIgnoredFields() const {
        return _ignoredFields;
    }
    std::string debugString() const {
        str::stream ss;
        ss << "baseSortPattern: " << _baseSortPattern << ", ignoredFields: [";
        for (auto&& ignoreField : _ignoredFields) {
            ss << ignoreField
               << /* last element */ (ignoreField == *_ignoredFields.rbegin() ? "" : ", ");
        }
        ss << "]";
        return ss;
    }

private:
    // The base sort order that is used as a reference to generate all possible sort orders. It is
    // also implied that all the prefixes of '_baseSortPattern' are provided.
    BSONObj _baseSortPattern;

    // Object to hold set of fields on which there is an equality predicate in the 'query' and
    // doesn't contribute to the sort order. Note that this doesn't include multiKey fields or
    // collations fields since they can contribute to the sort order.
    std::set<std::string> _ignoredFields;
};

std::ostream& operator<<(std::ostream& os, const ProvidedSortSet& value);
bool operator==(const ProvidedSortSet& lhs, const ProvidedSortSet& rhs);
bool operator!=(const ProvidedSortSet& lhs, const ProvidedSortSet& rhs);

/**
 * An empty ProvidedSortSet that can be used in QSNs that have no children and don't derive from
 * QuerySolutionNodeWithSortSet.
 */
inline const static ProvidedSortSet kEmptySet;

/**
 * This is an abstract representation of a query plan.  It can be transcribed into a tree of
 * PlanStages, which can then be handed to a PlanRunner for execution.
 */
struct [[MONGO_MOD_NEEDS_REPLACEMENT]] QuerySolutionNode {
    QuerySolutionNode() = default;

    /**
     * Constructs a QuerySolutionNode with a single child.
     */
    QuerySolutionNode(std::unique_ptr<QuerySolutionNode> child) {
        children.push_back(std::move(child));
    }

    virtual ~QuerySolutionNode() = default;

    /**
     * Return a std::string representation of this node and any children.
     */
    std::string toString() const;

    /**
     * What stage should this node be transcribed to?  See stage_types.h.
     */
    virtual StageType getType() const = 0;

    /**
     * Internal function called by toString()
     */
    virtual void appendToString(str::stream* ss, int indent) const = 0;

    //
    // Computed properties
    //

    /**
     * Must be called before any properties are examined.
     */
    virtual void computeProperties() {
        for (size_t i = 0; i < children.size(); ++i) {
            children[i]->computeProperties();
        }
    }

    /**
     * If true, one of these are true:
     *          1. All outputs are already fetched, or
     *          2. There is a stage in place that makes a FETCH stage unnecessary.
     *
     * If false, a fetch needs to be placed above the root in order to provide results.
     *
     * Usage: To determine if every possible result that might reach the root
     * will be fully-fetched or not.  We don't want any surplus fetches.
     */
    virtual bool fetched() const = 0;

    /**
     * Returns the granularity at which the tree rooted at this node provides data with the field
     * name 'field'. This data can come from any of the types of the WSM.
     *
     * Usage: If an index-only plan has all the fields we're interested in, we don't
     * have to fetch to show results with those fields.
     */
    virtual FieldAvailability getFieldAvailability(const std::string& field) const = 0;

    /**
     * Syntactic sugar on top of getFieldAvailability(). Returns true if the 'field' is fully
     * provided and false otherwise.
     */
    bool hasField(const std::string& field) const {
        return getFieldAvailability(field) == FieldAvailability::kFullyProvided;
    }

    /**
     * Returns true if the tree rooted at this node provides data that is sorted by its location on
     * disk.
     *
     * Usage: If all the children of an STAGE_AND_HASH have this property, we can compute the AND
     * faster by replacing the STAGE_AND_HASH with STAGE_AND_SORTED.
     */
    virtual bool sortedByDiskLoc() const = 0;

    /**
     * Returns a 'ProvidedSortSet' object which can be used to determine the possible sort orders of
     * the data returned from this node.
     *
     * Usage:
     * 1. If our plan gives us a sort order, we don't have to add a sort stage.
     * 2. If all the children of an OR have the same sort order, we can maintain that
     *    sort order with a STAGE_SORT_MERGE instead of STAGE_OR.
     */
    virtual const ProvidedSortSet& providedSorts() const = 0;

    /**
     * Make a deep copy.
     */
    virtual std::unique_ptr<QuerySolutionNode> clone() const = 0;

    /**
     * Adds a vector of query solution nodes to the list of children of this node.
     */
    void addChildren(std::vector<std::unique_ptr<QuerySolutionNode>> newChildren) {
        children.reserve(children.size() + newChildren.size());
        children.insert(children.end(),
                        std::make_move_iterator(newChildren.begin()),
                        std::make_move_iterator(newChildren.end()));
    }

    bool getScanLimit() {
        if (hitScanLimit) {
            return hitScanLimit;
        }
        for (const auto& child : children) {
            if (child->getScanLimit()) {
                hitScanLimit = true;
                return true;
            }
        }
        return false;
    }

    /**
     * True, if this node, or any of it's children is of the given 'type'.
     */
    bool hasNode(StageType type) const;

    /**
     * True, if this node, and all of it's children are eligible to be cached.
     */
    bool isEligibleForPlanCache() const;

    /**
     * True, if later stages won't need more metadata from input. The return value should be aligned
     * with corresponding DocumentSource's DepsTracker::State, true for EXHAUSTIVE_META or
     * EXHAUSTIVE_ALL.
     */
    virtual bool metadataExhausted() const {
        return false;
    }

    /**
     * Where this node may appear in a plan built by the parallelism planner. Defaults to
     * kDisallowed, so a node type has to opt in explicitly.
     */
    virtual ParallelEligibility parallelEligibility() const {
        return ParallelEligibility::kDisallowed;
    }

    /**
     * Returns the id associated with this node. Each node in a 'QuerySolution' tree is assigned a
     * unique identifier, which are assigned as sequential positive integers starting from 1.  An id
     * of 0 means that no id was explicitly assigned during construction of the QuerySolution.
     *
     * The identifiers are unique within the tree, but not across trees. The identifiers are
     * assigned from bottom to top: id of a parent is always greater than
     * id of a child.
     */
    PlanNodeId nodeId() const {
        return _nodeId;
    }

    template <typename H>
    friend H AbslHashValue(H state, const QuerySolutionNode& c) {
        c.hash(absl::HashState::Create(&state));
        return state;
    }

    virtual void hash(absl::HashState state) const {
        state = absl::HashState::combine(std::move(state), getType());
        for (const auto& child : children) {
            state = absl::HashState::combine(std::move(state), *child.get());
        }
    }

    std::vector<std::unique_ptr<QuerySolutionNode>> children;

    // If a stage has a non-NULL filter all values outputted from that stage must pass that
    // filter.
    std::unique_ptr<MatchExpression> filter;

    bool hitScanLimit = false;

    /**
     * Physical properties computed by the parallel planner.
     */
    struct PhysicalProps {
        DistributionDesc distribution = DistributionDesc::unpartitioned();
    };

    // Set by the parallelism planner on the nodes of a parallel plan. Unset on every other node,
    // including all nodes of a serial plan.
    boost::optional<PhysicalProps> physicalProps;

    /**
     * The distribution this node produces. Only valid on a node the parallelism planner annotated.
     */
    const DistributionDesc& distribution() const {
        tassert(13623416,
                "node has no physical properties: the parallelism planner did not annotate it",
                physicalProps);
        return physicalProps->distribution;
    }

    void setDistribution(DistributionDesc distribution) {
        physicalProps = PhysicalProps{std::move(distribution)};
    }

    /**
     * Returns a pair consisting of:
     *  - First node of the specified type found by pre-order traversal. If node was not found, this
     *    pair element is nullptr.
     *  - Total number of nodes with the specified type in tree.
     */
    std::pair<const QuerySolutionNode*, size_t> getFirstNodeByType(StageType type) const;

    static void assertSupportsLeftMostBranchTraversal(const QuerySolutionNode* node) {
        // At the moment, we only extend a solution plan with a tree for $group stage(s), which have
        // exactly one child. The only node with more than one child that we accept is $lookup,
        // where we descend down the first child, representing the main collection. We'll replace
        // the left-most branch descent with a full tree traversal, if/when it becomes necessary.
        tassert(5842800,
                "Only chain extension trees are supported",
                node->children.size() == 1 || node->getType() == StageType::STAGE_EQ_LOOKUP ||
                    node->getType() == StageType::STAGE_EQ_LOOKUP_UNWIND);
    }

protected:
    QuerySolutionNode(QuerySolutionNode&&) noexcept = default;

    /**
     * Formatting helper used by toString().
     */
    static void addIndent(str::stream* ss, int level);

    /**
     * Every solution node has properties and this adds the debug info for the
     * properties.
     */
    void addCommon(str::stream* ss, int indent) const;

    /**
     * Copy base query solution data from 'this' to 'other'.
     */
    void cloneBaseData(QuerySolutionNode* other) const {
        for (size_t i = 0; i < this->children.size(); i++) {
            other->children.push_back(this->children[i]->clone());
        }
        if (nullptr != this->filter) {
            other->filter = this->filter->clone();
        }
        other->physicalProps = this->physicalProps;
    }

    bool eligibleForPlanCache = true;

private:
    // Allows the QuerySolution constructor to set '_nodeId'.
    friend class QuerySolution;

    QuerySolutionNode(const QuerySolutionNode&) = delete;
    QuerySolutionNode& operator=(const QuerySolutionNode&) = delete;

    PlanNodeId _nodeId{0u};
};

struct QuerySolutionNodeWithSortSet : public QuerySolutionNode {
    QuerySolutionNodeWithSortSet() = default;

    /**
     * This constructor is only useful for QuerySolutionNodes with a single child.
     */
    explicit QuerySolutionNodeWithSortSet(std::unique_ptr<QuerySolutionNode> child)
        : QuerySolutionNode(std::move(child)) {}

    const ProvidedSortSet& providedSorts() const final {
        return sortSet;
    }

    void cloneBaseData(QuerySolutionNodeWithSortSet* other) const {
        QuerySolutionNode::cloneBaseData(other);
        other->sortSet = sortSet;
    }

    ProvidedSortSet sortSet;
};

/**
 * Why the parallel planner decided on the serial or the parallel plan.
 *
 *   - kQueryKnob: parallel query is disabled (internalQueryEnableParallelQuery) or the maximum
 *     degree of parallelism is at most one (internalQueryMaxDegreeOfParallelism).
 *   - kCollectionSize: the collection does not exist or is below the minimum size
 *     (internalQueryParallelQueryMinCollectionSizeBytes).
 *   - kUnsupportedNode: the plan contains a node or access path that is not parallel eligible.
 *   - kRequiresNaturalOrder: the query requires a natural scan order, with a '$natural' hint or
 *     sort, which a parallel plan would not preserve. Query settings index hints may do so too, so
 *     any applied query settings report this reason as well, as do capped collections, which
 *     return documents in insertion order without a sort.
 *   - kSingleBatch: the find command has singleBatch set, so only the first batch is returned and
 *     the cost of starting parallel workers is not worth paying for it.
 *   - kLinearizableReadConcern: the operation uses linearizable read concern, which is not
 *     supported with a parallel plan.
 *   - kPassedHeuristicGates: every gate passed, so the parallel plan was built.
 */
#define PARALLEL_PLAN_REASON_TABLE(X)                      \
    X(kQueryKnob, "queryKnob")                             \
    X(kCollectionSize, "collectionSize")                   \
    X(kUnsupportedNode, "unsupportedNode")                 \
    X(kRequiresNaturalOrder, "requestedNaturalOrder")      \
    X(kSingleBatch, "singleBatch")                         \
    X(kLinearizableReadConcern, "linearizableReadConcern") \
    X(kPassedHeuristicGates, "passedHeuristicGates")

QUERY_UTIL_NAMED_ENUM_DEFINE(ParallelPlanReason, PARALLEL_PLAN_REASON_TABLE)
#undef PARALLEL_PLAN_REASON_TABLE

/**
 * Which plan the parallel planner decided on. This is the winning plan from the planner but not
 * necessarily the one that executes.
 *
 * toStringData() gives the name explain reports for each.
 */
#define PARALLEL_PLAN_DECISION_TABLE(X) \
    X(kSerial, "serial")                \
    X(kParallel, "parallel")

QUERY_UTIL_NAMED_ENUM_DEFINE(ParallelPlanDecision, PARALLEL_PLAN_DECISION_TABLE)
#undef PARALLEL_PLAN_DECISION_TABLE

/**
 * Explain related information from the parallel planner.
 */
struct ParallelPlanExplain {
    ParallelPlanDecision decision;
    ParallelPlanReason reason;
};

/**
 * A QuerySolution must be entirely self-contained and own everything inside of it.
 *
 * A tree of stages may be built from a QuerySolution.  The QuerySolution must outlive the tree
 * of stages.
 */
class QuerySolution {
public:
    QuerySolution() = default;

    /**
     * Return true if this solution tree contains a node of the given 'type'.
     */
    bool hasNode(StageType type) const {
        return _root && _root->hasNode(type);
    }

    /**
     * Return true if all nodes in the solution tree can be cached.
     */
    bool isEligibleForPlanCache() const {
        return !_root || _root->isEligibleForPlanCache();
    }

    /**
     * Output a human-readable std::string representing the plan.
     */
    std::string toString() const {
        if (!_root) {
            return "empty query solution";
        }

        str::stream ss;
        _root->appendToString(&ss, 0);
        return ss;
    }

    /**
     * Returns a one-line summary of the plan's leaves, e.g. "IXSCAN { a: 1 }, IXSCAN { b: 1 }" for
     * the slow query log. Explain's 'planSummary' sets 'wrapInputs', which makes unions and
     * intersections wrap their inputs, e.g. "OR(IXSCAN { a: 1 }, IXSCAN { b: 1 })".
     */
    std::string summaryString(bool wrapInputs = false) const;

    /**
     * Returns the lines of explain's 'planSummary'. A join plan is drawn as a tree of its optimized
     * join prefix, with a line for each join and collection access, e.g.
     *   HASH_JOIN [prod._id = productId]
     *   +-- BUILD: COLLSCAN prod
     *   +-- PROBE: IXSCAN orders { status: 1 }
     * Other plans are summarized by summaryString() with 'wrapInputs' set.
     */
    std::vector<std::string> explainPlanSummary() const;

    [[MONGO_MOD_NEEDS_REPLACEMENT]] const QuerySolutionNode* root() const {
        return _root.get();
    }
    [[MONGO_MOD_NEEDS_REPLACEMENT]] QuerySolutionNode* root() {
        return _root.get();
    }

    /**
     * Extends the solution's tree by attaching it to the tree rooted at 'extensionRoot'. The
     * extension tree must contain exactly one 'SentinelNode' node that denotes the attachment
     * point. Sets _unextendedRootId to the nodeId of the old root.
     * Returns the depth of the extension tree, which is the number of nodes from 'extensionRoot' to
     * the sentinel node (the sentinel doesn't increment the depth).
     */
    int extendWith(std::unique_ptr<QuerySolutionNode> extensionRoot);

    /*
     * Removes every node from the root to the specified node, including the root but excluding the
     * specified node. Returns the depth of the removed subtree, which is the same as the number of
     * nodes from the root to the 'targetNode' ('targetNode' doesn't increment the depth).
     */
    int removePathFromExtension(PlanNodeId targetNode);

    /**
     * Assigns the QuerySolutionNode rooted at 'root' to this QuerySolution. Also assigns a unique
     * identifying integer to each node in the tree, which can subsequently be displayed in debug
     * output (e.g. explain).
     */
    void setRoot(std::unique_ptr<QuerySolutionNode> root);

    /**
     * Attaches a parallel alternative to the serial plan this solution describes. The serial root
     * stays the plan of record: root(), hash(), hasNode(), isEligibleForPlanCache() and the rest
     * of the solution's metadata keep describing it.
     */
    void setParallelRoot(std::unique_ptr<QuerySolutionNode> parallelRoot);

    bool hasParallelRoot() const {
        return _parallelRoot != nullptr;
    }

    /**
     * The parallel alternative to root(), or nullptr if there is none.
     */
    const QuerySolutionNode* parallelRoot() const {
        return _parallelRoot.get();
    }

    /**
     * Records explain related information for the parallel planner.
     */
    void setParallelPlanExplain(ParallelPlanExplain info) {
        _parallelPlanExplain = std::move(info);
    }

    const boost::optional<ParallelPlanExplain>& parallelPlanExplain() const {
        return _parallelPlanExplain;
    }

    /**
     * Returns a vector containing all of the secondary namespaces referenced by this tree, except
     * for 'mainNss'. This vector is used to track which secondary namespaces we should acquire
     * locks for. Note that the namespaces are returned in sorted order.
     */
    std::vector<NamespaceStringOrUUID> getAllSecondaryNamespaces(const NamespaceString& mainNss);

    template <typename H>
    friend H AbslHashValue(H h, const QuerySolution& qs) {
        auto initial = H::combine(std::move(h), qs.taggedMatchExpressionHash);
        if (qs._root) {
            return H::combine(std::move(initial), *qs._root);
        }
        return initial;
    }

    size_t hash() const {
        return absl::Hash<QuerySolution>()(*this);
    }

    /**
     * Returns a pair consisting of:
     *  - First node of the specified type found by pre-order traversal. If node was not found, this
     *    pair element is nullptr.
     *  - Total number of nodes with the specified type in tree.
     */
    std::pair<const QuerySolutionNode*, size_t> getFirstNodeByType(StageType type) const;

    /**
     * If the solution was extended via extendWith() method, returns nodeId of the node that used to
     * be root before extension. Otherwise, returns kEmptyPlanNodeId.
     */
    PlanNodeId unextendedRootId() const {
        return _unextendedRootId;
    }

    /**
     * Returns true when the query solution has been extended via the extendWith() method.
     */
    bool hasExtension() const {
        // unextendedRootId is set to kEmptyPlanNodeId in the class initializer, which indicates
        // that there is no extension in the tree. After the call to extendWith() we set this to the
        // node ID immediately below the extension tree.
        return unextendedRootId() != kEmptyPlanNodeId;
    }

    // There are two known scenarios in which a query solution might potentially block:
    //
    // Sort stage:
    // If the solution has a sort stage, the sort wasn't provided by an index, so we might want
    // to scan an index to provide that sort in a non-blocking fashion.
    //
    // Hashed AND stage:
    // The hashed AND stage buffers data from multiple index scans and could block. In that case,
    // we would want to fall back on an alternate non-blocking solution.
    bool hasBlockingStage{false};

    // Planning metadata for access-path counters, independent of whether the batching feature
    // flag is enabled. True when the plan has a FETCH + IXSCAN pair that can safely batch and
    // reorder output.
    bool eligibleForBatchedIndexScanFetch{false};

    // TODO: SERVER-88503 Remove Index Filters feature.
    // Runner executing this solution might be interested in knowing
    // if the planning process for this solution was based on filtered indices.
    bool indexFilterApplied{false};

    // True if this solution exists only because QueryPlanner::plan() was asked for CBR-only
    // candidate plans ('includeCBROnlyPlans'). Only the cost-based ranker may rank such a plan:
    // the multi-planner never runs it against other candidates. Not part of the solution hash.
    bool cbrOnly{false};

    // Owned here. Used by the plan cache.
    std::unique_ptr<SolutionCacheData> cacheData;

    PlanEnumeratorExplainInfo _enumeratorExplainInfo;

    // Score calculated by PlanRanker. Only present if there are multiple candidate plans.
    // TODO SERVER-131545 Refactor QuerySolution::score into BaseCandidatePlan: a score is a
    // property of a candidacy, not of the plan, and belongs next to
    // BaseCandidatePlan::adjustedScore as one per-candidate scores record.
    boost::optional<double> score;

    // Used for populating the 'isCached' field in explain when the query is not parameterized.
    size_t taggedMatchExpressionHash{0};

private:
    QuerySolution(const QuerySolution&) = delete;
    QuerySolution& operator=(const QuerySolution&) = delete;

    void assignNodeIds(PlanNodeId& lastNodeId, QuerySolutionNode& node);

    std::unique_ptr<QuerySolutionNode> _root;
    std::unique_ptr<QuerySolutionNode> _parallelRoot;
    boost::optional<ParallelPlanExplain> _parallelPlanExplain;
    PlanNodeId _unextendedRootId{kEmptyPlanNodeId};
};

using QuerySolutionVector = std::vector<std::unique_ptr<QuerySolution>>;

inline bool isCBROnlyCollscan(const QuerySolution& soln) {
    return soln.cbrOnly && soln.cacheData &&
        soln.cacheData->solnType == SolutionCacheData::COLLSCAN_SOLN;
}

struct CollectionScanNode : public QuerySolutionNodeWithSortSet {
    CollectionScanNode(NamespaceString nss = {});
    ~CollectionScanNode() override {}

    StageType getType() const override {
        return STAGE_COLLSCAN;
    }

    ParallelEligibility parallelEligibility() const override {
        // The oplog-only flags are implied by '!isOplog', but are checked anyway in case they are
        // ever set on other scans.
        const bool splittable = !isClustered && !clusteredIndex && !isOplog &&
            rangeList.isUnbounded() && !resumeScanPoint && !requestResumeToken && !tailable &&
            direction == 1 && !shouldTrackLatestOplogTimestamp && !assertTsHasNotFallenOff &&
            !shouldWaitForOplogVisibility && !stopApplyingFilterAfterFirstMatch;
        return splittable ? ParallelEligibility::kParallelizable : ParallelEligibility::kSerialOnly;
    }

    void computeProperties() override;
    void appendToString(str::stream* ss, int indent) const override;

    bool fetched() const override {
        return true;
    }
    FieldAvailability getFieldAvailability(const std::string& field) const override {
        return FieldAvailability::kFullyProvided;
    }
    bool sortedByDiskLoc() const override {
        // It's possible this is overly conservative. By definition
        // a collection scan is sorted by its record ids, so if
        // we're scanning forward this might be true. However,
        // in practice this is only important for choosing between
        // hash and merge for index intersection.
        return false;
    }

    // Tells whether this scan will be performed as a clustered collection scan in SBE.
    bool doClusteredCollectionScanSbe() const {
        return (isClustered && !isOplog && (!rangeList.isUnbounded() || resumeScanPoint));
    }

    // Tells whether this scan will be performed as a clustered collection scan in classic.
    bool doClusteredCollectionScanClassic() const {
        return (isClustered && !isOplog && !rangeList.isUnbounded());
    }

    void markNotEligibleForPlanCache() {
        eligibleForPlanCache = false;
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;

    // Name of the namespace.
    NamespaceString nss;

    // The set of RecordId ranges to scan. Default-constructed as unbounded (all records).
    // For clustered non-oplog scans this encodes the planner-derived bounds.
    RecordIdRangeList rangeList;

    // If present, this parameter denotes the clustering info on the collection
    boost::optional<ClusteredIndexSpec> clusteredIndex;

    // Are the query and collection using the same collation?
    // Or are the bounds excluding situations where collation matters?
    bool hasCompatibleCollation;

    // If true, the collection scan will return a token that can be used to resume the scan.
    bool requestResumeToken = false;

    // If present, collection scan will seek to the exact RecordId.
    // - If 'tolerateKeyNotFound' is false, and if the RecordId does not exist, it will raise
    // KeyNotFound.
    // - If 'tolerateKeyNotFound' is true, and if the RecordId does not exist, it will seek to the
    // next valid one.
    // This field must only be set on forward collection scans and cannot be used in conjunction
    // with 'rangeList' bounds.
    boost::optional<ResumeScanPoint> resumeScanPoint;

    // Should we make a tailable cursor?
    bool tailable;

    // Should we keep track of the timestamp of the latest oplog entry we've seen? This information
    // is needed to merge cursors from the oplog in order of operation time when reading the oplog
    // across a sharded cluster.
    bool shouldTrackLatestOplogTimestamp = false;

    // Assert that the specified timestamp has not fallen off the oplog.
    boost::optional<Timestamp> assertTsHasNotFallenOff = boost::none;

    // Scan direction: 1 means forward; -1 means reverse.
    int direction{1};

    // Tells whether the collection is clustered (which includes oplog collections).
    bool isClustered = false;

    // Tells whether the collection is an oplog.
    bool isOplog = false;

    // Whether or not to wait for oplog visibility on oplog collection scans.
    bool shouldWaitForOplogVisibility = false;

    // Once the first matching document is found, assume that all documents after it must match.
    // This is useful for oplog queries where we know we will see records ordered by the ts field.
    bool stopApplyingFilterAfterFirstMatch = false;
};

/**
 * A VirtualScanNode is similar to a collection or an index scan except that it doesn't depend on an
 * underlying storage implementation. It can be used to represent a virtual
 * collection or an index scan in memory by using a backing vector of BSONArray.
 */
struct VirtualScanNode : public QuerySolutionNodeWithSortSet {
    enum class ScanType { kCollScan, kIxscan };

    VirtualScanNode(std::vector<BSONArray> docs,
                    ScanType scanType,
                    bool hasRecordId,
                    BSONObj indexKeyPattern = {});

    StageType getType() const override {
        return STAGE_VIRTUAL_SCAN;
    }

    void appendToString(str::stream* ss, int indent) const override;

    bool fetched() const override {
        return scanType == ScanType::kCollScan;
    }
    FieldAvailability getFieldAvailability(const std::string& field) const override {
        if (scanType == ScanType::kCollScan) {
            return FieldAvailability::kFullyProvided;
        } else {
            return indexKeyPattern.hasField(field) ? FieldAvailability::kFullyProvided
                                                   : FieldAvailability::kNotProvided;
        }
    }
    bool sortedByDiskLoc() const override {
        return false;
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;

    // A representation of a collection's documents. Here we use a BSONArray so metadata like a
    // RecordId can be stored alongside of the main document payload. The format of the data in
    // BSONArray is entirely up to a client of this node, but if this node is to be used for
    // consumption downstream by stage builder implementations it must conform to the format
    // expected by those stage builders. That expected contract depends on the hasRecordId flag. If
    // the hasRecordId flag is 'false' the BSONArray will have a single element that is a BSONObj
    // representation of a document being produced from this node. If 'hasRecordId' is true, then
    // each BSONArray in docs will carry a RecordId in the zeroth position of the array and a
    // BSONObj in the first position of the array.
    std::vector<BSONArray> docs;

    // Indicates whether the scan is mimicking a collection scan or index scan.
    const ScanType scanType;

    // A flag to indicate the format of the BSONArray document payload in the above vector, docs. If
    // hasRecordId is set to true, then both a RecordId and a BSONObj document are stored in that
    // order for every BSONArray in docs. Otherwise, the RecordId is omitted and the BSONArray will
    // only carry a BSONObj document.
    bool hasRecordId;

    // Set when 'scanType' is 'kIxscan'.
    BSONObj indexKeyPattern;
};

struct AndHashNode : public QuerySolutionNode {
    AndHashNode();
    ~AndHashNode() override;

    StageType getType() const override {
        return STAGE_AND_HASH;
    }

    void appendToString(str::stream* ss, int indent) const override;

    bool fetched() const override;
    FieldAvailability getFieldAvailability(const std::string& field) const override;
    bool sortedByDiskLoc() const override {
        return false;
    }
    const ProvidedSortSet& providedSorts() const override {
        return children.back()->providedSorts();
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;
};

struct AndSortedNode : public QuerySolutionNodeWithSortSet {
    AndSortedNode();
    ~AndSortedNode() override;

    StageType getType() const override {
        return STAGE_AND_SORTED;
    }

    void appendToString(str::stream* ss, int indent) const override;

    bool fetched() const override;
    FieldAvailability getFieldAvailability(const std::string& field) const override;
    bool sortedByDiskLoc() const override {
        return true;
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;
};

struct OrNode : public QuerySolutionNodeWithSortSet {
    OrNode();
    ~OrNode() override;

    StageType getType() const override {
        return STAGE_OR;
    }

    void appendToString(str::stream* ss, int indent) const override;

    bool fetched() const override;
    FieldAvailability getFieldAvailability(const std::string& field) const override;
    bool sortedByDiskLoc() const override {
        // Even if our children are sorted by their diskloc or other fields, we don't maintain
        // any order on the output.
        return false;
    }

    std::unique_ptr<QuerySolutionNode> clone() const override;

    bool dedup;
};

struct MergeSortNode : public QuerySolutionNodeWithSortSet {
    MergeSortNode();
    ~MergeSortNode() override;

    StageType getType() const override {
        return STAGE_SORT_MERGE;
    }

    void appendToString(str::stream* ss, int indent) const override;

    bool fetched() const override;
    FieldAvailability getFieldAvailability(const std::string& field) const override;
    bool sortedByDiskLoc() const override {
        return false;
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;

    void computeProperties() override {
        for (size_t i = 0; i < children.size(); ++i) {
            children[i]->computeProperties();
        }
        sortSet = ProvidedSortSet(sort, std::set<std::string>());
    }

    BSONObj sort;
    bool dedup;
};

struct FetchNode : public QuerySolutionNode {
    enum class BatchingHint { kDisallow, kAllowBatching };

    explicit FetchNode(NamespaceString nss, BatchingHint batchingHint = BatchingHint::kDisallow)
        : nss(std::move(nss)), batchingHint(batchingHint) {}
    FetchNode(std::unique_ptr<QuerySolutionNode> child,
              NamespaceString nss,
              BatchingHint batchingHint = BatchingHint::kDisallow)
        : QuerySolutionNode(std::move(child)), nss(std::move(nss)), batchingHint(batchingHint) {}
    ~FetchNode() override {}

    StageType getType() const override {
        return STAGE_FETCH;
    }

    ParallelEligibility parallelEligibility() const override {
        return ParallelEligibility::kSerialOnly;
    }

    void appendToString(str::stream* ss, int indent) const override;

    bool fetched() const override {
        return true;
    }
    FieldAvailability getFieldAvailability(const std::string& field) const override {
        return FieldAvailability::kFullyProvided;
    }
    bool sortedByDiskLoc() const override {
        return batchingHint == BatchingHint::kDisallow && children[0]->sortedByDiskLoc();
    }
    const ProvidedSortSet& providedSorts() const override {
        return batchingHint == BatchingHint::kAllowBatching ? kEmptySet
                                                            : children[0]->providedSorts();
    }

    std::unique_ptr<QuerySolutionNode> clone() const override;

    NamespaceString nss;
    // The execution engine may honor this hint and batch the fetch, which can reorder records.
    BatchingHint batchingHint;
    // The full predicate, including the residual 'filter', to recheck when index keys may be
    // stale. Fetches that validate index keys use only the residual filter.
    std::unique_ptr<MatchExpression> staleKeyFilter;
};

struct [[MONGO_MOD_NEEDS_REPLACEMENT]] IndexScanNode : public QuerySolutionNodeWithSortSet {
    IndexScanNode(NamespaceString nss, IndexEntry index);
    ~IndexScanNode() override {}

    void computeProperties() override;

    StageType getType() const override {
        return STAGE_IXSCAN;
    }

    void appendToString(str::stream* ss, int indent) const override;

    bool fetched() const override {
        return false;
    }
    FieldAvailability getFieldAvailability(const std::string& field) const override;
    bool sortedByDiskLoc() const override;

    std::unique_ptr<QuerySolutionNode> clone() const final;

    bool operator==(const IndexScanNode& other) const;

    /**
     * This function extracts a list of field names from 'indexKeyPattern' whose corresponding index
     * bounds in 'bounds' can contain strings.  This is the case if there are intervals containing
     * String, Object, or Array values.
     */
    static std::set<std::string_view> getFieldsWithStringBounds(const IndexBounds& bounds,
                                                                const BSONObj& indexKeyPattern);

    void hash(absl::HashState h) const override {
        h = absl::HashState::combine(
            std::move(h), index.identifier.catalogName, index.identifier.disambiguator);
        // NOTE: We ignore the actual index bounds here. This is fine because this function is only
        // used to implement the 'isCached' field in explain, so it needs to only distinguish plans
        // that share the same plan cache key.
        QuerySolutionNode::hash(std::move(h));
    }

    NamespaceString nss;

    IndexEntry index;

    int direction;

    // Indicates that this index scan may produce index keys in batches for its parent fetch. The
    // SBE stage builder consumes this flag to create batched index scan + fetch plans when the
    // plan shape supports it.
    // TODO SERVER-136310: Consume this flag to create batched index scan + fetch Classic plans.
    bool allowBatching = false;

    // If there's a 'returnKey' projection we add key metadata.
    bool addKeyMetadata;

    bool shouldDedup = false;

    IndexBounds bounds;

    const CollatorInterface* queryCollator;

    // The set of paths in the index key pattern which have at least one multikey path component, or
    // empty if the index either is not multikey or does not have path-level multikeyness metadata.
    //
    // The correct set of paths is computed and stored here by computeProperties().
    std::set<std::string_view> multikeyFields;

    /**
     * A vector of Interval Evaluation Trees (IETs) with the same ordering as the index key pattern.
     */
    std::vector<interval_evaluation_tree::IET> iets;
};

struct ReturnKeyNode : public QuerySolutionNode {
    ReturnKeyNode(std::unique_ptr<QuerySolutionNode> child,
                  std::vector<FieldPath> sortKeyMetaFields)
        : QuerySolutionNode(std::move(child)), sortKeyMetaFields(std::move(sortKeyMetaFields)) {}

    StageType getType() const override {
        return STAGE_RETURN_KEY;
    }

    ParallelEligibility parallelEligibility() const override {
        return ParallelEligibility::kSerialOnly;
    }

    void appendToString(str::stream* ss, int indent) const final;

    bool fetched() const final {
        return children[0]->fetched();
    }
    FieldAvailability getFieldAvailability(const std::string& field) const final {
        return FieldAvailability::kNotProvided;
    }
    bool sortedByDiskLoc() const final {
        return children[0]->sortedByDiskLoc();
    }
    const ProvidedSortSet& providedSorts() const final {
        return children[0]->providedSorts();
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;

    std::vector<FieldPath> sortKeyMetaFields;
};

/**
 * MatchNode is used for $match aggregation stages that are pushed down to SBE.
 */
struct MatchNode : public QuerySolutionNode {
    MatchNode(std::unique_ptr<QuerySolutionNode> child, std::unique_ptr<MatchExpression> filter)
        : QuerySolutionNode(std::move(child)) {
        this->filter = std::move(filter);
    }

    StageType getType() const override {
        return STAGE_MATCH;
    }

    ParallelEligibility parallelEligibility() const override {
        return ParallelEligibility::kParallelizable;
    }

    /**
     * Data from the match node is considered fetched iff the child provides fetched data.
     */
    bool fetched() const override {
        return children[0]->fetched();
    }

    FieldAvailability getFieldAvailability(const std::string& field) const override {
        return children[0]->getFieldAvailability(field);
    }

    bool sortedByDiskLoc() const override {
        return children[0]->sortedByDiskLoc();
    }

    const ProvidedSortSet& providedSorts() const override {
        return children[0]->providedSorts();
    }

    void appendToString(str::stream* ss, int indent) const final;
    std::unique_ptr<QuerySolutionNode> clone() const final;
};

/**
 * UnwindNode is used for $unwind aggregation stages that are pushed down to SBE.
 */
struct UnwindNode : public QuerySolutionNode {
    /**
     * This struct describes an Unwind operation. It's factored into a separate 'Spec' type since
     * EqLookupNode (in the $LU combined mode) also stores a copy of this information.
     */
    struct UnwindSpec {
        // Path in the document to the field to unwind.
        FieldPath fieldPath;

        // Iff true, then if the path is null, missing, or an empty array, unwind outputs the
        // document.
        bool preserveNullAndEmptyArrays;

        // Optional output path in which to return the array index unwound to this output doc.
        boost::optional<FieldPath> indexPath;
    };

    UnwindNode(std::unique_ptr<QuerySolutionNode> child, UnwindSpec spec)
        : QuerySolutionNode(std::move(child)), spec(std::move(spec)) {}

    StageType getType() const override {
        return STAGE_UNWIND;
    }

    /**
     * Data from the unwind node is considered fetched iff the child provides fetched data.
     */
    bool fetched() const override {
        return children[0]->fetched();
    }

    FieldAvailability getFieldAvailability(const std::string& field) const override {
        return children[0]->getFieldAvailability(field);
    }

    bool sortedByDiskLoc() const override {
        return children[0]->sortedByDiskLoc();
    }

    const ProvidedSortSet& providedSorts() const override {
        return children[0]->providedSorts();
    }

    void appendToString(str::stream* ss, int indent) const final;
    std::unique_ptr<QuerySolutionNode> clone() const final;

    UnwindSpec spec;
};  // struct UnwindNode

/**
 * ReplaceRootNode is used for $replaceRoot aggregation stages that are pushed down to SBE.
 */
struct ReplaceRootNode : public QuerySolutionNode {
    ReplaceRootNode(std::unique_ptr<QuerySolutionNode> child,
                    boost::intrusive_ptr<Expression> newRoot)
        : QuerySolutionNode(std::move(child)), newRoot(newRoot) {}

    StageType getType() const override {
        return STAGE_REPLACE_ROOT;
    }

    /**
     * Data from the replaceRoot node is considered fetched iff the child provides fetched data.
     */
    bool fetched() const override {
        return children[0]->fetched();
    }

    FieldAvailability getFieldAvailability(const std::string& field) const override {
        return FieldAvailability::kNotProvided;
    }

    bool sortedByDiskLoc() const override {
        return children[0]->sortedByDiskLoc();
    }

    const ProvidedSortSet& providedSorts() const override {
        return children[0]->providedSorts();
    }

    void appendToString(str::stream* ss, int indent) const final;
    std::unique_ptr<QuerySolutionNode> clone() const final;

    boost::intrusive_ptr<Expression> newRoot;
};

/**
 * We have a few implementations of the projection functionality. They are chosen by constructing
 * a type derived from this abstract struct. The most general implementation 'ProjectionNodeDefault'
 * is much slower than the fast-path implementations. We only really have all the information
 * available to choose a projection implementation at planning time.
 */
struct ProjectionNode : public QuerySolutionNodeWithSortSet {
    ProjectionNode(std::unique_ptr<QuerySolutionNode> child,
                   const MatchExpression* fullExpression,
                   projection_ast::Projection proj)
        : QuerySolutionNodeWithSortSet(std::move(child)),
          fullExpression(fullExpression),
          proj(std::move(proj)) {}

    // Only the implementations that are known to be safe to run on the workers opt in.
    ParallelEligibility parallelEligibility() const override {
        return ParallelEligibility::kSerialOnly;
    }

    void computeProperties() final;

    void appendToString(str::stream* ss, int indent) const final;

    /**
     * Data from the projection node is considered fetch iff the child provides fetched data.
     */
    bool fetched() const override {
        return children[0]->fetched();
    }

    FieldAvailability getFieldAvailability(const std::string& field) const override {
        // If we were to construct a plan where the input to the project stage was a hashed value,
        // and that field was retained exactly, then we would mistakenly return 'kFullyProvided'.
        // The important point here is that we are careful to construct plans where we fetch before
        // projecting if there is hashed data, collation keys, etc. So this situation does not
        // arise.
        return proj.isFieldRetainedExactly(std::string_view{field})
            ? FieldAvailability::kFullyProvided
            : FieldAvailability::kNotProvided;
    }

    bool sortedByDiskLoc() const override {
        // Projections destroy the RecordId.  By returning true here, this kind of implies that a
        // fetch could still be done upstream.
        //
        // Perhaps this should be false to not imply that there *is* a RecordId?  Kind of a
        // corner case.
        return children[0]->sortedByDiskLoc();
    }

protected:
    void cloneProjectionData(ProjectionNode* copy) const;

public:
    /**
     * Identify projectionImplementation type as a string.
     */
    virtual std::string_view projectionImplementationTypeToString() const = 0;

    // The full query tree. Needed when we have positional operators. Owned in the CanonicalQuery,
    // not here, so here this is a native pointer, not a std_unique, to avoid having to clone it.
    const MatchExpression* fullExpression;

    projection_ast::Projection proj;
};

/**
 * This is the most general implementation of the projection functionality. It handles every case.
 */
struct ProjectionNodeDefault final : ProjectionNode {
    using ProjectionNode::ProjectionNode;

    StageType getType() const override {
        return STAGE_PROJECTION_DEFAULT;
    }

    ParallelEligibility parallelEligibility() const final {
        return ParallelEligibility::kParallelizable;
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;

    std::string_view projectionImplementationTypeToString() const final {
        return "DEFAULT"sv;
    }
};

/**
 * This is a fast-path for when the projection is fully covered by one index.
 */
struct ProjectionNodeCovered final : ProjectionNode {
    ProjectionNodeCovered(std::unique_ptr<QuerySolutionNode> child,
                          const MatchExpression* fullExpression,
                          projection_ast::Projection proj,
                          BSONObj coveredKeyObj)
        : ProjectionNode(std::move(child), fullExpression, std::move(proj)),
          coveredKeyObj(std::move(coveredKeyObj)) {}

    StageType getType() const override {
        return STAGE_PROJECTION_COVERED;
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;

    std::string_view projectionImplementationTypeToString() const final {
        return "COVERED_ONE_INDEX"sv;
    }

    // This is the key pattern of the index supplying our covered data. We can pre-compute which
    // fields to include and cache that data for later if we know we only have one index.
    BSONObj coveredKeyObj;
};

/**
 * This is a fast-path for when the projection only has inclusions on non-dotted fields.
 */
struct ProjectionNodeSimple final : ProjectionNode {
    using ProjectionNode::ProjectionNode;

    StageType getType() const override {
        return STAGE_PROJECTION_SIMPLE;
    }

    ParallelEligibility parallelEligibility() const final {
        return ParallelEligibility::kParallelizable;
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;

    std::string_view projectionImplementationTypeToString() const final {
        return "SIMPLE_DOC"sv;
    }
};

struct SortKeyGeneratorNode : public QuerySolutionNode {
    StageType getType() const override {
        return STAGE_SORT_KEY_GENERATOR;
    }

    ParallelEligibility parallelEligibility() const final {
        return ParallelEligibility::kSerialOnly;
    }

    bool fetched() const final {
        return children[0]->fetched();
    }

    FieldAvailability getFieldAvailability(const std::string& field) const final {
        return children[0]->getFieldAvailability(field);
    }

    bool sortedByDiskLoc() const final {
        return children[0]->sortedByDiskLoc();
    }

    const ProvidedSortSet& providedSorts() const final {
        return children[0]->providedSorts();
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;

    void appendToString(str::stream* ss, int indent) const final;

    // The user-supplied sort pattern.
    BSONObj sortSpec;
};

/**
 * This enum is used to mark which limit and skip values should be parameterized. Currently we only
 * support parameterization of limit and skip that are part of find command or became a part of find
 * command after agg pushdown. Parameterization of limits and skips that remained a part of agg
 * pipeline is not supported.
 */
enum class LimitSkipParameterization : bool { Enabled = true, Disabled = false };

struct SortNode : public QuerySolutionNodeWithSortSet {
    SortNode(std::unique_ptr<QuerySolutionNode> child,
             BSONObj pattern,
             size_t limit,
             LimitSkipParameterization canBeParameterized,
             uint64_t maxMemoryUsageBytes)
        : QuerySolutionNodeWithSortSet(std::move(child)),
          pattern(std::move(pattern)),
          limit(limit),
          canBeParameterized(canBeParameterized),
          maxMemoryUsageBytes(maxMemoryUsageBytes) {}
    SortNode(const SortNode& other);

    ~SortNode() override {}

    ParallelEligibility parallelEligibility() const override {
        // A sort does not care what order its input arrives in, but a limit carried by the sort
        // bounds how much of the collection the query reads.
        return limit > 0 ? ParallelEligibility::kDisallowed : ParallelEligibility::kSerialOnly;
    }

    void appendToString(str::stream* ss, int indent) const override;

    bool fetched() const override {
        return children[0]->fetched();
    }
    FieldAvailability getFieldAvailability(const std::string& field) const override {
        return children[0]->getFieldAvailability(field);
    }
    bool sortedByDiskLoc() const override {
        return false;
    }

    void computeProperties() override {
        for (size_t i = 0; i < children.size(); ++i) {
            children[i]->computeProperties();
        }
        sortSet = ProvidedSortSet(pattern, std::set<std::string>());
    }

    BSONObj pattern;

    // Sum of both limit and skip count in the parsed query.
    size_t limit;
    // Enables or disables parameterization of limit value. Must be enabled iff this is a part of
    // find command (possibly after agg pushdown).
    LimitSkipParameterization canBeParameterized = LimitSkipParameterization::Disabled;

    bool addSortKeyMetadata = false;
    bool sortIsCovered = false;

    // The maximum number of bytes of memory we're willing to use during execution of the sort. If
    // this limit is exceeded and we're not allowed to spill to disk, the query will fail at
    // execution time. Otherwise, the data will be spilled to disk. Sourced from the per-operation
    // QueryKnobConfiguration at construction time.
    const uint64_t maxMemoryUsageBytes;

protected:
    void cloneSortData(SortNode* copy) const;

private:
    virtual std::string_view sortImplementationTypeToString() const = 0;
};

/**
 * Represents sort algorithm that can handle any kind of input data.
 */
struct SortNodeDefault final : public SortNode {
    using SortNode::SortNode;

    StageType getType() const override {
        return STAGE_SORT_DEFAULT;
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;

    std::string_view sortImplementationTypeToString() const override {
        return "DEFAULT"sv;
    }
};

/**
 * Represents a special, optimized sort algorithm that is only correct if:
 *  - The input data is fetched.
 *  - The input data has no metadata attached.
 *  - The record id can be discarded.
 */
struct SortNodeSimple final : public SortNode {
    using SortNode::SortNode;

    StageType getType() const override {
        return STAGE_SORT_SIMPLE;
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;

    std::string_view sortImplementationTypeToString() const override {
        return "SIMPLE"sv;
    }
};

struct LimitNode : public QuerySolutionNode {
    LimitNode(std::unique_ptr<QuerySolutionNode> child,
              long long limit,
              LimitSkipParameterization canBeParameterized)
        : QuerySolutionNode(std::move(child)),
          limit(limit),
          canBeParameterized(canBeParameterized) {}
    LimitNode(const LimitNode& other);

    ~LimitNode() override {}

    StageType getType() const override {
        return STAGE_LIMIT;
    }

    ParallelEligibility parallelEligibility() const override {
        // A limit changes how much of the collection the query needs to read, which alters the
        // parallelism gate on the amount of data scanned.
        return ParallelEligibility::kDisallowed;
    }

    void appendToString(str::stream* ss, int indent) const override;

    bool fetched() const override {
        return children[0]->fetched();
    }
    FieldAvailability getFieldAvailability(const std::string& field) const override {
        return children[0]->getFieldAvailability(field);
    }
    bool sortedByDiskLoc() const override {
        return children[0]->sortedByDiskLoc();
    }
    const ProvidedSortSet& providedSorts() const override {
        return children[0]->providedSorts();
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;

    long long limit;
    // Enables or disables parameterization of limit value. Must be enabled iff this is a part of
    // find command (possibly after agg pushdown).
    LimitSkipParameterization canBeParameterized = LimitSkipParameterization::Disabled;
};

struct SkipNode : public QuerySolutionNode {
    SkipNode(std::unique_ptr<QuerySolutionNode> child,
             long long skip,
             LimitSkipParameterization canBeParameterized)
        : QuerySolutionNode(std::move(child)), skip(skip), canBeParameterized(canBeParameterized) {}
    SkipNode(const SkipNode& other);

    ~SkipNode() override {}

    StageType getType() const override {
        return STAGE_SKIP;
    }

    ParallelEligibility parallelEligibility() const override {
        // A skip changes how much of the collection the query needs to read, which alters the
        // parallelism gate on the amount of data scanned.
        return ParallelEligibility::kDisallowed;
    }
    void appendToString(str::stream* ss, int indent) const override;

    bool fetched() const override {
        return children[0]->fetched();
    }
    FieldAvailability getFieldAvailability(const std::string& field) const override {
        return children[0]->getFieldAvailability(field);
    }
    bool sortedByDiskLoc() const override {
        return children[0]->sortedByDiskLoc();
    }
    const ProvidedSortSet& providedSorts() const override {
        return children[0]->providedSorts();
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;

    long long skip;
    // Enables or disables parameterization of limit value. Must be enabled iff this is a part of
    // find command (possibly after agg pushdown).
    LimitSkipParameterization canBeParameterized = LimitSkipParameterization::Disabled;
};

struct GeoNear2DNode : public QuerySolutionNodeWithSortSet {
    GeoNear2DNode(NamespaceString nss, IndexEntry index)
        : nss(std::move(nss)),
          nq(nullptr),
          index(std::move(index)),
          addPointMeta(false),
          addDistMeta(false) {}

    ~GeoNear2DNode() override {}

    StageType getType() const override {
        return STAGE_GEO_NEAR_2D;
    }
    void appendToString(str::stream* ss, int indent) const override;

    bool fetched() const override {
        return true;
    }
    FieldAvailability getFieldAvailability(const std::string& field) const override {
        return FieldAvailability::kFullyProvided;
    }
    bool sortedByDiskLoc() const override {
        return false;
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;

    NamespaceString nss;

    // Not owned here
    const GeoNearExpression* nq;
    IndexBounds baseBounds;

    IndexEntry index;
    bool addPointMeta;
    bool addDistMeta;

    // Residual predicate to evaluate on the fetched document inside the stage, after the distance
    // check and before BSON ownership and the distance sorter. Unlike 'filter' -- which
    // GeoNear2DStage applies to the index KEY -- this may reference fields that are not in the
    // index key pattern.
    std::unique_ptr<MatchExpression> residualFilter;
};

struct GeoNear2DSphereNode : public QuerySolutionNodeWithSortSet {
    GeoNear2DSphereNode(NamespaceString nss, IndexEntry index)
        : nss(std::move(nss)),
          nq(nullptr),
          index(std::move(index)),
          addPointMeta(false),
          addDistMeta(false) {}

    ~GeoNear2DSphereNode() override {}

    StageType getType() const override {
        return STAGE_GEO_NEAR_2DSPHERE;
    }
    void appendToString(str::stream* ss, int indent) const override;

    bool fetched() const override {
        return true;
    }
    FieldAvailability getFieldAvailability(const std::string& field) const override {
        return FieldAvailability::kFullyProvided;
    }
    bool sortedByDiskLoc() const override {
        return false;
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;

    NamespaceString nss;

    // Not owned here
    const GeoNearExpression* nq;
    IndexBounds baseBounds;

    IndexEntry index;
    bool addPointMeta;
    bool addDistMeta;

    // Residual predicate to evaluate on the fetched document inside the stage, after the distance
    // check and before BSON ownership and the distance sorter. This predicate is evaluated against
    // the fetched document, so it may reference fields that are not part of the geo index key
    // pattern.
    std::unique_ptr<MatchExpression> residualFilter;
};

//
// Internal nodes used to provide functionality
//

/**
 * If we're answering a query on a sharded cluster, docs must be checked against the shard key
 * to ensure that we don't return data that shouldn't be there.  This must be done prior to
 * projection, and in fact should be done as early as possible to avoid propagating stale data
 * through the pipeline.
 */
struct ShardingFilterNode : public QuerySolutionNode {
    ShardingFilterNode() {}
    ~ShardingFilterNode() override {}

    StageType getType() const override {
        return STAGE_SHARDING_FILTER;
    }

    ParallelEligibility parallelEligibility() const override {
        return ParallelEligibility::kParallelizable;
    }
    void appendToString(str::stream* ss, int indent) const override;

    bool fetched() const override {
        return children[0]->fetched();
    }
    FieldAvailability getFieldAvailability(const std::string& field) const override {
        return children[0]->getFieldAvailability(field);
    }
    bool sortedByDiskLoc() const override {
        return children[0]->sortedByDiskLoc();
    }
    const ProvidedSortSet& providedSorts() const override {
        return children[0]->providedSorts();
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;
};

/**
 * Distinct queries only want one value for a given field.  We run an index scan but
 * *always* skip over the current key to the next key.
 */
struct DistinctNode : public QuerySolutionNodeWithSortSet {
    DistinctNode(NamespaceString nss, IndexEntry index)
        : nss(std::move(nss)), index(std::move(index)) {}

    ~DistinctNode() override {}

    StageType getType() const override {
        return STAGE_DISTINCT_SCAN;
    }
    void appendToString(str::stream* ss, int indent) const override;

    // This stage is created "on top" of normal planning and as such the properties
    // below don't really matter.
    bool fetched() const override {
        return isFetching;
    }

    FieldAvailability getFieldAvailability(const std::string& field) const override {
        // Compound hashed indexes can be covered when the projection is not on the hashed field.
        // Other custom index access methods may return non-exact key data - this function is
        // currently used for covering exact key data only.
        auto indexPluginName = IndexNames::findPluginName(index.keyPattern);
        switch (IndexNames::nameToType(indexPluginName)) {
            case IndexType::INDEX_BTREE:
            case IndexType::INDEX_HASHED:
                break;
            default:
                // All other index types provide no fields.
                return FieldAvailability::kNotProvided;
        }

        const auto keyElem = index.keyPattern[field];
        if (keyElem.eoo()) {
            return FieldAvailability::kNotProvided;
        }

        // The distinct scan can return collation keys, but we can still consider the field fully
        // provided. This is because the logic around when the index bounds might incorporate
        // collation keys does not rely on 'getFieldAvailability()'. As a future improvement, we
        // could look into using 'getFieldAvailabilty()' for collation covering analysis.
        return keyElem.isNumber() ? FieldAvailability::kFullyProvided
                                  : FieldAvailability::kHashedValueProvided;
    }

    bool sortedByDiskLoc() const override {
        return false;
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;

    void computeProperties() override;

    void hash(absl::HashState h) const override {
        h = absl::HashState::combine(
            std::move(h), index.identifier.catalogName, index.identifier.disambiguator);
        // NOTE: We ignore the actual index bounds here. This is fine because this function is only
        // used to implement the 'isCached' field in explain, so it needs to only distinguish plans
        // that share the same plan cache key.
        QuerySolutionNode::hash(std::move(h));
    }

    NamespaceString nss;

    IndexEntry index;
    IndexBounds bounds;

    const CollatorInterface* queryCollator = nullptr;

    // We are distinct-ing over the 'fieldNo'-th field of 'index.keyPattern'.
    int fieldNo{0};
    int direction{1};

    bool isShardFiltering = false;
    bool isFetching = false;

    // Indicates that the distinct field may be multikey and the scan should proceed as if iterating
    // over the sorted list of values that would result from unwinding the distinct field.
    bool unwindsArrays = false;
};

/**
 * Some count queries reduce to counting how many keys are between two entries in a Btree.
 */
struct CountScanNode : public QuerySolutionNodeWithSortSet {
    CountScanNode(NamespaceString nss, IndexEntry index)
        : nss(std::move(nss)), index(std::move(index)) {}

    ~CountScanNode() override {}

    StageType getType() const override {
        return STAGE_COUNT_SCAN;
    }
    void appendToString(str::stream* ss, int indent) const override;

    bool fetched() const override {
        return false;
    }
    FieldAvailability getFieldAvailability(const std::string& field) const override {
        return FieldAvailability::kFullyProvided;
    }
    bool sortedByDiskLoc() const override {
        return false;
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;

    NamespaceString nss;

    IndexEntry index;

    BSONObj startKey;
    bool startKeyInclusive = false;

    BSONObj endKey;
    bool endKeyInclusive = false;

    /**
     * A vector of Interval Evaluation Trees (IETs) with the same ordering as the index key pattern.
     */
    std::vector<interval_evaluation_tree::IET> iets;
};

struct EofNode : public QuerySolutionNodeWithSortSet {
    EofNode(eof_node::EOFType type) : type(type) {}

    StageType getType() const override {
        return STAGE_EOF;
    }

    void appendToString(str::stream* ss, int indent) const override;

    bool fetched() const override {
        return false;
    }

    FieldAvailability getFieldAvailability(const std::string& field) const override {
        return FieldAvailability::kNotProvided;
    }

    bool sortedByDiskLoc() const override {
        return false;
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;

    eof_node::EOFType type;
};

struct TextOrNode : public OrNode {
    TextOrNode() {}

    StageType getType() const override {
        return STAGE_TEXT_OR;
    }

    void appendToString(str::stream* ss, int indent) const override;
    std::unique_ptr<QuerySolutionNode> clone() const final;
};

struct TextMatchNode : public QuerySolutionNodeWithSortSet {
    TextMatchNode(NamespaceString nss,
                  IndexEntry index,
                  std::unique_ptr<fts::FTSQuery> ftsQuery,
                  bool wantTextScore)
        : nss(std::move(nss)),
          index(std::move(index)),
          ftsQuery(std::move(ftsQuery)),
          wantTextScore(wantTextScore) {}

    StageType getType() const override {
        return STAGE_TEXT_MATCH;
    }

    void appendToString(str::stream* ss, int indent) const override;

    // Text's return is LOC_AND_OBJ so it's fetched and has all fields.
    bool fetched() const override {
        return true;
    }
    FieldAvailability getFieldAvailability(const std::string& field) const override {
        return FieldAvailability::kFullyProvided;
    }
    bool sortedByDiskLoc() const override {
        return false;
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;

    NamespaceString nss;

    IndexEntry index;
    std::unique_ptr<fts::FTSQuery> ftsQuery;

    // The number of fields in the prefix of the text index. For example, if the key pattern is
    //
    //   { a: 1, b: 1, _fts: "text", _ftsx: 1, c: 1 }
    //
    // then the number of prefix fields is 2, because of "a" and "b".
    size_t numPrefixFields = 0u;

    // "Prefix" fields of a text index can handle equality predicates.  We group them with the
    // text node while creating the text leaf node and convert them into a BSONObj index prefix
    // when we finish the text leaf node.
    BSONObj indexPrefix;

    // True, if we need to compute text scores.
    bool wantTextScore;
};

struct GroupNode : public QuerySolutionNode {
    GroupNode(std::unique_ptr<QuerySolutionNode> child,
              boost::intrusive_ptr<Expression> groupByExpression,
              std::vector<AccumulationStatement> accs,
              bool merging,
              bool willBeMerged,
              bool shouldProduceBson,
              OrderedPathSet nonArrayIdFields = {},
              bool eligibleForStreamingGroup = false)
        : QuerySolutionNode(std::move(child)),
          groupByExpression(groupByExpression),
          accumulators(std::move(accs)),
          doingMerge(merging),
          willBeMerged(willBeMerged),
          shouldProduceBson(shouldProduceBson),
          nonArrayIdFields(std::move(nonArrayIdFields)),
          eligibleForStreamingGroup(eligibleForStreamingGroup) {
        // Use the DepsTracker to extract the fields that the 'groupByExpression' and accumulator
        // expressions depend on.
        DepsTracker deps;
        expression::addDependencies(groupByExpression.get(), &deps);
        for (auto&& acc : accumulators) {
            expression::addDependencies(acc.expr.argument.get(), &deps);
        }

        requiredFields = std::move(deps.fields);
        needWholeDocument = deps.needWholeDocument;
        needsAnyMetadata = deps.getNeedsAnyMetadata();
    }

    StageType getType() const override {
        return STAGE_GROUP;
    }

    void appendToString(str::stream* ss, int indent) const override;

    bool fetched() const override {
        return true;
    }

    FieldAvailability getFieldAvailability(const std::string& field) const override {
        // All fields are available, but none of them map to original document.
        return FieldAvailability::kNotProvided;
    }
    bool sortedByDiskLoc() const override {
        return false;
    }

    const ProvidedSortSet& providedSorts() const override {
        return kEmptySet;
    }

    std::unique_ptr<QuerySolutionNode> clone() const override;

    bool metadataExhausted() const final {
        return true;
    }

    boost::intrusive_ptr<Expression> groupByExpression;
    std::vector<AccumulationStatement> accumulators;
    bool doingMerge;
    bool willBeMerged;

    // Carries the fields this GroupNode depends on. Namely, 'requiredFields' contains the union of
    // the fields in the 'groupByExpressions' and the fields in the input Expressions of the
    // 'accumulators'.
    OrderedPathSet requiredFields;
    bool needWholeDocument = false;
    bool needsAnyMetadata = false;

    // If set to true, generated SBE plan will produce result as BSON object. If false,
    // 'sbe::Object' is produced instead.
    bool shouldProduceBson;

    OrderedPathSet nonArrayIdFields;

    // TODO SERVER-138546: Remove the eligibility counter once streaming group runs.
    const bool eligibleForStreamingGroup;
};

// Group node that processes input clustered by the group key.
struct StreamingGroupNode : public GroupNode {
    StreamingGroupNode(std::unique_ptr<QuerySolutionNode> child,
                       boost::intrusive_ptr<Expression> groupByExpression,
                       std::vector<AccumulationStatement> accs,
                       bool willBeMerged,
                       bool shouldProduceBson,
                       OrderedPathSet nonArrayIdFields)
        : GroupNode(std::move(child),
                    std::move(groupByExpression),
                    std::move(accs),
                    /*merging=*/false,
                    willBeMerged,
                    shouldProduceBson,
                    std::move(nonArrayIdFields)) {}

    StageType getType() const override {
        return STAGE_STREAMING_GROUP;
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;
};

/**
 * Represents a lookup from a foreign collection by equality match on foreign and local fields.
 * Performs left outer join between the child (local) collection and other (foreign) collection.
 * Each local document will have a field with array of all matched documents in foreign collection.
 * Matching is performed using equality operator on specified fields in local and foreign documents.
 *
 * Only direct lookup from foreign collection is supported. Foreign collection is represented
 * by direct name rather than QuerySolutionNode.
 */
struct EqLookupNode : public QuerySolutionNode {
    /**
     * Enum describing the possible algorithms that can be used to execute a pushed down $lookup.
     */
    enum class LookupStrategy {
        // Execute the join by storing entries from the foreign collection in a hash table.
        kHashJoin,

        // Execute the join by doing an index lookup in the foreign collection.
        kIndexedLoopJoin,

        // Execute the join by iterating over the foreign collection for each local key.
        kNestedLoopJoin,

        // Create a plan for a non existent foreign collection.
        kNonExistentForeignCollection,

        // There is an index but it has an incompatible collation. Decide at run time (on a
        // per-document basis) whether the index can be used to perform the lookup, or whether a
        // collection scan must be used instead.
        kDynamicIndexedLoopJoin,
    };

    static std::string_view serializeLookupStrategy(LookupStrategy strategy) {
        switch (strategy) {
            case EqLookupNode::LookupStrategy::kHashJoin:
                return "HashJoin";
            case EqLookupNode::LookupStrategy::kIndexedLoopJoin:
                return "IndexedLoopJoin";
            case EqLookupNode::LookupStrategy::kNestedLoopJoin:
                return "NestedLoopJoin";
            case EqLookupNode::LookupStrategy::kNonExistentForeignCollection:
                return "NonExistentForeignCollection";
            case EqLookupNode::LookupStrategy::kDynamicIndexedLoopJoin:
                return "DynamicIndexedLoopJoin";
            default:
                uasserted(6357204, "Unknown $lookup strategy type");
        }
    }

    EqLookupNode(std::vector<std::unique_ptr<QuerySolutionNode>> children,
                 const NamespaceString& foreignCollection,
                 const FieldPath& joinFieldLocal,
                 const FieldPath& joinFieldForeign,
                 const FieldPath& joinField,
                 EqLookupNode::LookupStrategy lookupStrategy,
                 bool shouldProduceBson,
                 bool collationCompatibleForDilj = true)
        : foreignCollection(foreignCollection),
          joinFieldLocal(joinFieldLocal),
          joinFieldForeign(joinFieldForeign),
          joinField(joinField),
          lookupStrategy(lookupStrategy),
          collationCompatibleForDilj(collationCompatibleForDilj),
          shouldProduceBson(shouldProduceBson) {
        tassert(11801400, "EqLookupNode needs at least two input streams", children.size() > 1);
        tassert(11801401,
                "Index-based $lookup strategy must provide an indexed stream as second source",
                (lookupStrategy != EqLookupNode::LookupStrategy::kIndexedLoopJoin &&
                 lookupStrategy != EqLookupNode::LookupStrategy::kDynamicIndexedLoopJoin) ||
                    children[1]->getType() == STAGE_FETCH);
        tassert(
            11801402,
            "Dynamic index-based $lookup strategy must provide a fallback stream as third source",
            lookupStrategy != EqLookupNode::LookupStrategy::kDynamicIndexedLoopJoin ||
                children.size() == 3);
        addChildren(std::move(children));
    }

    /**
     * Constructor for the combined $lookup + $unwind case ($LU macro). The 'unwindSpec' describes
     * the absorbed $unwind stage that always unwinds the "as" output array of the $lookup.
     */
    EqLookupNode(std::vector<std::unique_ptr<QuerySolutionNode>> children,
                 const NamespaceString& foreignCollection,
                 const FieldPath& joinFieldLocal,
                 const FieldPath& joinFieldForeign,
                 const FieldPath& joinField,
                 EqLookupNode::LookupStrategy lookupStrategy,
                 bool shouldProduceBson,
                 bool preserveNullAndEmptyArrays,
                 const boost::optional<FieldPath>& indexPath,
                 bool collationCompatibleForDilj = true)
        : EqLookupNode(std::move(children),
                       foreignCollection,
                       joinFieldLocal,
                       joinFieldForeign,
                       joinField,
                       lookupStrategy,
                       shouldProduceBson,
                       collationCompatibleForDilj) {
        unwindSpec.emplace(
            UnwindNode::UnwindSpec{joinField, preserveNullAndEmptyArrays, indexPath});
    }

    StageType getType() const override {
        return unwindSpec ? STAGE_EQ_LOOKUP_UNWIND : STAGE_EQ_LOOKUP;
    }

    void appendToString(str::stream* ss, int indent) const override;

    bool fetched() const override {
        return children[0]->fetched();
    }

    FieldAvailability getFieldAvailability(const std::string& field) const override {
        if (field == joinField) {
            // This field is available, but isn't mapped to the original document.
            return FieldAvailability::kNotProvided;
        } else {
            return children[0]->getFieldAvailability(field);
        }
    }

    bool sortedByDiskLoc() const override {
        return children[0]->sortedByDiskLoc();
    }

    const ProvidedSortSet& providedSorts() const final {
        // Right now, we conservatively return kEmptySet. A future optimization could theoretically
        // take the "joinField" into account when deciding whether this provides a sort or not.
        return kEmptySet;
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;

    /**
     * The foreign (inner) collection namespace string.
     */
    NamespaceString foreignCollection;

    /**
     * The local (outer) join field.
     */
    FieldPath joinFieldLocal;

    /**
     * The foreign (inner) join field.
     */
    FieldPath joinFieldForeign;

    /**
     * The "as" field for the output field that will be added to local (outer) document.
     * The field stores the array of all matched foreign (inner) documents.
     * If the field already exists in the local (outer) document, the field will be overwritten.
     */
    FieldPath joinField;

    /**
     * The algorithm that will be used to execute this 'EqLookupNode'. Defaults to nested loop join
     * as it's applicable independent of collection sizes or the availability of indexes.
     */
    LookupStrategy lookupStrategy = LookupStrategy::kNestedLoopJoin;

    /**
     * Only meaningful when 'lookupStrategy' is kDynamicIndexedLoopJoin. True if the chosen index
     * has a collation compatible with the query (no run-time type check needed for collation).
     * False if the collation is incompatible and the type check is required. (The other reason for
     * DILJ - a sparse index - is derived at lowering directly from the index's 'sparse' flag.)
     */
    bool collationCompatibleForDilj = true;

    /**
     * If set to true, generated SBE plan will produce result as BSON object. If false,
     * 'sbe::Object' is produced instead.
     */
    bool shouldProduceBson;

    /**
     * When set, this node represents the combined $LU ($lookup + $unwind) macro. The spec
     * describes the absorbed $unwind stage that unwinds the "as" output array of the $lookup,
     * making the node act like a SQL join. When absent, this node is a plain $lookup.
     */
    boost::optional<UnwindNode::UnwindSpec> unwindSpec;
};  // struct EqLookupNode

struct SentinelNode : public QuerySolutionNode {
    SentinelNode() {}

    StageType getType() const override {
        return STAGE_SENTINEL;
    }

    void appendToString(str::stream* ss, int indent) const override;

    bool fetched() const override {
        return true;
    }

    FieldAvailability getFieldAvailability(const std::string& field) const override {
        return FieldAvailability::kFullyProvided;
    }
    bool sortedByDiskLoc() const override {
        return false;
    }

    const ProvidedSortSet& providedSorts() const final {
        return kEmptySet;
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;
};

/**
 * Represents a node to unpack time-series buckets into measurements. Currently we only support
 * unpacking buckets with a statically known set of fields in SBE.
 */
struct UnpackTsBucketNode : public QuerySolutionNode {
    UnpackTsBucketNode(std::unique_ptr<QuerySolutionNode> child,
                       const timeseries::BucketSpec& spec,
                       std::unique_ptr<MatchExpression> eventFilter,
                       std::unique_ptr<MatchExpression> wholeBucketFilter,
                       bool includeMeta)
        : QuerySolutionNode(std::move(child)),
          bucketSpec(spec),
          eventFilter(std::move(eventFilter)),
          wholeBucketFilter(std::move(wholeBucketFilter)),
          includeMeta(includeMeta) {
        tassert(7969700,
                "Only support unpacking with a statically known set of fields.",
                bucketSpec.behavior() == timeseries::BucketSpec::Behavior::kInclude);
    }

    StageType getType() const override {
        return STAGE_UNPACK_TS_BUCKET;
    }

    void appendToString(str::stream* ss, int indent) const override;

    bool fetched() const override {
        return children[0]->fetched();
    }

    FieldAvailability getFieldAvailability(const std::string& field) const override {
        if (bucketSpec.fieldSet().contains(field)) {
            // The 'bucketSpec' has a statically known set of fields which include the computed meta
            // projections and so, are fully provided.
            return FieldAvailability::kFullyProvided;
        } else {
            return FieldAvailability::kNotProvided;
        }
    }

    bool sortedByDiskLoc() const override {
        return children[0]->sortedByDiskLoc();
    }

    // The inputs to 'UnpackTsBucketNode' are buckets that might be sorted on bucket-level fields
    // such as metaField, timeField or any of the control fields. When unpacking, only sort order on
    // the metaField is preserved (as the field's value is the same for all docs in a bucket).
    // TODO SERVER-83621: Consider checking the provided sort of the child stage and returning the
    // meta field here, if appropriate.
    const ProvidedSortSet& providedSorts() const final {
        return kEmptySet;
    }

    std::unique_ptr<QuerySolutionNode> clone() const final {
        auto copy = std::make_unique<UnpackTsBucketNode>(
            children[0]->clone(),
            bucketSpec,
            eventFilter ? eventFilter->clone() : nullptr,
            wholeBucketFilter ? wholeBucketFilter->clone() : nullptr,
            includeMeta);
        copy->physicalProps = physicalProps;
        return copy;
    }

    bool metadataExhausted() const final {
        return true;
    }

    timeseries::BucketSpec bucketSpec;
    std::unique_ptr<MatchExpression> eventFilter = nullptr;
    std::unique_ptr<MatchExpression> wholeBucketFilter = nullptr;
    bool includeMeta = false;
};

/**
 * Abstract class representing a binary join. This is useful for answering queries with
 * $lookup-$unwind pairs, which is MQL's way of expressing an inner-join.
 * This node also contains field embeddings, allowing the optimizer to represent plans which differ
 * from the syntactic order of a $lookup-$unwind pair but maintain the semantics of the "as" field.
 * The embeddings are what distinguish this operator from a typical relational join operator.
 *
 * For example, the pipeline on collection A:
 *   [{$lookup: {from: "B", localField: "c", foreignField: "c", as: "b"}}, {$unwind: '$b'}]
 * will produce documents like: {<fields of A>, "b": {<fields of B>}}.
 *
 * A plan which uses the syntactic join order will look like:
 * BinaryJoinEmbeddingNode(A.c = B.c)
 *   - leftEmbeddingField = boost::none, rightEmbeddingField = "b"
 *   - Left child: Scan(A)
 *   - Right child: Scan(B)
 *
 * A plan which uses the other order may look like:
 * BinaryJoinEmbeddingNode(A.c = B.c)
 *   - leftEmbeddingField = "b", rightEmbeddingField = boost::none
 *   - Left child: Scan(B)
 *   - Right child: Scan(A)
 *
 * A plan may also have no embeddings! This can happen when, for example, the base collection is on
 * the RHS and a subtree of foreign collections being joined is on the LHS. In this case, neither
 * side of the joins is embedded; instead, this implies that we want to merge the resulting objects
 * on either side.
 */
struct BinaryJoinEmbeddingNode : public QuerySolutionNode {
    BinaryJoinEmbeddingNode(std::unique_ptr<QuerySolutionNode> leftChildArg,
                            std::unique_ptr<QuerySolutionNode> rightChildArg,
                            std::vector<QSNJoinPredicate> joinPredicatesArg,
                            boost::optional<FieldPath> leftEmbeddingFieldArg,
                            boost::optional<FieldPath> rightEmbeddingFieldArg)
        : joinPredicates(std::move(joinPredicatesArg)),
          leftEmbeddingField(std::move(leftEmbeddingFieldArg)),
          rightEmbeddingField(std::move(rightEmbeddingFieldArg)) {
        children.push_back(std::move(leftChildArg));
        children.push_back(std::move(rightChildArg));
    }

    bool fetched() const override {
        // This is used query planner/ analysis (not relevant), but does come up during SBE
        // stage-building.
        tassert(11083900,
                "BinaryJoinEmbeddingNode must have exactly 2 children",
                children.size() == 2 && children[0] && children[1]);
        // Similar to other stages, we would only consider this stage to be 'fetched' if its
        // children are.
        return children[0]->fetched() && children[1]->fetched();
    }

    FieldAvailability getFieldAvailability(const std::string& field) const override {
        // This is only used (currently) to determine if we need to fetch before shard-fltering.
        // For now, this node will only be generated for unsharded collections.
        return FieldAvailability::kNotProvided;
    }

    bool sortedByDiskLoc() const override {
        // This is only used when generating index intersection plans for a $match in query planner
        // analysis, so is not relevant.
        return false;
    }

    const ProvidedSortSet& providedSorts() const final {
        // This is used in query planning/analysis (we won't pass through that logic after this node
        // is created) and for stage-building a FETCH stage, so not relevant.
        return kEmptySet;
    }

    void appendToString(str::stream* ss, int indent) const override;

    void hash(absl::HashState h) const override {
        h = absl::HashState::combine(
            std::move(h), leftEmbeddingField, rightEmbeddingField, joinPredicates);
        QuerySolutionNode::hash(std::move(h));
    }

    // Set of join predicates that this node satisfies.
    std::vector<QSNJoinPredicate> joinPredicates;

    // String representing the field under which the left/right results will be nested under. If one
    // is boost::none, then the results from the corresponding child will be embedded in top-level
    // fields. These fields allow us to reorder $lookup-$unwind pairs while maintaining the
    // semantics of the $lookup "as" field.
    boost::optional<FieldPath> leftEmbeddingField;
    boost::optional<FieldPath> rightEmbeddingField;

    // Join graph node IDs of the left/right children that are single collection access paths. Only
    // set for detailed join explain.
    boost::optional<size_t> leftJoinNodeId;
    boost::optional<size_t> rightJoinNodeId;
};

/**
 * Represents a hash join where the outer side is built into a hash table using the equi-join
 * values as a compound key and the inner side probes it. Returns documents respecting the specified
 * field embeddings.
 */
struct HashJoinEmbeddingNode : public BinaryJoinEmbeddingNode {
    HashJoinEmbeddingNode(std::unique_ptr<QuerySolutionNode> leftChildArg,
                          std::unique_ptr<QuerySolutionNode> rightChildArg,
                          std::vector<QSNJoinPredicate> joinPredicatesArg,
                          boost::optional<FieldPath> leftEmbeddingFieldArg,
                          boost::optional<FieldPath> rightEmbeddingFieldArg);

    StageType getType() const override {
        return STAGE_HASH_JOIN_EMBEDDING_NODE;
    }

    void appendToString(str::stream* ss, int indent) const override;
    std::unique_ptr<QuerySolutionNode> clone() const override;
};

/**
 * Represents a nested loop join which respects the specified field embeddings and applies the join
 * predicates. Plans of this shape will look like:
 * NestedLoopJoinEmbeddingNode(A.c = B.c)
 *   - Access path on A
 *   - CollScan(B)
 */
struct NestedLoopJoinEmbeddingNode : public BinaryJoinEmbeddingNode {
    // Inherit the constructor from BinaryJoinEmbeddingNode
    using BinaryJoinEmbeddingNode::BinaryJoinEmbeddingNode;

    StageType getType() const override {
        return STAGE_NESTED_LOOP_JOIN_EMBEDDING_NODE;
    }

    void appendToString(str::stream* ss, int indent) const override;
    std::unique_ptr<QuerySolutionNode> clone() const override;
};

/**
 * Represents an indexed nested loop join which respects the specfied field embeddings. The inner
 * side is expected to be an 'IndexProbeNode' which constructs index bounds and performs a lookup on
 * an index over the fields in the join predicates.
 */
struct IndexedNestedLoopJoinEmbeddingNode : public BinaryJoinEmbeddingNode {
    IndexedNestedLoopJoinEmbeddingNode(std::unique_ptr<QuerySolutionNode> leftChildArg,
                                       std::unique_ptr<QuerySolutionNode> rightChildArg,
                                       std::vector<QSNJoinPredicate> joinPredicatesArg,
                                       std::vector<QSNJoinPredicate> probePredicatesArg,
                                       boost::optional<FieldPath> leftEmbeddingFieldArg,
                                       boost::optional<FieldPath> rightEmbeddingFieldArg);

    StageType getType() const override {
        return STAGE_INDEXED_NESTED_LOOP_JOIN_EMBEDDING_NODE;
    }

    void appendToString(str::stream* ss, int indent) const override;
    std::unique_ptr<QuerySolutionNode> clone() const override;

    void hash(absl::HashState h) const override {
        h = absl::HashState::combine(std::move(h), probePredicates);
        BinaryJoinEmbeddingNode::hash(std::move(h));
    }

    // Identifies predicates used for probing the index. The fields referenced on the RHS are not
    // aliased, i.e. they should match fields provided by the index.
    std::vector<QSNJoinPredicate> probePredicates;
};

/**
 * Represents the inner side of an indexed nested loop join. The outer side will produce index keys
 * and for each one, this node will construct index bounds corresponding to the join predicates and
 * use the index to produce the corresponding documents.
 */
struct IndexProbeNode : public QuerySolutionNode {
    IndexProbeNode(NamespaceString, IndexEntry);

    bool fetched() const override {
        return false;
    }

    FieldAvailability getFieldAvailability(const std::string& field) const override {
        return FieldAvailability::kNotProvided;
    }

    bool sortedByDiskLoc() const override {
        return false;
    }

    const ProvidedSortSet& providedSorts() const final {
        return kEmptySet;
    }

    void appendToString(str::stream* ss, int indent) const override;
    std::unique_ptr<QuerySolutionNode> clone() const override;

    StageType getType() const override {
        return STAGE_INDEX_PROBE_NODE;
    }

    void hash(absl::HashState h) const override {
        h = absl::HashState::combine(
            std::move(h), index.identifier.catalogName, index.identifier.disambiguator);
        QuerySolutionNode::hash(std::move(h));
    }

    NamespaceString nss;
    IndexEntry index;
};

/**
 * Returns the address of the 'residualFilter' member if 'node' is a $geoNear node, otherwise
 * nullptr.
 */
std::unique_ptr<MatchExpression>* getGeoNearDocFilter(QuerySolutionNode& node);

/**
 * Moves rows between workers based on the input routing strategy. This is the only node in a
 * QuerySolution tree that crosses a parallelism boundary.
 */
struct ExchangeNode : public QuerySolutionNode {
    ExchangeNode(std::unique_ptr<QuerySolutionNode> child, ExchangeRouting routing)
        : QuerySolutionNode(std::move(child)), routing(std::move(routing)) {
        // The routing determines the output distribution, so keep the two consistent from the
        // start.
        setDistribution(toOutputDistribution(this->routing));
    }

    ExchangeNode(const ExchangeNode& other);

    StageType getType() const override {
        return STAGE_EXCHANGE;
    }

    ParallelEligibility parallelEligibility() const override {
        return ParallelEligibility::kParallelizable;
    }

    void appendToString(str::stream* ss, int indent) const override;

    bool fetched() const override {
        // An exchange only moves rows between workers; it never touches the record itself, so
        // whatever the child guarantees about its data still holds above the exchange.
        return children[0]->fetched();
    }

    FieldAvailability getFieldAvailability(const std::string& field) const override {
        return children[0]->getFieldAvailability(field);
    }

    bool sortedByDiskLoc() const override {
        // Asks whether output order matches on-disk order. Once rows have crossed a worker boundary
        // that correspondence is gone, regardless of sortPreserving.
        return false;
    }

    const ProvidedSortSet& providedSorts() const override {
        // A gather preserves the common input order only if it was built as a sort-preserving
        // merge. Repartition and other routing types destroy the ordering.
        const auto* gather = std::get_if<ExchangeRouting::Gather>(&routing.mode);
        return (gather && gather->sortPreserving) ? children[0]->providedSorts() : kEmptySet;
    }

    std::unique_ptr<QuerySolutionNode> clone() const final;

    bool isGather() const {
        return std::holds_alternative<ExchangeRouting::Gather>(routing.mode);
    }

    ExchangeRouting routing;
};

}  // namespace mongo
