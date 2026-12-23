// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/optimizer/cost_based_ranker/cardinality_estimator.h"

#include "mongo/db/exec/sbe/values/bson.h"
#include "mongo/db/matcher/expression_array.h"
#include "mongo/db/query/compiler/ce/histogram/histogram_estimator.h"
#include "mongo/db/query/compiler/ce/sampling/ce_index_keystring_support.h"
#include "mongo/db/query/compiler/optimizer/cost_based_ranker/cbr_rewrites.h"
#include "mongo/db/query/compiler/optimizer/cost_based_ranker/estimates.h"
#include "mongo/db/query/compiler/optimizer/cost_based_ranker/heuristic_estimator.h"
#include "mongo/db/query/compiler/optimizer/index_bounds_builder/index_bounds_builder.h"
#include "mongo/db/query/compiler/physical_model/query_solution/stage_types.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/query/query_optimization_knobs_gen.h"
#include "mongo/logv2/log.h"
#include "mongo/util/scopeguard.h"

#include <algorithm>
#include <string_view>

#include <absl/container/flat_hash_map.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQueryCE

namespace mongo::cost_based_ranker {

namespace {
/**
 * Returns the total number of intervals across all OILs in 'bounds'.
 * Each oil.intervals.size() is O(1), so this is O(number of index fields).
 */
size_t totalIntervalCount(const IndexBounds& bounds) {
    size_t total = 0;
    for (const auto& oil : bounds.fields) {
        total += oil.intervals.size();
    }
    return total;
}


/**
 * Returns true for stages whose presence in a plan disables the zero-CE fallback to the
 * multi-planner for every index scan below them, because the multi-planner ranks such plans worse
 * than CBR:
 * - a blocking sort: CBR costs the sort, while the multi-planner may exhaust its works budget
 *   without results and break the tie with heuristics;
 * - index intersection;
 * - an OR (index union): the multi-planner favors the plan whose left-most branch is the most
 *   productive, which is not necessarily the best plan. A query whose root is an $or is subplanned
 *   and never reaches CBR as a whole, so any OR here is non-top-level.
 */
bool disablesZeroCEFallback(StageType type) {
    switch (type) {
        case STAGE_SORT_DEFAULT:
        case STAGE_SORT_SIMPLE:
        case STAGE_SORT_MERGE:
        case STAGE_AND_HASH:
        case STAGE_AND_SORTED:
        case STAGE_OR:
            return true;
        default:
            return false;
    }
}

}  // namespace

CardinalityEstimator::CardinalityEstimator(const CollectionInfo& collInfo,
                                           const ce::SamplingEstimator* samplingEstimator,
                                           EstimateMap& qsnEstimates,
                                           QueryCBRCEModeEnum rankerMode,
                                           IncrementalFeatureRolloutContext& ifrContext,
                                           bool considerZeroCESampledIXScanNonEstimable,
                                           const ce::FieldStatsEstimator* fieldStatsEstimator)
    : _collCard{CardinalityEstimate{CardinalityType{collInfo.collStats->getCardinality()},
                                    EstimationSource::Metadata}},
      _inputCard{_collCard},
      _collInfo(collInfo),
      _samplingEstimator(samplingEstimator),
      _fieldStatsEstimator(fieldStatsEstimator),
      _qsnEstimates{qsnEstimates},
      _ceMode(rankerMode),
      _considerZeroCESampledIXScanNonEstimable(considerZeroCESampledIXScanNonEstimable),
      _ifrContext(ifrContext) {
    if (_ceMode == QueryCBRCEModeEnum::kSamplingCE) {
        tassert(9746501,
                "samplingEstimator cannot be null when CBRCEMode is samplingCE",
                _samplingEstimator != nullptr);
        // Sampling CE uses the sampler's cardinality as the collection baseline.
        _collCard = _samplingEstimator->getCollCard();
        _inputCard = _collCard;
    }
    tassert(13817406,
            "fieldStatsEstimator must be set if and only if CBRCEMode is mcvNdvCE",
            (_ceMode == QueryCBRCEModeEnum::kMcvNdvCE) == (_fieldStatsEstimator != nullptr));
    for (auto&& indexEntry : _collInfo.indexes) {
        for (auto&& indexedPath : indexEntry.keyPattern) {
            auto path = indexedPath.fieldNameStringData();
            if (indexEntry.pathHasMultikeyComponent(path)) {
                _multikeyPaths.insert(path);
            } else {
                _nonMultikeyPaths.insert(path);
            }
        }
    }
}

CEResult CardinalityEstimator::estimatePlan(const QuerySolution& plan) {
    // Restore initial state so that the estimator can be reused for multiple plans.
    _inputCard = _collCard;
    _conjSels.clear();

    auto ceRes = estimate(plan.root());
    if (!ceRes.isOK()) {
        return ceRes;
    }

    // Replace zero-valued approximate CEs with inferred non-zero values. This runs after
    // the full estimation walk (including propagateLimit from estimate(LimitNode)) has
    // completed, so the zero-guard in propagateLimit still sees the raw estimates.
    clampZeroEstimates();

    // Return the possibly-clamped root estimate.
    return _qsnEstimates.at(plan.root())->outCE;
}

CEResult CardinalityEstimator::estimateFilter(const MatchExpression* filter) {
    // Restore initial state so the estimator can be reused across filters/plans.
    _inputCard = _collCard;
    _conjSels.clear();

    auto ceRes = estimate(filter, /*isFilterRoot=*/true);
    if (!ceRes.isOK()) {
        return ceRes;
    }
    // A stanalone filter returns directly and never populates _qsnEstimates, so
    // clampZeroEstimates() (which walks that map) would not see it. Apply the same policy to the
    // scalar result here.
    return clampZeroEstimate(ceRes.getValue());
}

CardinalityEstimate CardinalityEstimator::clampZeroEstimate(CardinalityEstimate ce) {
    if (ce != zeroCE) {
        return ce;
    }
    switch (ce.source()) {
        case EstimationSource::Sampling:
        case EstimationSource::Histogram:
        case EstimationSource::McvNdv:
        case EstimationSource::Heuristics:
        case EstimationSource::Mixed:
            return CardinalityEstimate{CardinalityType{kMinCE}, ce.source()};
        case EstimationSource::Metadata:
        case EstimationSource::Code:
        // A HyperLogLog sketch only estimates zero when it has seen no values.
        case EstimationSource::HyperLogLog:
            return ce;
        case EstimationSource::Unknown:
            tasserted(12307002, "Encountered a CE with unknown source during clamping");
    }
    MONGO_UNREACHABLE;
}

void CardinalityEstimator::clampZeroEstimates() {
    for (auto& [node, est] : _qsnEstimates) {
        if (est->inCE) {
            est->inCE = clampZeroEstimate(*est->inCE);
        }
        est->outCE = clampZeroEstimate(est->outCE);
    }
}

CEResult CardinalityEstimator::estimate(const QuerySolutionNode* node) {
    StageType nodeType = node->getType();
    CEResult ceRes(ErrorCodes::CEFailure, "Unable to estimate expression");
    bool isConjunctionBreaker = false;

    if (isNodeUnsupportedByCBR(nodeType)) {
        // These stages will fallback to multiplanning.
        return Status(ErrorCodes::UnsupportedCbrNode, "encountered unsupported stages");
    } else if (isNodeUnexpectedByCBR(nodeType)) {
        // These stages should never reach the cardinality estimator.
        tasserted(9902301,
                  str::stream{} << "Encountered " << nodeType
                                << " stage in CardinalityEstimator which should be unreachable");
    }

    // Index scans below a node that disables the zero-CE fallback are estimated as if the caller
    // had asked for zero estimates to be costed; the flag is restored once the subtree is done.
    const bool considerZeroCENonEstimable = _considerZeroCESampledIXScanNonEstimable;
    if (disablesZeroCEFallback(nodeType)) {
        _considerZeroCESampledIXScanNonEstimable = false;
    }
    ScopeGuard restoreZeroCEFlag(
        [&] { _considerZeroCESampledIXScanNonEstimable = considerZeroCENonEstimable; });

    switch (nodeType) {
        case STAGE_COLLSCAN:
            ceRes = estimate(static_cast<const CollectionScanNode*>(node));
            break;
        case STAGE_VIRTUAL_SCAN:
            ceRes = estimate(static_cast<const VirtualScanNode*>(node));
            break;
        case STAGE_IXSCAN:
            ceRes = estimate(static_cast<const IndexScanNode*>(node));
            break;
        case STAGE_FETCH:
            ceRes = estimate(static_cast<const FetchNode*>(node));
            break;
        case STAGE_AND_HASH:
            ceRes = indexIntersectionCard(static_cast<const AndHashNode*>(node));
            break;
        case STAGE_AND_SORTED:
            ceRes = indexIntersectionCard(static_cast<const AndSortedNode*>(node));
            break;
        case STAGE_OR:
            // Notice that this is not a conjunction breaker because the result can be combined with
            // the parent's node estimates. Thus indexUnionCard is responsible for replacing the
            // selectivities of the union's children with the selectivity of the union as a whole.
            ceRes = indexUnionCard(static_cast<const OrNode*>(node));
            break;
        case STAGE_SORT_MERGE:
            // See comment for STAGE_OR.
            ceRes = indexUnionCard(static_cast<const MergeSortNode*>(node));
            break;
        case STAGE_SORT_DEFAULT:
        case STAGE_SORT_SIMPLE: {
            const SortNode* sortNode = static_cast<const SortNode*>(node);
            ceRes = estimate(sortNode);
            if (sortNode->limit > 0) {
                // If there is no limit, this node is just a sort and doesn't affect cardinality.
                isConjunctionBreaker = true;
            }
            break;
        }
        case STAGE_PROJECTION_DEFAULT:
        case STAGE_PROJECTION_COVERED:
        case STAGE_PROJECTION_SIMPLE:
        case STAGE_SHARDING_FILTER: {
            ceRes = passThroughNodeCard(node);
            break;
        }
        case STAGE_EOF: {
            _qsnEstimates[node] = std::make_unique<QSNEstimate>(zeroCE, zeroCE);
            return zeroCE;
        }
        case STAGE_LIMIT:
            ceRes = estimate(static_cast<const LimitNode*>(node));
            isConjunctionBreaker = true;
            break;
        case STAGE_SKIP:
            ceRes = estimate(static_cast<const SkipNode*>(node));
            isConjunctionBreaker = true;
            break;
        default:
            // We should have returned earlier in this function if we encountered an
            // unsupported/unexpected node.
            MONGO_UNREACHABLE_TASSERT(12039701);
    }

    if (!ceRes.isOK()) {
        return ceRes;
    }
    if (isConjunctionBreaker) {
        popSelectivities();
        _inputCard = ceRes.getValue();
    }
    return ceRes;
}

/**
 * Check if a leaf expression can possibly be used to generate an interval against a B-tree index.
 * This function checks for exactly the same expression types as _translatePredicate which is
 * called from IndexBoundsBuilder::translateAndIntersect via
 * CardinalityEstimator::estimateConjWithHistogram().
 *
 * This check cannot determine if the resulting interval will be exact or not. In order to establish
 * this, one needs to actually create the interval and check the result. Any other solution that
 * repeats the logic of interval generation would be complex, unreliable and error-prone.
 */
bool isSargableLeaf(const MatchExpression* node) {
    switch (node->matchType()) {
        case MatchExpression::EQ:
        case MatchExpression::LT:
        case MatchExpression::LTE:
        case MatchExpression::GT:
        case MatchExpression::GTE:
        case MatchExpression::INTERNAL_EXPR_EQ:
        case MatchExpression::INTERNAL_EXPR_GT:
        case MatchExpression::INTERNAL_EXPR_GTE:
        case MatchExpression::INTERNAL_EXPR_LT:
        case MatchExpression::INTERNAL_EXPR_LTE:
            return static_cast<const ComparisonMatchExpression*>(node)->getData().type() !=
                BSONType::array;
        case MatchExpression::MATCH_IN:
            return !static_cast<const InMatchExpression*>(node)->hasArray();
        case MatchExpression::EXISTS:
        case MatchExpression::MOD:
        case MatchExpression::REGEX:
        case MatchExpression::TYPE_OPERATOR:
            return true;
        default:
            return false;
    }
}

/**
 * Check if an arbitrary expression can possibly be used to generate an interval.
 *
 * This check is cheap but incomplete, and may return false positives. A much more complete check
 * can be done by reusing QueryPlannerIXSelect::rateIndices() or even
 * QueryPlannerIXSelect::logicalNodeMayBeSupportedByAnIndex()
 */
bool isSargableExpr(const MatchExpression* node) {
    if (isSargableLeaf(node)) {
        return true;
    }
    auto nodeType = node->matchType();
    if (nodeType == MatchExpression::NOT) {
        const auto child = node->getChild(0);
        return isSargableLeaf(child);
    }
    if (nodeType == MatchExpression::MatchExpression::ELEM_MATCH_VALUE) {
        bool isSargable = true;
        for (size_t i = 0; i < node->numChildren(); ++i) {
            isSargable &= isSargableLeaf(node->getChild(i));
        }
        return isSargable;
    }
    return false;
}

std::string_view CardinalityEstimator::getPath(const MatchExpression* node) {
    if (node->matchType() == MatchExpression::NOT) {
        return getPath(node->getChild(0));
    } else if (!_elemMatchPathStack.empty()) {
        return _elemMatchPathStack.top();
    }
    return node->path();
}

CEResult CardinalityEstimator::estimate(const MatchExpression* node, const bool isFilterRoot) {
    if (isFilterRoot && _ceMode == QueryCBRCEModeEnum::kSamplingCE) {
        if (node->isTriviallyTrue()) {
            // Every document matches, so there is no need to consult the sample.
            return _inputCard;
        }

        // Sample the entire filter and scale it to the child's input cardinality.
        // The sampling estimator returns cardinality estimates scaled to the collection
        // cardinality, however this MatchExpression maybe appear in the context of a plan fragment
        // which child's cardinality is not that of the original collection (e.g. Fetch above an
        // index union). In this case, the collection cardinality and input cardinality differ and
        // we need to scale our estimate accordingly.
        const auto ce = _ceCache.getOrCompute(
            node, [&] { return _samplingEstimator->estimateCardinality(node); });
        auto sel = ce / _collCard;
        _conjSels.emplace_back(sel);
        return sel * _inputCard;
    }

    CEResult ceRes(ErrorCodes::CEFailure, "Unable to estimate expression");

    /**
     * Under mcvNdvCE, rankPlans() has checked FieldStatsEstimator::canEstimate() on the whole
     * filter, so every non-AND node is an equality leaf.
     */
    if (_ceMode == QueryCBRCEModeEnum::kMcvNdvCE && node->matchType() != MatchExpression::AND) {
        const auto sel = _elemMatchPathStack.empty()
            ? _fieldStatsEstimator->tryEstimateSelectivity(node)
            : boost::none;
        if (!sel) {
            return Status(ErrorCodes::UnsupportedCbrNode,
                          str::stream()
                              << "mcvNdvCE cannot estimate expression " << node->debugString());
        }
        ceRes = CEResult(exactMin(*sel * _inputCard, _inputCard));
        if (isFilterRoot) {
            _conjSels.emplace_back(ceRes.getValue() / _inputCard);
        }
        return ceRes;
    }

    bool useHistogram = _ceMode == QueryCBRCEModeEnum::kHistogramCE;

    /**
     * Sargable expressions are those that can be transformed into intervals. They can be estimated
     * via histogram-CE if this mode is set, and if there are suitable histograms. Most of these
     * expressions are leaves (have 0-children), but there are few non-leaves that can be estimated
     * as well (e.g. NOT).
     */
    if (useHistogram && isSargableExpr(node)) {
        ceRes = estimateConjWithHistogram(getPath(node), {node});
        if (!ceRes.isOK()) {
            return ceRes;
        }
    }

    /**
     * Estimate via heuristic CE any leaf match expression. Notice that there are other such nodes
     * besides LeafMatchExpression subclasses. Heuristic CE doesn't estimate non-leaf nodes. This
     * is done by the switch statement below.
     */
    bool useHeuristic = _ceMode == QueryCBRCEModeEnum::kHeuristicCE;
    if (useHeuristic && heuristicIsEstimable(node)) {
        tassert(9902901, "CE reestimation not allowed", !ceRes.isOK());
        const SelectivityEstimate sel = heuristicLeafMatchExpressionSel(node, _inputCard);
        ceRes = CEResult(sel * _inputCard);
    }

    if (ceRes.isOK()) {
        if (isFilterRoot) {
            // Add this node's selectivity to the _conjSels so that it can be combined with parent
            // nodes. For a detailed explanation see the comment to addRootNodeSel().
            _conjSels.emplace_back(ceRes.getValue() / _inputCard);
        }
        return ceRes;
    }

    switch (node->matchType()) {
        case MatchExpression::NOT:
            ceRes = estimate(static_cast<const NotMatchExpression*>(node), isFilterRoot);
            break;
        case MatchExpression::AND:
            ceRes = estimate(static_cast<const AndMatchExpression*>(node));
            break;
        case MatchExpression::OR:
            ceRes = estimate(static_cast<const OrMatchExpression*>(node), isFilterRoot);
            break;
        case MatchExpression::NOR:
            ceRes = estimate(static_cast<const NorMatchExpression*>(node), isFilterRoot);
            break;
        case MatchExpression::ELEM_MATCH_VALUE:
            ceRes = estimate(static_cast<const ElemMatchValueMatchExpression*>(node), isFilterRoot);
            break;
        case MatchExpression::ELEM_MATCH_OBJECT:
            // TODO SERVER-100293
            return Status(ErrorCodes::UnsupportedCbrNode, "elemMatchObject not supported");
        case MatchExpression::INTERNAL_SCHEMA_XOR:
            ceRes =
                estimate(static_cast<const InternalSchemaXorMatchExpression*>(node), isFilterRoot);
            break;
        case MatchExpression::INTERNAL_SCHEMA_ALL_ELEM_MATCH_FROM_INDEX:
            ceRes = estimate(
                static_cast<const InternalSchemaAllElemMatchFromIndexMatchExpression*>(node),
                isFilterRoot);
            break;
        case MatchExpression::INTERNAL_SCHEMA_COND:
            ceRes =
                estimate(static_cast<const InternalSchemaCondMatchExpression*>(node), isFilterRoot);
            break;
        case MatchExpression::INTERNAL_SCHEMA_MATCH_ARRAY_INDEX:
            ceRes = estimate(static_cast<const InternalSchemaMatchArrayIndexMatchExpression*>(node),
                             isFilterRoot);
            break;
        case MatchExpression::INTERNAL_SCHEMA_OBJECT_MATCH:
            ceRes = estimate(static_cast<const InternalSchemaObjectMatchExpression*>(node),
                             isFilterRoot);
            break;
        case MatchExpression::INTERNAL_SCHEMA_ALLOWED_PROPERTIES:
            ceRes =
                estimate(static_cast<const InternalSchemaAllowedPropertiesMatchExpression*>(node));
            break;
        default:
            // CBR does not know how to estimate this match expression type. Fall back to
            // multi-planning.
            return Status(ErrorCodes::UnsupportedCbrNode,
                          str::stream() << "unsupported match expression type "
                                        << static_cast<int>(node->matchType())
                                        << " for CBR CE mode " << idlSerialize(_ceMode));
    }

    return ceRes;
}

/*
 * QuerySolutionNodes
 */
CEResult CardinalityEstimator::estimate(const CollectionScanNode* node) {
    if (node->isClustered) {
        // Fallback to multiplanning
        return Status(ErrorCodes::UnsupportedCbrNode, "clustered scan unsupported");
    }
    return scanCard(node, _inputCard);
}

CEResult CardinalityEstimator::estimate(const VirtualScanNode* node) {
    CardinalityEstimate virtualCollCard{CardinalityType{(double)node->docs.size()},
                                        EstimationSource::Code};
    return scanCard(node, virtualCollCard);
}

CEResult CardinalityEstimator::scanCard(const QuerySolutionNode* node,
                                        const CardinalityEstimate& card) {
    QSNEstimate est;
    est.inCE = card;

    if (_inputCard == zeroCE) {
        est.outCE = _inputCard;
        _qsnEstimates.emplace(node, std::make_unique<QSNEstimate>(std::move(est)));
        return _inputCard;
    }

    if (const MatchExpression* filter = node->filter.get()) {
        auto ceRes = estimate(filter, true);
        if (!ceRes.isOK()) {
            return ceRes;
        }
        est.outCE = ceRes.getValue();
    } else {
        est.outCE = card;
    }
    CardinalityEstimate outCE{est.outCE};
    _qsnEstimates.emplace(node, std::make_unique<QSNEstimate>(std::move(est)));

    return outCE;
}

bool isIndexScanSupported(const IndexScanNode& node,
                          QueryCBRCEModeEnum ceMode,
                          IncrementalFeatureRolloutContext& ifrContext) {
    const auto& indexEntry = node.index;
    const bool isSparse = indexEntry.sparse && indexEntry.type != IndexType::INDEX_WILDCARD;
    if (isSparse ||
        (indexEntry.filterExpr != nullptr &&
         (ceMode != QueryCBRCEModeEnum::kSamplingCE ||
          !ifrContext.getSavedFlagValue(feature_flags::gFeatureFlagSamplingCEPartialIndexes))) ||
        indexEntry.version != IndexDescriptor::IndexVersion::kV2) {
        return false;
    }

    const bool isKeystringEstimated = ce::requiresKeystringEstimation(&indexEntry);
    if (!isKeystringEstimated) {
        return indexEntry.type == IndexType::INDEX_BTREE;
    }

    const bool isBtreeFamily = indexEntry.type == IndexType::INDEX_BTREE ||
        indexEntry.type == IndexType::INDEX_HASHED || indexEntry.type == IndexType::INDEX_WILDCARD;
    if (!isBtreeFamily) {
        return false;
    }

    const bool keystringEstimationEnabled =
        ifrContext.getSavedFlagValue(feature_flags::gFeatureFlagSamplingCEKeystringEstimation);
    // Only samplingCE supports indices that require keystring estimation.
    return keystringEstimationEnabled && ceMode == QueryCBRCEModeEnum::kSamplingCE;
}

bool hasOnlyPointPredicates(const IndexBounds* node) {
    for (auto&& oil : node->fields) {
        if (!oil.isPoint()) {
            return false;
        }
    }
    return true;
}

OrderedIntervalList makeOpenOil(std::string fieldName) {
    OrderedIntervalList out;
    BSONObjBuilder bob;
    bob.appendMinKey("");
    bob.appendMaxKey("");
    out.name = std::move(fieldName);
    out.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        bob.obj(), BoundInclusion::kIncludeBothStartAndEndKeys));
    return out;
}

/**
 * Struct modelling the return type of calculating the equality prefix of index bounds.
 * This stores the pointer to the resulting IndexBounds and whether the bounds contain an equality
 * prefix.
 */
struct EqualityPrefix {
    std::unique_ptr<IndexBounds> eqPrefixPtr;
    bool isEqPrefix;
};

/**
 * This function computes the IndexBounds prefix that requires one seek by the index.
 * The resulting bounds could contain a set of point queries followed by a range query, or a single
 * range query.
 */
EqualityPrefix equalityPrefix(const IndexBounds* node) {
    auto eqPrefix = std::make_unique<IndexBounds>();
    bool isEqPrefix = true;
    for (auto&& oil : node->fields) {
        if (isEqPrefix) {
            eqPrefix->fields.push_back(oil);
            isEqPrefix = isEqPrefix && oil.isPoint();
        } else {
            eqPrefix->fields.push_back(makeOpenOil(oil.name));
        }
    }
    return EqualityPrefix{std::move(eqPrefix), isEqPrefix};
}

CEResult CardinalityEstimator::estimateIndexSeeks(const IndexBounds& bounds,
                                                  const IndexEntry& indexEntry) {
    auto oils = bounds.fields;

    double seekEstimate = 1;

    /*
     * For some example set of bounds:
     *
     * a: [[0, 9]], b: [[0, 9]], c: [[0, 9]], d: [[0, 9], [100, 200]]
     *
     * An index will seek once initially to {a:0, b:0, c:0, d:0}, and will read
     * keys until one which falls outside the current intervals is encountered.
     *
     * As indexes are sorted lexicographically, assuming for simplicity documents exist inside and
     * outside every interval, the pattern of seeks will follow:
     *
     * {a:0, b:0, c:0, d:0}
     * {a:0, b:0, c:0, d:100}
     * {a:0, b:0, c:1, d:0}
     * {a:0, b:0, c:1, d:100}
     * {a:0, b:0, c:2, d:0}
     * {a:0, b:0, c:2, d:100}
     * ...
     * {a:0, b:1, c:0, d:0}
     * ... etc
     *
     * The *worst case* seek count would be:
     *
     * NDV(a) * NDV(b) * NDV(c) * NumIntervals(d)
     *
     * However, in reality, some combinations of (a, b, c) may not exist in the dataset.
     *
     * In reality, the scan only needs to seek once per interval of d, per unique value of the
     * prefix (a, b, c).
     *
     * Given the sample, we have the information to find a better estimate for the seeks required,
     * by combining the NDV estimations. The above example changes to:
     *
     *  NDV((a, b, c)) * NumIntervals(d)
     *
     * This is a closer reflection of the underlying scan, and is less of a pessimisation.
     *
     * *TRAILING FULLY OPEN INTERVALS*
     *
     * If trailing fields have interval [MinKey, MaxKey], a document will never be seen which does
     * not match this, so those fields don't directly cause additional seeks - the index scan can
     * continue reading and will fall into the next value of the _preceding_ field.
     *
     * a: [[0, 9]], b: [[0, 9], [100, 200]], c: [[MinKey, MaxKey]], d: [[MinKey, MaxKey]]
     *
     * will seek
     *
     * {a:0, b:0, c:MinKey, d:MinKey}
     * {a:0, b:100, c:MinKey, d:MinKey}
     * {a:1, b:0, c:MinKey, d:MinKey}
     * {a:1, b:100, c:MinKey, d:MinKey}
     * {a:2, b:0, c:MinKey, d:MinKey}
     * {a:2, b:100, c:MinKey, d:MinKey}
     *
     * Note that now b does not need to seek for every *distinct* value, just for every *interval*.
     *
     * The seek *count* will be equivalent to that of a scan over a shorter index with just the
     * preceding fields.
     *
     * * NDV(a) * NumIntervals(b) * 1 * 1
     *
     * *POINT INTERVALS*
     *
     * A point interval has NDV=1 and does not multiply the seek count. Leading point intervals
     * (before the first non-point interval) are still included in the NDV computation, because they
     * restrict which keys the scan can reach:
     *
     * a: [[0, 0]], b: [[0, 9]], c: [[0, 0]]
     *
     *  NDV((a, b)) * NumIntervals(c), with the sample filtered by a: [[0, 0]] && b: [[0, 9]]
     *
     * Point intervals after the first non-point interval are removed from the NDV computation: the
     * scan still seeks for every distinct value of the preceding non-point fields, whether or not
     * the later points match. This can overestimate when the point is selective and is followed by
     * another non-point field, but never underestimates the seeks on the preceding fields.
     *
     * a: [[0, 9]], b: [[0, 0]], c: [[0, 0]]
     *
     *  NDV(a) * NumIntervals(c)
     */

    // An empty OIL means no index keys can match; there will be no key for the ixscan to seek to.
    if (std::any_of(oils.begin(), oils.end(), [](const OrderedIntervalList& oil) {
            return oil.intervals.empty();
        })) {
        return zeroCE;
    }

    // Trailing fully open intervals do not change the number of seeks - a cursor will only need
    // to seek after encountering a key which does not match the current bounds.
    while (!oils.empty() && oils.back().isFullyOpen()) {
        oils.pop_back();
    }

    if (!oils.empty()) {
        // This is the last (rightmost) field with a non-fully-open interval.
        // A single seek will be required per interval for this field.
        seekEstimate *= oils.back().intervals.size();
        oils.pop_back();
    }

    // Detect the first non-point OIL, keep leading point OILs and remove trailing point OILs.
    auto isPoint = [](const OrderedIntervalList& oil) {
        return oil.isPoint();
    };
    auto firstNonPoint = std::find_if_not(oils.begin(), oils.end(), isPoint);
    // If all remaining OILs are point intervals (or 'oils' is empty), the NDV is at most 1 and we
    // can skip the calculation.
    if (firstNonPoint == oils.end()) {
        return CardinalityEstimate{CardinalityType{seekEstimate}, EstimationSource::Sampling};
    }

    // Leading point OILs are kept in the NDV computation: although they do not multiply the seek
    // count, they restrict which keys the scan can reach. Point OILs after the first non-point OIL
    // are removed: the scan still seeks for every distinct value of the preceding non-point fields,
    // whether or not the later point intervals match.
    oils.erase(std::remove_if(firstNonPoint, oils.end(), isPoint), oils.end());

    std::vector<ce::FieldPathAndEqSemantics> fieldAndEqs;
    for (const auto& oil : oils) {
        // For index bounds, using the default null == missing semantics is fine.
        fieldAndEqs.emplace_back(oil.name);
    }
    auto oilSpan = std::span<const OrderedIntervalList>(oils);

    CardinalityEstimate ndv = _samplingEstimator->estimateNDV(fieldAndEqs, oilSpan, &indexEntry);

    ndv = exactMax(oneCE, ndv);
    seekEstimate *= ndv.toDouble();

    tassert(10061109, "IndexBounds should always have >=1 seek estimate", seekEstimate >= 1.0);

    auto seekCE = CardinalityEstimate{CardinalityType{seekEstimate}, EstimationSource::Sampling};
    return seekCE;
}

CEResult CardinalityEstimator::estimate(const IndexScanNode* node) {
    if (!isIndexScanSupported(*node, _ceMode, _ifrContext)) {
        // Fallback to multiplanning
        return Status(ErrorCodes::UnsupportedCbrNode,
                      str::stream{} << "encountered unsupported index scan: "
                                    << node->index.toString());
    }

    try {
        return estimateIXScanNode(node);
    } catch (const ce::KeystringExtractionException& ex) {
        return Status(ErrorCodes::UnsupportedCbrNode,
                      str::stream{} << "key extraction failed: " << ex.toStatus().reason());
    }
}

CEResult CardinalityEstimator::estimateIXScanNode(const IndexScanNode* node) {
    QSNEstimate est;

    if (_inputCard == zeroCE ||
        // TODO SERVER-96816: Implement support for estimation of simple ranges
        (!node->index.multikey && !node->index.filterExpr && !node->filter &&
         !node->bounds.isSimpleRange && node->bounds.isUnbounded() &&
         node->index.type != IndexType::INDEX_WILDCARD)) {
        est.inCE = _inputCard;
        est.outCE = _inputCard;
        _qsnEstimates.emplace(node, std::make_unique<QSNEstimate>(std::move(est)));
        return _inputCard;
    }

    // Ignore selectivities pushed by other operators up to this point
    size_t selOffset = _conjSels.size();

    auto ridsEstFunct = [&](const IndexBounds& bounds,
                            const std::unique_ptr<MatchExpression>& filter) -> CardinalityEstimate {
        if (!bounds.size() && !filter && !node->index.filterExpr) {
            return _collCard;
        }

        if (totalIntervalCount(bounds) <= kMaxNumIntervalsCached) {
            // TODO(SERVER-105939): This is wrong for some index bounds.
            auto matchExpr = getMatchExpressionFromBounds(bounds, filter.get(), &node->index);
            if (matchExpr) {
                return _ceCache.getOrCompute(std::move(matchExpr), [&] {
                    return _samplingEstimator->estimateRIDs(bounds, filter.get(), node->index);
                });
            }
        }
        // Rare case, CE not cached.
        return _samplingEstimator->estimateRIDs(bounds, filter.get(), node->index);
    };

    // Estimate the number of keys in the index scan interval.
    // We can avoid computing input selectivity for sampling CE on point queries over
    // non-multikey/wildcard indices without a residual filter,
    // as then the input cardinality is equal to the output cardinality.
    if (_ceMode != QueryCBRCEModeEnum::kSamplingCE || node->index.multikey ||
        node->index.type == IndexType::INDEX_WILDCARD || node->filter) {
        auto ceRes1 = estimate(&node->bounds, node->index);
        if (!ceRes1.isOK()) {
            return ceRes1;
        }
        est.inCE = ceRes1.getValue();
    }

    // Estimate the output cardinality of IndexScan + Residual filter.
    if (_ceMode == QueryCBRCEModeEnum::kSamplingCE) {
        // Sampling will attempt to get an estimate for the number of RIDs that the scan returns
        // after deduplication and applying the filter. This approach does not combine selectivity
        // computed from the index scan.
        auto ridsEst = ridsEstFunct(node->bounds, node->filter);

        _conjSels.emplace_back(ridsEst / _inputCard);
        est.outCE = ridsEst;

        if (!est.inCE.has_value()) {
            // We can avoid computing input selectivity for sampling CE queries over
            // non-multikey fields without residual filter.
            auto prefix = equalityPrefix(&node->bounds);
            if (prefix.isEqPrefix) {
                // If the prefix is equal to all the bounds, the number of keys scanned is equal to
                // the resulting docs.
                est.inCE = est.outCE;
            } else {
                est.inCE = ridsEstFunct(node->bounds, nullptr);
            }
        }

        auto seekCE = estimateIndexSeeks(node->bounds, node->index);
        if (seekCE.isOK()) {
            est.indexSeekCE = seekCE.getValue();
        }

        // Record the scan's estimates before deciding whether the plan is estimable, so that
        // explain shows the scan's estimates even when the plan falls back to the multi-planner.
        const bool zeroInputEstimate =
            _considerZeroCESampledIXScanNonEstimable && *est.inCE == zeroCE;
        const auto inCESource = est.inCE->source();
        CardinalityEstimate outCE{est.outCE};
        _qsnEstimates.emplace(node, std::make_unique<QSNEstimate>(std::move(est)));

        if (zeroInputEstimate) {
            LOGV2_DEBUG(13336200,
                        2,
                        "Aborting CBR plan estimation: an index scan's input cardinality estimate "
                        "is zero. The plan will be ranked by the multi-planner instead",
                        "stage"_attr = nodeStageTypeToString(node),
                        "ceSource"_attr = toStringData(inCESource));
            return Status(ErrorCodes::ZeroCEEstimate,
                          str::stream() << "Node " << nodeStageTypeToString(node)
                                        << " has a zero input cardinality estimate");
        }
        return outCE;
    }

    // We are not sampling, so we need to compute the CE of the filter and then combine that with
    // the selectivity estimated from the index scan.
    if (const MatchExpression* filter = node->filter.get()) {
        // In the OK case the result of this call to estimate() is that the selectivities of all
        // children are added to _conjSels. These selectivities are accounted in the subsequent
        // call to conjCard().
        auto ceRes2 = estimate(filter, true);
        if (!ceRes2.isOK()) {
            return ceRes2;
        }
    }

    // Estimate the cardinality of the combined index scan and filter conditions.
    // TODO SERVER-122570: conjCard doesn't account for double-counting because some of the filter
    // conditions may re-evaluate the interval bounds.
    est.outCE = conjCard(selOffset, _inputCard);
    CardinalityEstimate outCE{est.outCE};
    _qsnEstimates.emplace(node, std::make_unique<QSNEstimate>(std::move(est)));
    return outCE;
}

CEResult CardinalityEstimator::estimate(const FetchNode* node) {
    // Batched and scalar fetches have the same cardinality. Use the residual filter;
    // the stale-key predicate rechecks conditions already accounted for by the index scan.
    // TODO SERVER-136666: Add dedicated estimation for batched fetches.
    QSNEstimate est;

    tassert(
        9586704, "There cannot be other sub-plans parallel to a FetchNode", _conjSels.size() == 0);

    // Child's result CE is the input CE of this node, so there is no entry for it for this node.
    auto ceRes1 = estimate(node->children[0].get());
    if (!ceRes1.isOK()) {
        return ceRes1;
    }

    if (ceRes1 == zeroCE) {
        est.outCE = ceRes1.getValue();
        _qsnEstimates.emplace(node, std::make_unique<QSNEstimate>(std::move(est)));
        return ceRes1.getValue();
    }

    if (_ceMode == QueryCBRCEModeEnum::kSamplingCE &&
        node->children[0]->getType() == STAGE_IXSCAN) {
        // If the FetchNode does not have a filter then its output cardinality will be unchanged
        // from its input cardinality.
        if (node->filter == nullptr) {
            est.outCE = ceRes1.getValue();
            _qsnEstimates.emplace(node, std::make_unique<QSNEstimate>(std::move(est)));
            return ceRes1.getValue();
        }

        // Merge the filters of the fetch and the ixscan if both exist.
        auto ixscan = static_cast<const IndexScanNode*>(node->children[0].get());
        std::vector<std::unique_ptr<MatchExpression>> filters;
        if (ixscan->filter) {
            filters.push_back(ixscan->filter->clone());
        }
        filters.push_back(node->filter->clone());
        auto combinedFilter = filters.size() == 1
            ? std::move(filters[0])
            : std::make_unique<AndMatchExpression>(std::move(filters));

        const auto& bounds = ixscan->bounds;
        const auto& index = ixscan->index;
        try {
            auto ce = [&]() -> CardinalityEstimate {
                if (totalIntervalCount(bounds) <= kMaxNumIntervalsCached) {
                    // TODO(SERVER-105939): This is wrong for some index bounds.
                    auto matchExpr =
                        getMatchExpressionFromBounds(bounds, combinedFilter.get(), &index);
                    if (matchExpr) {
                        return _ceCache.getOrCompute(std::move(matchExpr), [&] {
                            return _samplingEstimator->estimateRIDs(
                                bounds, combinedFilter.get(), index);
                        });
                    }
                }

                // Rare case, CE not cached.
                return _samplingEstimator->estimateRIDs(bounds, combinedFilter.get(), index);
            }();

            popSelectivities();
            _conjSels.emplace_back(ce / _inputCard);
            est.outCE = ce;
            _qsnEstimates.emplace(node, std::make_unique<QSNEstimate>(std::move(est)));
            return ce;
        } catch (const ce::KeystringExtractionException& ex) {
            return Status(ErrorCodes::UnsupportedCbrNode,
                          str::stream{} << "key extraction failed: " << ex.toStatus().reason());
        }
    }

    if (const MatchExpression* filter = node->filter.get()) {
        // In the OK case the result of this call to estimate() is that the selectivities of all
        // children are added to _conjSels. These selectivities are accounted in the subsequent
        // call to conjCard().
        auto ceRes2 = estimate(filter, true);
        if (!ceRes2.isOK()) {
            return ceRes2;
        }
    }

    // Combine the selectivity of this node's filter (if any) with its child selectivities.
    est.outCE = conjCard(0, _inputCard);
    CardinalityEstimate outCE{est.outCE};
    _qsnEstimates.emplace(node, std::make_unique<QSNEstimate>(std::move(est)));

    return outCE;
}

CEResult CardinalityEstimator::passThroughNodeCard(const QuerySolutionNode* node) {
    tassert(9768401, "Pass-through nodes cannot have filters.", !node->filter);
    tassert(9768402, "Pass-through nodes must have a single child.", node->children.size() == 1);

    auto ceRes = estimate(node->children[0].get());
    if (!ceRes.isOK()) {
        return ceRes;
    }
    _qsnEstimates.emplace(node, std::make_unique<QSNEstimate>(ceRes.getValue()));
    return ceRes.getValue();
}

CEResult CardinalityEstimator::limitNodeCard(const QuerySolutionNode* node, size_t limit) {
    auto ceRes = estimate(node->children[0].get());
    if (!ceRes.isOK()) {
        return ceRes;
    }
    if (ceRes == zeroCE) {
        _qsnEstimates.emplace(node, std::make_unique<QSNEstimate>(ceRes.getValue()));
        return ceRes.getValue();
    }
    auto limitCE = CardinalityEstimate{CardinalityType{static_cast<double>(limit)},
                                       EstimationSource::Metadata};
    auto est = exactMin(limitCE, ceRes.getValue());
    _qsnEstimates.emplace(node, std::make_unique<QSNEstimate>(est));
    return est;
}

template <IntersectionType T>
CEResult CardinalityEstimator::indexIntersectionCard(const T* node) {
    tassert(9586703, "Index intersection nodes are not expected to have filters.", !node->filter);

    // The planner can generate plans that contain an intersection of unions, e.g.
    // AND_HASH -> [ OR -> [ IXSCAN, IXSCAN ], IXSCAN ], which are currently unsupported by CBR.
    // TODO(SERVER-99091): Support intersections of unions.
    bool hasOrStage =
        std::any_of(node->children.begin(), node->children.end(), [](const auto& child) {
            return child->getType() == StageType::STAGE_OR ||
                child->getType() == StageType::STAGE_SORT_MERGE;
        });
    if (hasOrStage) {
        return Status(ErrorCodes::UnsupportedCbrNode, "intersections of unions are unsupported");
    }

    QSNEstimate est;
    // Ignore selectivities pushed by other operators up to this point.
    size_t selOffset = _conjSels.size();

    bool hasZeroCEChild = false;
    for (auto&& child : node->children) {
        auto ceRes = estimate(child.get());
        if (!ceRes.isOK()) {
            return ceRes;
        }
        if (ceRes == zeroCE) {
            hasZeroCEChild = true;
        }
    }

    if (hasZeroCEChild) {
        est.outCE = zeroCE;
    } else {
        // Combine the selectivities of all child nodes.
        est.outCE = conjCard(selOffset, _inputCard);
    }

    CardinalityEstimate outCE{est.outCE};
    _qsnEstimates.emplace(node, std::make_unique<QSNEstimate>(std::move(est)));

    return outCE;
}

template <UnionType T>
CEResult CardinalityEstimator::indexUnionCard(const T* node) {
    tassert(9586701, "Index union nodes are not expected to have filters.", !node->filter);

    QSNEstimate est;

    std::vector<SelectivityEstimate> disjSels;
    size_t selOffset = _conjSels.size();
    // We do not support intersections of unions
    tassert(9586702, "Currently index union is a top-level node.", selOffset == 0);
    for (auto&& child : node->children) {
        auto ceRes = estimate(child.get());
        if (!ceRes.isOK()) {
            return ceRes;
        }
        popSelectivities(selOffset);
        if (ceRes.getValue() == zeroCE) {
            continue;
        }
        disjSels.emplace_back(ceRes.getValue() / _inputCard);
    }
    if (!disjSels.empty()) {
        // Combine the selectivities of all child nodes.
        est.outCE = disjCard(_inputCard, disjSels);
    } else {
        est.outCE = zeroCE;
    }
    popSelectivities();
    CardinalityEstimate outCE{est.outCE};
    if (_inputCard != zeroCE) {
        _conjSels.emplace_back(outCE / _inputCard);
    }
    _qsnEstimates.emplace(node, std::make_unique<QSNEstimate>(std::move(est)));

    return outCE;
}

// Estimate the CE of a conjunction of expressions in 'nodes'. This function assumes that:
// * 'nodes' contains only ComparisonMatchExpressions.
// * 'path' corresponds to the path of all MatchExpressions in 'nodes'.
// It works by building an OrderedIntervalList representing the bounds that would be generated for a
// hypothetical index on 'path' for the conjunction of expressions in 'nodes' and then invoking
// histogram estimation for the resulting OIL.
CEResult CardinalityEstimator::estimateConjWithHistogram(
    std::string_view path, const std::vector<const MatchExpression*>& nodes) {
    // Bail out of using a histogram for estimation if 'path' is multikey.
    if (_multikeyPaths.contains(path) && nodes.size() > 1) {
        return Status(ErrorCodes::HistogramCEFailure,
                      str::stream{}
                          << "cannot use histogram to estimate conjunction on multikey path: "
                          << path);
    }

    // At this point, we know that 'path' is non-multikey, so we can safely build an interval for
    // each conjunct and intersect them.
    IndexEntry fakeIndex(/*kp=*/BSON(path << "1"),
                         INDEX_BTREE,
                         IndexDescriptor::IndexVersion::kV2,
                         /*mk=*/false,
                         /*mkp=*/{},
                         /*multikeyPathSet=*/{},
                         /*sp=*/false,
                         /*unq=*/false,
                         CoreIndexInfo::Identifier("idx"),
                         /*io=*/BSONObj::kEmptyObject,
                         /*wildcardProjection=*/nullptr);
    OrderedIntervalList oil;
    IndexBoundsBuilder::allValuesForField(fakeIndex.keyPattern.firstElement(), &oil);
    IndexBoundsBuilder::BoundsTightness tightness;

    // For each node, translate to OIL and accumulate their intersection.
    for (auto&& expr : nodes) {
        IndexBoundsBuilder::translateAndIntersect(
            expr, fakeIndex.keyPattern.firstElement(), fakeIndex, &oil, &tightness, nullptr);
        if (oil.intervals.empty()) {
            return zeroMetadataCE;
        }
    }
    // TODO SERVER-98094: use tightness depending the context in which a predicate is estimated

    return estimate(&oil, true);
}

CEResult CardinalityEstimator::tryHistogramAnd(const AndMatchExpression* node) {
    // Set of unique paths references under 'node'
    StringDataSet paths;
    // Map from path to set of MatchExpression* referencing that path
    absl::flat_hash_map<std::string_view,
                        std::vector<const MatchExpression*>,
                        StringMapHasher,
                        StringMapEq>
        exprsByPath;
    size_t selOffset = _conjSels.size();

    // Iterate over the children of this AndMatchExpression and perform the following:
    // 1. Verify all children of this AndMatchExpression are either leaves and thus are likely to be
    // converted to index bounds, or are AND/OR expressions whose children can be estimated via
    // histograms.
    // 2. Keep track of unique paths.
    // 3. Group all nodes that reference the same path.
    for (size_t i = 0; i < node->numChildren(); ++i) {
        const auto child = node->getChild(i);
        std::string_view path;
        if (isSargableExpr(child)) {
            // This node may be estimated via a histogram by converting it to an interval.
            path = getPath(child);
        } else {
            // This is a composite node (usually AND/OR). Check if all its children can be estimated
            // via a histogram.
            // TODO SERVER-99710: the current approach would combine child estimates via a formula,
            // do it instead more accurately via constructing an interval.
            auto ceRes = estimate(node->getChild(i), false);
            if (!ceRes.isOK()) {
                return ceRes;
            }
            if (ceRes.getValue().source() != EstimationSource::Histogram) {
                return Status(ErrorCodes::HistogramCEFailure,
                              str::stream{}
                                  << "Cannot estimate non-leaf predicates via histogram CE: "
                                  << child->toString());
            }
            _conjSels.emplace_back(ceRes.getValue() / _inputCard);
            continue;
        }

        paths.insert(path);
        // Group nodes by the same path
        auto findRes = exprsByPath.find(path);
        if (findRes == exprsByPath.end()) {
            exprsByPath.insert({path, {child}});  // New node with this path
        } else {
            findRes->second.emplace_back(child);  // There were other nodes with this path
        }
    }

    for (auto&& path : paths) {
        // Set of expressions referencing the current path
        auto nodesForPath = exprsByPath.find(path)->second;
        // Estimate conjunction of all expressions for the current path
        auto ceRes = estimateConjWithHistogram(path, nodesForPath);
        if (!ceRes.isOK()) {
            return ceRes;
        }
        _conjSels.emplace_back(ceRes.getValue() / _inputCard);
    }
    // Combine CE's for the estimates of all paths under 'node'.
    return conjCard(selOffset, _inputCard);
}

CEResult CardinalityEstimator::estimate(const SortNode* node) {
    if (node->limit > 0) {
        return limitNodeCard(node, node->limit);
    } else {
        return passThroughNodeCard(node);
    }
}

CEResult CardinalityEstimator::estimate(const LimitNode* node) {
    auto ceRes = limitNodeCard(node, node->limit);
    if (ceRes.isOK() && ceRes != zeroCE) {
        propagateLimit(node->children[0].get(), node->limit);
    }
    return ceRes;
}

CEResult CardinalityEstimator::estimate(const SkipNode* node) {
    auto ceRes = estimate(node->children[0].get());
    if (!ceRes.isOK()) {
        return ceRes;
    }
    if (ceRes == zeroCE) {
        _qsnEstimates.emplace(node, std::make_unique<QSNEstimate>(ceRes.getValue()));
        return ceRes.getValue();
    }
    auto childEst = ceRes.getValue();
    auto skip =
        CardinalityEstimate{CardinalityType{static_cast<double>(node->skip)}, childEst.source()};

    // If the skip node skips at least as many documents as its child is estimated to produce, this
    // node returns no results; otherwise it returns the remainder.
    CardinalityEstimate card = saturatingSubtract(childEst, skip);
    _qsnEstimates.emplace(node, std::make_unique<QSNEstimate>(card));
    _conjSels.push_back(card / _inputCard);
    return card;
}

/*
 * MatchExpressions
 */
CEResult CardinalityEstimator::estimate(const NotMatchExpression* node, bool isFilterRoot) {
    auto ceRes = estimate(node->getChild(0), false);
    if (ceRes.isOK()) {
        CardinalityEstimate ce = ceRes.getValue();
        // Negation in Mongo is defined wrt the result set, that is the result of negation should
        // consist of the documents/keys that do not satisfy a condition. Therefore the negated CE
        // is computed as the complement to the matching CE - that of the child node.
        // The use of _inputCard is in sync with the fact that all selectivities within a
        // conjunction (whether it is explicit or implicit) are computed wrt _inputCard. Thus
        // subtracting from _inputCard is equivalent to computing the negated selectivity as
        // (1.0 - notChildSelectivity).
        CEResult negatedCE{_inputCard - ce};

        // Estimation of the child will not result in adding child's selectivity to the stack, so
        // add it here.
        if (isFilterRoot &&
            (node->getChild(0)->numChildren() == 0 ||
             node->getChild(0)->matchType() == MatchExpression::OR)) {
            addRootNodeSel(negatedCE);
        }
        return negatedCE;
    }
    return ceRes;
}

CEResult CardinalityEstimator::estimateConjunction(const MatchExpression* conjunction) {
    // Ignore selectivities pushed by other operators up to this point.
    size_t selOffset = _conjSels.size();

    for (size_t i = 0; i < conjunction->numChildren(); i++) {
        auto ceRes = estimate(conjunction->getChild(i), false);
        if (!ceRes.isOK()) {
            return ceRes;
        }
        // Add the child selectivity to the conjunction selectivity stack so that it can be
        // combined with selectivities of conjuncts or leaf nodes from parent QSNs.
        SelectivityEstimate sel = ceRes.getValue() / _inputCard;
        _conjSels.emplace_back(sel);
    }

    return conjCard(selOffset, _inputCard);
}

CEResult CardinalityEstimator::estimate(const AndMatchExpression* node) {
    // Find with an empty query "coll.find({})" generates a AndMatchExpression without children.
    if (node->isTriviallyTrue()) {
        return _inputCard;
    }

    // Try to use histograms to estimate all children of this AndMatchExpression.
    // TODO SERVER-122571: Suppose we have an AND with some predicates on 'a' that can answered with
    // a histogram and some predicates on 'b' that can't. Should we still try to use histogram for
    // 'a'? The code as written will not.
    if (_ceMode == QueryCBRCEModeEnum::kHistogramCE) {
        size_t selOffset = _conjSels.size();
        auto ceRes = tryHistogramAnd(node);
        if (ceRes.isOK()) {
            return ceRes.getValue();
        }
        // Clean up any selectivities leaked by partial histogram estimation before falling back.
        popSelectivities(selOffset);
        // Fallback to generic AndMatchExpression estimation.
    }

    // Notice that the combined selectivity of the children is not being pushed onto the _conjSels
    // stack because it would otherwise result in double counting when computing the parent
    // selectivity.
    return estimateConjunction(node);
}

CEResult CardinalityEstimator::estimateDisjunction(
    const std::vector<std::unique_ptr<MatchExpression>>& disjuncts) {
    std::vector<SelectivityEstimate> disjSels;
    size_t selOffset = _conjSels.size();
    for (auto&& node : disjuncts) {
        auto ceRes = estimate(node.get(), false);
        if (!ceRes.isOK()) {
            return ceRes;
        }
        disjSels.emplace_back(ceRes.getValue() / _inputCard);
    }
    popSelectivities(selOffset);
    return disjCard(_inputCard, disjSels);
}

CEResult CardinalityEstimator::estimate(const OrMatchExpression* node, bool isFilterRoot) {
    tassert(9586706, "OrMatchExpression must have children.", node->numChildren() > 0);
    CEResult disjRes = estimateDisjunction(node->getChildVector());
    if (!disjRes.isOK()) {
        return disjRes;
    }
    if (isFilterRoot) {
        addRootNodeSel(disjRes);
    }
    return disjRes;
}

CEResult CardinalityEstimator::estimate(const NorMatchExpression* node, bool isFilterRoot) {
    tassert(9903001, "NorMatchExpression must have children.", node->numChildren() > 0);
    // Estimate $nor as a logical negation of OR. First we estimate the selectivity of the children
    // of 'node' as if they were a $or. Then we negate it to get the resuling selectivity of $nor.
    CEResult disjRes = estimateDisjunction(node->getChildVector());
    if (!disjRes.isOK()) {
        return disjRes;
    }
    SelectivityEstimate disjSel = disjRes.getValue() / _inputCard;
    CEResult res = _inputCard * disjSel.negate();
    if (isFilterRoot) {
        addRootNodeSel(res);
    }
    return res;
}

CEResult CardinalityEstimator::estimate(const ElemMatchValueMatchExpression* node,
                                        bool isFilterRoot) {
    // Check if we have metadata about this field from the catalog. If the field is non-multikey, we
    // can immediately return a 0 result.
    if (_nonMultikeyPaths.contains(node->path())) {
        return zeroCE;
    }

    // Sampling and histogram handle this case higher up.
    uassert(9808601,
            "direct estimation of $elemMatch is currently only supported for heuristicCE",
            _ceMode == QueryCBRCEModeEnum::kHeuristicCE);

    size_t selOffset = _conjSels.size();

    // Ensure the original '_inputCard' and '_elemMatchPathStack' are restored at the end of this
    // function.
    auto originalCard = _inputCard;
    ScopeGuard restore([&] {
        _inputCard = originalCard;
        _elemMatchPathStack.pop();
        popSelectivities(selOffset);
    });

    // Change '_inputCard' to represent the number of unwound array elements. All child
    // selectivities should be calculated relative to this cardinality, allowing us to model the
    // semantics of $elemMatch.
    _inputCard = _inputCard * kAverageElementsPerArray;
    _elemMatchPathStack.push(node->path());

    for (size_t i = 0; i < node->numChildren(); i++) {
        auto ceRes = estimate(node->getChild(i), false);
        if (!ceRes.isOK()) {
            return ceRes;
        }
        // Calculate the selectivity relative to number of unwound values.
        SelectivityEstimate sel = ceRes.getValue() / _inputCard;
        _conjSels.emplace_back(sel);
    }

    // Calculate selectivity and result size relative to the original cardinality.
    auto card = conjCard(selOffset, originalCard);
    // The implicit 'isArray' predicate of $elemMatch is independent from the selectivity of its
    // children, so it can be combined by multiplication.
    auto res = card * kIsArraySel;
    if (isFilterRoot) {
        _conjSels.emplace_back(res / _inputCard);
    }
    return res;
}

CEResult CardinalityEstimator::estimate(const InternalSchemaXorMatchExpression* node,
                                        bool isFilterRoot) {
    if (node->numChildren() == 1) {
        return estimate(node->getChild(0), isFilterRoot);
    }
    if (node->numChildren() > 2) {
        // The semantics of XOR with >2 arguments is unclear, and is hard to estimate.
        return Status(ErrorCodes::CEFailure, "Unable to estimate expression");
    }

    std::vector<SelectivityEstimate> childSels;
    for (size_t i = 0; i < node->numChildren(); i++) {
        auto ceRes = estimate(node->getChild(i), false);
        if (!ceRes.isOK()) {
            return ceRes;
        }
        childSels.emplace_back(ceRes.getValue() / _inputCard);
    }

    // XOR is estimated in a way similar to OR. To reflect the difference between OR and XOR,
    // the overlap betwen the two sets is subtracted completely. Unlike OR exponential backoff is
    // not applied because it is not clear how to extend it to XOR.
    // XOR selectivity is thus: childSels[0] + childSels[1] - (2 * childSels[0] * childSels[1]);
    // The expression terms are grouped to avoid intermediate results >1:
    auto overlapSel = childSels[0] * childSels[1];
    auto xorSel = (childSels[0] - overlapSel) + (childSels[1] - overlapSel);

    size_t selOffset = _conjSels.size();
    popSelectivities(selOffset);
    // Add the child selectivity to the conjunction selectivity stack so that it can be
    // combined with selectivities of conjuncts or leaf nodes from parent QSNs.
    if (isFilterRoot) {
        _conjSels.emplace_back(xorSel);
    }
    return xorSel * _inputCard;
}

CEResult CardinalityEstimator::estimate(
    const InternalSchemaAllElemMatchFromIndexMatchExpression* node, bool isFilterRoot) {
    // A match expression similar to $elemMatch, but only matches arrays for which every element
    // matches the sub-expression.
    auto ceRes = estimate(node->getChild(0), false);
    if (!ceRes.isOK()) {
        return ceRes;
    }
    // All array elements must match, therefore combine the individual selectivities via exponential
    // backoff. Since we don't have stats over array contents, assume the same selectivity 's' for
    // all of the array's elements. Using exponential backoff the combined selectivity of all
    // children is: childSel = s * s^(1/2) * s^(1/4) * s^(1/8) = s^(1 + 1/2 + 1/4 + 1/8) = s^(15/8)
    auto childSel = ceRes.getValue() / _inputCard;
    auto sel = childSel.pow(15.0 / 8.0);
    if (isFilterRoot) {
        _conjSels.emplace_back(sel);
    }
    return sel * _inputCard;
}

CEResult CardinalityEstimator::estimate(const InternalSchemaCondMatchExpression* node,
                                        bool isFilterRoot) {
    // Since we don't know any better, assume that the probability of the condition being true is
    // 50%
    auto ceRes1 = estimate(node->thenBranch(), false);
    if (!ceRes1.isOK()) {
        return ceRes1;
    }
    auto ceRes2 = estimate(node->elseBranch(), false);
    if (!ceRes2.isOK()) {
        return ceRes2;
    }
    auto avgCard = (ceRes1.getValue() + ceRes2.getValue()) * 0.5;
    auto avgSel = avgCard / _inputCard;
    if (isFilterRoot) {
        _conjSels.emplace_back(avgSel);
    }
    return avgCard;
}

CEResult CardinalityEstimator::estimate(const InternalSchemaMatchArrayIndexMatchExpression* node,
                                        bool isFilterRoot) {
    // Matches arrays based on whether or not a specific element in the array matches a
    // sub-expression, or if array's size is less than  the element's index.
    if (node->arrayIndex() > kAverageElementsPerArray) {
        return _inputCard;
    }
    auto ceRes = estimate(node->getChild(0), false);
    if (!ceRes.isOK()) {
        return ceRes;
    }
    // Estimate the probability that a specific element matches an expression.
    // Divide by the average number of array values to reflect the fact that there is lower
    // probability to match a specific array element compared to any element.
    double scaledSel = (ceRes.getValue() / _inputCard).toDouble() / kAverageElementsPerArray;
    auto childSel = SelectivityEstimate{SelectivityType{scaledSel}, EstimationSource::Code};
    if (isFilterRoot) {
        _conjSels.emplace_back(childSel);
    }
    return childSel * _inputCard;
}

CEResult CardinalityEstimator::estimate(const InternalSchemaObjectMatchExpression* node,
                                        bool isFilterRoot) {
    // Returns true if the input value is an object, and that object matches the child expression.

    // Currently assume 90% of values are obects. Could be computed via heuristics if available.
    auto objMatchSel = kIsObjectSel;
    auto ceRes = estimate(node->getChild(0), false);
    if (!ceRes.isOK()) {
        return ceRes;
    }
    auto exprSel = ceRes.getValue() / _inputCard;
    auto sel = objMatchSel * exprSel;
    if (isFilterRoot) {
        _conjSels.emplace_back(sel);
    }
    return sel * _inputCard;
}

CEResult CardinalityEstimator::estimate(
    const InternalSchemaAllowedPropertiesMatchExpression* node) {
    return estimateConjunction(node);
}

/*
 * Intervals
 */

CEResult CardinalityEstimator::estimate(const IndexBounds* bounds, const IndexEntry& indexEntry) {
    if (bounds->isSimpleRange) {
        // TODO SERVER-96816: Implement support for estimation of simple ranges
        return Status(ErrorCodes::UnsupportedCbrNode, "simple ranges unsupported");
    }

    if (_ceMode == QueryCBRCEModeEnum::kSamplingCE) {
        return _ceCache.getOrCompute(bounds, &indexEntry, [&] {
            return _samplingEstimator->estimateKeysScanned(*bounds, indexEntry);
        });
    }

    // Iterate over all intervals over individual index fields (OILs). These intervals are
    // partitioned into two groups.
    // - The first group consists of a prefix of point intervals(equalities) possibly followed by a
    // singe range (inequality). These intervals allow to form a pair of start and end keys used to
    // scan the index. The number of keys between the start and end keys define the cost of the
    // index scan itself.
    // - The second group of intervals could be considered to be applied against the matching index
    // keys to filter them out. We call these the "residual" conditions.
    //
    // The combined CE of all index scan intervals are used to estimate the number of matching
    // keys passed to the parent QSN node. This partitioning of intervals provides an upper bound
    // to the number of keys scanned by the "recursive index navigation" strategy.
    // Example - given the index bounds: {[3,3], [42,42], ['a','z'], [13,13], ['df','jz']}
    // The "equality prefix is: {[3,3], [42,42], ['a','z']}
    // The residual intervals (conditions) are: {[13,13], ['df','jz']}
    std::vector<SelectivityEstimate> residualSels;
    bool isEqPrefix = true;  // Tracks if an OIL is part of an equality prefix
    // Ignore selectivities pushed by other operators up to this point.
    size_t selOffset = _conjSels.size();
    for (const auto& field : bounds->fields) {
        const OrderedIntervalList* oil = &field;
        // Notice that OILs are considered leaves from CE perspective.
        auto ceRes = estimate(oil);
        if (!ceRes.isOK()) {
            return ceRes;
        }
        SelectivityEstimate sel = ceRes.getValue() / _inputCard;
        if (isEqPrefix) {
            _conjSels.emplace_back(sel);
        } else {
            residualSels.emplace_back(sel);
        }
        isEqPrefix = isEqPrefix && oil->isPoint();
    }

    auto res = conjCard(selOffset, _inputCard);
    for (auto& sel : residualSels) {
        _conjSels.emplace_back(std::move(sel));
    }
    return res;
}

CEResult CardinalityEstimator::estimate(const OrderedIntervalList* node, bool forceHistogram) {
    if (node->isMinToMax() || node->isMaxToMin()) {
        return _inputCard;
    }
    if (node->intervals.empty()) {
        return zeroMetadataCE;
    }

    if (_ceMode == QueryCBRCEModeEnum::kMcvNdvCE && !forceHistogram) {
        // The bounds hold raw field values: isIndexScanSupported() rejects hashed and collated
        // indexes, whose bounds hold encoded keys, in every mode other than samplingCE.
        return estimateWithMcvNdv(node);
    }

    auto localRankerMode = _ceMode;
    const bool strict = _ceMode == QueryCBRCEModeEnum::kHistogramCE || forceHistogram;
    const stats::CEHistogram* histogram = nullptr;

    if (_ceMode == QueryCBRCEModeEnum::kHistogramCE || forceHistogram) {
        histogram = _collInfo.collStats->getHistogram(node->name);
        if (!histogram) {
            if (strict) {
                return CEResult(ErrorCodes::HistogramCEFailure,
                                str::stream{} << "no histogram found for path: " << node->name);
            }
            localRankerMode = QueryCBRCEModeEnum::kHeuristicCE;
        }
    }

    // The intervals in an OIL are disjunct by definition, therefore the total cardinality is
    // the sum of cardinalities of the intervals. Therefore interval selectivities are summed.
    CardinalityEstimate resultCard = minCE;
    for (const auto& interval : node->intervals) {
        bool fallbackToHeuristicCE = false;
        if (localRankerMode == QueryCBRCEModeEnum::kHistogramCE) {
            if (ce::HistogramEstimator::canEstimateInterval(*histogram, interval)) {
                resultCard += ce::HistogramEstimator::estimateCardinality(
                    *histogram,
                    _inputCard,
                    interval,
                    true,
                    ce::ArrayRangeEstimationAlgo::kExactArrayCE);
            } else {
                if (strict) {
                    return CEResult(ErrorCodes::HistogramCEFailure,
                                    str::stream{} << "encountered interval which is unestimatable: "
                                                  << interval.toString(true));
                }
                fallbackToHeuristicCE = true;
            }
        }
        if (localRankerMode == QueryCBRCEModeEnum::kHeuristicCE || fallbackToHeuristicCE) {
            SelectivityEstimate sel = estimateInterval(interval, _inputCard);
            resultCard += sel * _inputCard;
        }
    }

    resultCard = exactMin(resultCard, _inputCard);
    return resultCard;
}

CEResult CardinalityEstimator::estimateWithMcvNdv(const OrderedIntervalList* node) {
    // The planner has checked that every predicate is an equality, so the index bounds on a
    // predicate's field are point intervals: one per equality value. The intervals of an OIL are
    // disjoint, so their selectivities add up. A [null, null] point is estimated as null plus
    // missing, which matches the index bounds of {a: null}.
    double sel = 0.0;
    for (const auto& interval : node->intervals) {
        boost::optional<SelectivityEstimate> pointSel;
        if (interval.isPoint()) {
            pointSel = _fieldStatsEstimator->tryEstimateSelectivityMatchEq(
                node->name, sbe::bson::convertToView(interval.start));
        }
        if (!pointSel) {
            return Status(ErrorCodes::UnsupportedCbrNode,
                          str::stream() << "mcvNdvCE cannot estimate interval "
                                        << interval.toString(true) << " on " << node->name);
        }
        sel += pointSel->toDouble();
    }
    const SelectivityEstimate totalSel{SelectivityType{std::min(sel, 1.0)},
                                       EstimationSource::McvNdv};
    return exactMin(totalSel * _inputCard, _inputCard);
}

void CardinalityEstimator::propagateLimit(const QuerySolutionNode* node, size_t limit) {
    auto& outCE = _qsnEstimates[node]->outCE;

    const auto limitCE =
        CardinalityEstimate{CardinalityType{double(limit)}, EstimationSource::Metadata};

    if (approxGtEq(limitCE, outCE)) {
        // Stage estimated to be exhausted before the limit, no need to reduce CE of it or children.
        return;
    }

    const auto limitFraction = limitCE / outCE;

    const auto propagateToChildren = [this, &node](size_t childLimit) {
        for (const auto& child : node->children) {
            propagateLimit(&*child, childLimit);
        }
    };

    const auto applyLimitToSelf = [&limitCE, &outCE] {
        outCE = limitCE;
    };

    const StageType nodeType = node->getType();

    if (isNodeUnsupportedByCBR(nodeType) || isNodeUnexpectedByCBR(nodeType)) {
        // These stages should never reach the cardinality estimator.
        tasserted(10064700,
                  str::stream{} << "Encountered " << nodeType
                                << " stage in CardinalityEstimator limit propagation which "
                                   "should be unreachable");
    }

    switch (nodeType) {
        case STAGE_COLLSCAN:
        case STAGE_VIRTUAL_SCAN:
        case STAGE_IXSCAN: {
            auto& inCE = *_qsnEstimates[node]->inCE;
            if (inCE == zeroCE) {
                break;
            }
            applyLimitToSelf();
            inCE = limitFraction * inCE;

            // If we have an estimate for index seeks, naively scale this
            // down by the limit fraction.
            if (auto& indexSeekEst = _qsnEstimates[node]->indexSeekCE) {
                *indexSeekEst = exactMax(*indexSeekEst * limitFraction, oneCE);
            }
            break;
        }
        case STAGE_FETCH: {
            const auto& inCE = _qsnEstimates[node->children[0].get()]->outCE;
            if (inCE == zeroCE) {
                break;
            }
            // scale children proportionally.
            applyLimitToSelf();
            propagateToChildren((limitFraction * inCE).toCount());
            break;
        }
        case STAGE_AND_HASH:
        case STAGE_AND_SORTED:
        case STAGE_OR:
        case STAGE_SORT_MERGE: {
            // Propagate to children, but scale by relative cardinality estimates.
            // E.g.,
            //       * Limit 100
            //          * AND CE = 200
            //              * Child 1 CE = 500
            //              * Child 2 CE = 800
            //      ...
            //      * _inputCard = 2000
            // (correlated events means the overall selectivity is not just the product).
            // Currently partial indexes aren't supported for CE, so all predicates here have the
            // same input cardinality _inputCard.
            // Limit 100 cannot be directly propagated to the children, it would significantly
            // underestimate the cardinality of both children.
            //
            // Instead, propagate a scaled limit for each child:
            //
            //       * Limit 100
            //          * AND CE = 100 (L 100 / CE 200 = 0.5)
            //              * Child 1 CE = (500 * 0.5 =) 250
            //              * Child 2 CE = (800 * 0.5 =) 400
            //      ...
            //      * _inputCard = 2000
            //
            // Equivalently,
            //
            //       * Limit 100
            //          * AND CE = 100 (Orig 200)
            //              * Child 1 CE = 100 * (500 / 200) = 250
            //              * Child 2 CE = 100 * (800 / 200) = 400
            //      ...
            //      * _inputCard = 2000
            for (auto& child : node->children) {
                const auto& childCE = _qsnEstimates[child.get()]->outCE;
                if (childCE == zeroCE) {
                    continue;
                }
                propagateLimit(child.get(), (limitFraction * childCE).toCount());
            }
            applyLimitToSelf();
            break;
        }
        case STAGE_SORT_DEFAULT:
        case STAGE_SORT_SIMPLE: {
            // A later limit does not reduce the number of values a blocking sort needs to process
            // (and where possible the limit would be integrated into the sort stage anyway).
            break;
        }
        case STAGE_PROJECTION_DEFAULT:
        case STAGE_PROJECTION_COVERED:
        case STAGE_PROJECTION_SIMPLE:
        // A shard filter is estimated as a pass-through on the basis that chunk migrations are rare
        // and so effectively no documents are filtered out. The limit is therefore propagated
        // through it unchanged, consistent with that estimate.
        // TODO SERVER-132848: Move these passthrough stages to be with the FETCH node.
        case STAGE_SHARDING_FILTER: {
            // passthrough
            applyLimitToSelf();
            propagateToChildren(limit);
            break;
        }
        case STAGE_EOF: {
            // No action needed.
            break;
        }
        case STAGE_LIMIT:
            // Min of limits.
            if (limit < size_t(static_cast<const LimitNode*>(node)->limit)) {
                applyLimitToSelf();
                propagateToChildren(limit);
            }
            break;
        case STAGE_SKIP:
            // Add to limit.
            applyLimitToSelf();
            propagateToChildren(limit + size_t(static_cast<const SkipNode*>(node)->skip));
            break;
        default:
            // We should have returned earlier in this function if we encountered an
            // unsupported/unexpected node.
            MONGO_UNREACHABLE_TASSERT(12039700);
    }
}

}  // namespace mongo::cost_based_ranker
