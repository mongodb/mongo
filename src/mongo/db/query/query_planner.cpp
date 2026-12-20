// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/db/query/query_planner.h"

#include "mongo/base/checked_cast.h"
#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/db/commands/server_status/histogram_server_status_metric.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/index/index_constants.h"
#include "mongo/db/index_names.h"
#include "mongo/db/matcher/expression_algo.h"
#include "mongo/db/matcher/expression_hasher.h"
#include "mongo/db/matcher/expression_text.h"
#include "mongo/db/pipeline/document_source.h"
#include "mongo/db/pipeline/document_source_group.h"
#include "mongo/db/pipeline/document_source_internal_projection.h"
#include "mongo/db/pipeline/document_source_internal_replace_root.h"
#include "mongo/db/pipeline/document_source_internal_unpack_bucket.h"
#include "mongo/db/pipeline/document_source_lookup.h"
#include "mongo/db/pipeline/document_source_skip.h"
#include "mongo/db/pipeline/expression.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/pipeline/field_path.h"
#include "mongo/db/pipeline/search/search_helper.h"
#include "mongo/db/query/canonical_query.h"
#include "mongo/db/query/collation/collation_index_key.h"
#include "mongo/db/query/collation/collator_interface.h"
#include "mongo/db/query/compiler/ce/exact/exact_cardinality.h"
#include "mongo/db/query/compiler/logical_model/projection/projection.h"
#include "mongo/db/query/compiler/logical_model/sort_pattern/sort_pattern.h"
#include "mongo/db/query/compiler/metadata/index_entry.h"
#include "mongo/db/query/compiler/optimizer/cost_based_ranker/cardinality_estimator.h"
#include "mongo/db/query/compiler/optimizer/cost_based_ranker/cost_estimator.h"
#include "mongo/db/query/compiler/optimizer/cost_based_ranker/plan_cost_ratio.h"
#include "mongo/db/query/compiler/physical_model/query_solution/eof_node_type.h"
#include "mongo/db/query/compiler/physical_model/query_solution/query_solution.h"
#include "mongo/db/query/compiler/physical_model/query_solution/stage_types.h"
#include "mongo/db/query/distinct_access.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/query/index_tag.h"
#include "mongo/db/query/max_estimated_scan_bytes_metrics.h"
#include "mongo/db/query/plan_cache/classic_plan_cache.h"
#include "mongo/db/query/plan_cache/plan_cache_diagnostic_printer.h"
#include "mongo/db/query/plan_enumerator/plan_enumerator.h"
#include "mongo/db/query/plan_enumerator/plan_enumerator_explain_info.h"
#include "mongo/db/query/plan_ranking/plan_ranker.h"
#include "mongo/db/query/plan_ranking/plan_selection_strategy.h"
#include "mongo/db/query/planner_access.h"
#include "mongo/db/query/planner_analysis.h"
#include "mongo/db/query/planner_ixselect.h"
#include "mongo/db/query/query_execution_knobs_gen.h"
#include "mongo/db/query/query_feature_flags_gen.h"
#include "mongo/db/query/query_knobs/query_knob_configuration.h"
#include "mongo/db/query/query_optimization_knobs_gen.h"
#include "mongo/db/query/query_planner_common.h"
#include "mongo/db/query/query_request_helper.h"
#include "mongo/db/shard_role/shard_catalog/clustered_collection_options_gen.h"
#include "mongo/db/shard_role/shard_catalog/index_descriptor.h"
#include "mongo/logv2/log.h"
#include "mongo/logv2/log_severity_suppressor.h"
#include "mongo/stdx/unordered_set.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"
#include "mongo/util/string_map.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <s2cellid.h>

#include <boost/none.hpp>
#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>
// IWYU pragma: no_include "ext/alloc_traits.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo {

namespace {
/**
 * Aggregation of the total number of candidate plans that couldn't be costed in CBR.
 */
auto& numPlansFailedCostEstimation =
    *MetricBuilder<Counter64>{"query.cbr.numPlansFailedCostEstimation"};

/**
 * Aggregation of the total number of times candidate plans tied in cost estimation in CBR.
 */
auto& numPlansTiedCostEstimation =
    *MetricBuilder<Counter64>{"query.cbr.numPlansTiedCostEstimation"};

/**
 * Aggregation of the total number of times CBR successfully chose a winning plan.
 */
auto& cbrChoseWinningPlan = *MetricBuilder<Counter64>{"query.cbr.choseWinningPlan"};

/**
 * One element of each histogram is an invocation's average, or minimum, ratio between neighboring
 * candidate plan costs: 1 means neighboring plans cost the same, larger values mean a clearer
 * separation. Only invocations that ranked at least two candidates, all of which were costed,
 * record a sample.
 */
const std::vector<double> kAdjacentPlanCostRatioBounds{1.001, 1.01, 1.1, 2.0, 10.0};

auto& averageAdjacentPlanCostRatioHistogram =
    *MetricBuilder<BasicHistogramServerStatusMetric<double>>{
        "query.cbr.histograms.averageAdjacentPlanCostRatio"}
         .bind(kAdjacentPlanCostRatioBounds);

auto& minimumAdjacentPlanCostRatioHistogram =
    *MetricBuilder<BasicHistogramServerStatusMetric<double>>{
        "query.cbr.histograms.minimumAdjacentPlanCostRatio"}
         .bind(kAdjacentPlanCostRatioBounds);

}  // namespace

namespace {
using namespace std::literals::string_view_literals;
MONGO_FAIL_POINT_DEFINE(queryPlannerAlwaysFails);
MONGO_FAIL_POINT_DEFINE(planFromCacheAlwaysFails);

// Rate-limits rejection logging per namespace: first at Info, subsequent within the window at
// Debug(2).
logv2::KeyedSeveritySuppressor<std::string> maxEstimatedScanBytesRejectionLogSeverity{
    Seconds{1}, logv2::LogSeverity::Info(), logv2::LogSeverity::Debug(2)};

/**
 * Attempts to apply the index tags from 'branchCacheData' to 'orChild'. If the index assignments
 * cannot be applied, return the error from the process. Otherwise the tags are applied and success
 * is returned.
 */
Status tagOrChildAccordingToCache(const SolutionCacheData* branchCacheData,
                                  MatchExpression* orChild,
                                  const std::map<IndexEntry::Identifier, size_t>& indexMap) {
    // We want a well-formed *indexed* solution.
    if (nullptr == branchCacheData) {
        // For example, we don't cache things for 2d indices.
        str::stream ss;
        ss << "No cache data for subchild " << orChild->debugString();
        return Status(ErrorCodes::NoQueryExecutionPlans, ss);
    }

    if (SolutionCacheData::USE_INDEX_TAGS_SOLN != branchCacheData->solnType) {
        str::stream ss;
        ss << "No indexed cache data for subchild " << orChild->debugString();
        return Status(ErrorCodes::NoQueryExecutionPlans, ss);
    }

    // Add the index assignments to our original query.
    Status tagStatus =
        QueryPlanner::tagAccordingToCache(orChild, branchCacheData->tree.get(), indexMap);

    if (!tagStatus.isOK()) {
        str::stream ss;
        ss << "Failed to extract indices from subchild " << orChild->debugString();
        return tagStatus.withContext(ss);
    }

    return Status::OK();
}

size_t hashTaggedMatchExpression(MatchExpression* expr, const std::vector<IndexEntry>& indexes) {
    const MatchExpressionHasher hash{
        MatchExpression::HashParam{HashValuesOrParams::kHashIndexTags, &indexes}};
    return hash(expr);
}

/**
 * Returns whether the hint matches the given index. When hinting by index name, 'hintObj' takes the
 * shape of {$hint: <indexName>}. When hinting by key pattern, 'hintObj' represents the actual key
 * pattern (eg: {_id: 1}).
 */
bool hintMatchesNameOrPattern(const BSONObj& hintObj,
                              std::string_view indexName,
                              BSONObj indexKeyPattern) {

    BSONElement firstHintElt = hintObj.firstElement();
    if (firstHintElt.fieldNameStringData() == "$hint"sv &&
        firstHintElt.type() == BSONType::string) {
        // An index name is provided by the hint.
        return indexName == firstHintElt.valueStringData();
    }

    // An index spec is provided by the hint.
    return hintObj.woCompare(indexKeyPattern) == 0;
}

/**
 * Returns whether the hintedIndex matches the cluster key.
 */
bool hintMatchesClusterKey(const boost::optional<ClusteredCollectionInfo>& clusteredInfo,
                           const BSONObj& hintObj) {
    if (!clusteredInfo) {
        // The collection isn't clustered.
        return false;
    }

    auto clusteredIndexSpec = clusteredInfo->getIndexSpec();

    // The clusteredIndex's name should always be filled in with a default value when not
    // specified upon creation.
    tassert(6012100,
            "clusteredIndex's 'ne' field should be filled in by default after creation",
            clusteredIndexSpec.getName());
    return hintMatchesNameOrPattern(
        hintObj, clusteredIndexSpec.getName().value(), clusteredIndexSpec.getKey());
}

bool isSolutionBoundedCollscan(const QuerySolution* querySoln) {
    auto [node, count] = querySoln->getFirstNodeByType(StageType::STAGE_COLLSCAN);
    if (node) {
        const unsigned long numCollscanNodes = count;
        tassert(8186301,
                str::stream() << "Unexpected number of collscan nodes found. Expected: 1. Found: "
                              << numCollscanNodes,
                count == 1);
        auto collscan = static_cast<const CollectionScanNode*>(node);
        return !collscan->rangeList.isUnbounded();
    }
    return false;
}

bool canUseClusteredCollScan(QuerySolutionNode* node,
                             std::vector<std::unique_ptr<QuerySolutionNode>> children) {
    if (node->getType() == StageType::STAGE_COLLSCAN) {
        return static_cast<CollectionScanNode*>(node)->doClusteredCollectionScanClassic();
    }

    // We assume we are subplanning the children of an OR expression and therefore should expect one
    // child per node. However, we have to recur down to the child leaf node to check if we can
    // perform a clustered collection scan.
    if (1 == children.size()) {
        QuerySolutionNode* child = children[0].get();
        // Find the leaf node of the solution node.
        while (1 == child->children.size()) {
            child = child->children[0].get();
        }
        if (child->getType() == StageType::STAGE_COLLSCAN) {
            return static_cast<CollectionScanNode*>(child)->doClusteredCollectionScanClassic();
        }
    }
    return false;
}

}  // namespace

using std::unique_ptr;

bool isClusteredIDXScanSoln(QuerySolution* collscanSoln);

/**
 * Returns true if 'soln' is an unbounded COLLSCAN that must be rejected because
 * COLLECTION_EXCEEDS_SCAN_BYTES is active. Exempts bounded clustered scans (minRecord/maxRecord)
 * and resumeScanPoint, as well as queries with an effective limit.
 */
bool rejectsUnboundedCollscan(const CanonicalQuery& query,
                              const QueryPlannerParams& params,
                              QuerySolution* soln);

static bool is2DIndex(const BSONObj& pattern) {
    BSONObjIterator it(pattern);
    while (it.more()) {
        BSONElement e = it.next();
        if (BSONType::string == e.type() && (e.valueStringData() == "2d")) {
            return true;
        }
    }
    return false;
}

string optionString(size_t options) {
    str::stream ss;

    if (QueryPlannerParams::DEFAULT == options) {
        ss << "DEFAULT ";
    }
    while (options) {
        // The expression (x & (x - 1)) yields x with the lowest bit cleared.  Then the
        // exclusive-or of the result with the original yields the lowest bit by itself.
        size_t new_options = options & (options - 1);
        QueryPlannerParams::Options opt = QueryPlannerParams::Options(new_options ^ options);
        options = new_options;
        switch (opt) {
            case QueryPlannerParams::NO_TABLE_SCAN:
                ss << "NO_TABLE_SCAN ";
                break;
            case QueryPlannerParams::INCLUDE_COLLSCAN:
                ss << "INCLUDE_COLLSCAN ";
                break;
            case QueryPlannerParams::INCLUDE_SHARD_FILTER:
                ss << "INCLUDE_SHARD_FILTER ";
                break;
            case QueryPlannerParams::INDEX_INTERSECTION:
                ss << "INDEX_INTERSECTION ";
                break;
            case QueryPlannerParams::GENERATE_COVERED_IXSCANS:
                ss << "GENERATE_COVERED_IXSCANS ";
                break;
            case QueryPlannerParams::TRACK_LATEST_OPLOG_TS:
                ss << "TRACK_LATEST_OPLOG_TS ";
                break;
            case QueryPlannerParams::OPLOG_SCAN_WAIT_FOR_VISIBLE:
                ss << "OPLOG_SCAN_WAIT_FOR_VISIBLE ";
                break;
            case QueryPlannerParams::STRICT_DISTINCT_ONLY:
                ss << "STRICT_DISTINCT_ONLY ";
                break;
            case QueryPlannerParams::ASSERT_MIN_TS_HAS_NOT_FALLEN_OFF_OPLOG:
                ss << "ASSERT_MIN_TS_HAS_NOT_FALLEN_OFF_OPLOG ";
                break;
            case QueryPlannerParams::ENUMERATE_OR_CHILDREN_LOCKSTEP:
                ss << "ENUMERATE_OR_CHILDREN_LOCKSTEP ";
                break;
            case QueryPlannerParams::RETURN_OWNED_DATA:
                ss << "RETURN_OWNED_DATA ";
                break;
            case QueryPlannerParams::GENERATE_PER_COLUMN_FILTERS:
                ss << "GENERATE_PER_COLUMN_FILTERS ";
                break;
            case QueryPlannerParams::STRICT_NO_TABLE_SCAN:
                ss << "STRICT_NO_TABLE_SCAN ";
                break;
            case QueryPlannerParams::IGNORE_QUERY_SETTINGS:
                ss << "IGNORE_QUERY_SETTINGS ";
                break;
            case QueryPlannerParams::TARGET_SBE_STAGE_BUILDER:
                ss << "TARGET_SBE_STAGE_BUILDER ";
                break;
            case QueryPlannerParams::COLLECTION_EXCEEDS_SCAN_BYTES:
                ss << "COLLECTION_EXCEEDS_SCAN_BYTES ";
                break;
            case QueryPlannerParams::MAX_ESTIMATED_SCAN_BYTES_DRY_RUN:
                ss << "MAX_ESTIMATED_SCAN_BYTES_DRY_RUN ";
                break;
            case QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE:
                ss << "CONSUME_ALL_ORDER_INSENSITIVE ";
                break;
            case QueryPlannerParams::DEFAULT:
                MONGO_UNREACHABLE;
                break;
        }
    }

    return ss;
}

static BSONObj getKeyFromQuery(const BSONObj& keyPattern, const BSONObj& query) {
    return query.extractFieldsUndotted(keyPattern);
}

static bool indexCompatibleMaxMin(const BSONObj& obj,
                                  const CollatorInterface* queryCollator,
                                  const CollatorInterface* indexCollator,
                                  const BSONObj& keyPattern) {
    BSONObjIterator kpIt(keyPattern);
    BSONObjIterator objIt(obj);

    const bool collatorsMatch = CollatorInterface::collatorsMatch(queryCollator, indexCollator);

    for (;;) {
        // Every element up to this point has matched so the KP matches
        if (!kpIt.more() && !objIt.more()) {
            return true;
        }

        // If only one iterator is done, it's not a match.
        if (!kpIt.more() || !objIt.more()) {
            return false;
        }

        // Field names must match and be in the same order.
        BSONElement kpElt = kpIt.next();
        BSONElement objElt = objIt.next();
        if (kpElt.fieldNameStringData() != objElt.fieldNameStringData()) {
            return false;
        }

        // If the index collation doesn't match the query collation, and the min/max obj has a
        // boundary value that needs to respect the collation, then the index is not compatible.
        if (!collatorsMatch && CollationIndexKey::isCollatableType(objElt.type())) {
            return false;
        }
    }
}

static bool indexCompatibleMaxMin(const BSONObj& obj,
                                  const CollatorInterface* queryCollator,
                                  const IndexEntry& indexEntry) {
    // Wildcard indexes should have been filtered out by the time this is called.
    if (indexEntry.type == IndexType::INDEX_WILDCARD) {
        return false;
    }
    return indexCompatibleMaxMin(obj, queryCollator, indexEntry.collator, indexEntry.keyPattern);
}

static BSONObj stripFieldNamesAndApplyCollation(const BSONObj& obj,
                                                const CollatorInterface* collator) {
    BSONObjBuilder bob;
    for (BSONElement elt : obj) {
        CollationIndexKey::collationAwareIndexKeyAppend(elt, collator, &bob);
    }
    return bob.obj();
}

/**
 * "Finishes" the min object for the $min query option by filling in an empty object with
 * MinKey/MaxKey and stripping field names. Also translates keys according to the collation, if
 * necessary.
 *
 * In the case that 'minObj' is empty, we "finish" it by filling in either MinKey or MaxKey
 * instead. Choosing whether to use MinKey or MaxKey is done by comparing against 'maxObj'.
 * For instance, suppose 'minObj' is empty, 'maxObj' is { a: 3 }, and the key pattern is
 * { a: -1 }. According to the key pattern ordering, { a: 3 } < MinKey. This means that the
 * proper resulting bounds are
 *
 *   start: { '': MaxKey }, end: { '': 3 }
 *
 * as opposed to
 *
 *   start: { '': MinKey }, end: { '': 3 }
 *
 * Suppose instead that the key pattern is { a: 1 }, with the same 'minObj' and 'maxObj'
 * (that is, an empty object and { a: 3 } respectively). In this case, { a: 3 } > MinKey,
 * which means that we use range [{'': MinKey}, {'': 3}]. The proper 'minObj' in this case is
 * MinKey, whereas in the previous example it was MaxKey.
 *
 * If 'minObj' is non-empty, then all we do is strip its field names (because index keys always
 * have empty field names).
 */
static BSONObj finishMinObj(const IndexEntry& indexEntry,
                            const BSONObj& minObj,
                            const BSONObj& maxObj) {
    if (minObj.isEmpty()) {
        BSONObjBuilder ret;
        for (auto key : indexEntry.keyPattern) {
            if (!key.isNumber() || key.numberInt() > 0) {
                ret.appendMinKey("");
            } else {
                ret.appendMaxKey("");
            }
        }
        return ret.obj();
    } else {
        return stripFieldNamesAndApplyCollation(minObj, indexEntry.collator);
    }
}

/**
 * "Finishes" the max object for the $max query option by filling in an empty object with
 * MinKey/MaxKey and stripping field names. Also translates keys according to the collation, if
 * necessary.
 *
 * See comment for finishMinObj() for why we need both 'minObj' and 'maxObj'.
 */
static BSONObj finishMaxObj(const IndexEntry& indexEntry,
                            const BSONObj& minObj,
                            const BSONObj& maxObj) {
    if (maxObj.isEmpty()) {
        BSONObjBuilder ret;
        for (auto key : indexEntry.keyPattern) {
            if (!key.isNumber() || key.numberInt() > 0) {
                ret.appendMaxKey("");
            } else {
                ret.appendMinKey("");
            }
        }
        return ret.obj();
    } else {
        return stripFieldNamesAndApplyCollation(maxObj, indexEntry.collator);
    }
}

/**
 * Determine the direction of the scan needed for the query. Defaults to 1 unless this is a
 * clustered collection and we have a sort that can be provided by the clustered index.
 */
int determineCollscanDirection(const CanonicalQuery& query, const QueryPlannerParams& params) {
    return QueryPlannerCommon::determineClusteredScanDirection(
               query, params.clusteredInfo, params.clusteredCollectionCollator)
        .value_or(1);
}

/**
 * Try build EOF solution if applicable.
 *
 * If it is known that this query cannot match any documents, and is not on a "special" collection,
 * we can use an EOF node safely.
 *
 * returns (possibly null) solution
 */
std::unique_ptr<QuerySolution> tryEofSoln(const CanonicalQuery& query) {
    if (!query.getPrimaryMatchExpression()->isTriviallyFalse()) {
        // Query is not trivially false; it could actually match documents.
        return nullptr;
    }
    const auto& nss = query.nss();

    // Return EOF solution for trivially false expressions.
    // Unless the query is against Oplog (change streams) because in such cases we still need the
    // scan to happen to advance the visibility timestamp and resume token.
    if (nss.isOplog()) {
        return nullptr;
    }
    auto soln = std::make_unique<QuerySolution>();
    soln->setRoot(std::make_unique<EofNode>(eof_node::EOFType::PredicateEvalsToFalse));
    return soln;
}

std::unique_ptr<QuerySolution> buildCollscanSoln(const CanonicalQuery& query,
                                                 bool tailable,
                                                 const QueryPlannerParams& params,
                                                 boost::optional<int> direction = boost::none) {
    std::unique_ptr<QuerySolutionNode> solnRoot(QueryPlannerAccess::makeCollectionScan(
        query,
        tailable,
        params,
        direction.value_or(determineCollscanDirection(query, params)),
        query.getPrimaryMatchExpression()));
    return QueryPlannerAnalysis::analyzeDataAccess(query, params, std::move(solnRoot));
}

std::unique_ptr<QuerySolution> buildVirtScanSoln(const std::vector<BSONArray>& docs,
                                                 bool hasRecordId,
                                                 const BSONObj& indexKeyPattern,
                                                 const CanonicalQuery& query,
                                                 const QueryPlannerParams& params) {
    const auto kScanType = indexKeyPattern.isEmpty() ? VirtualScanNode::ScanType::kCollScan
                                                     : VirtualScanNode::ScanType::kIxscan;

    std::unique_ptr<QuerySolutionNode> solnRoot =
        std::make_unique<VirtualScanNode>(docs, kScanType, hasRecordId);
    solnRoot->filter = query.getPrimaryMatchExpression()->clone();

    return QueryPlannerAnalysis::analyzeDataAccess(query, params, std::move(solnRoot));
}

std::unique_ptr<QuerySolution> buildWholeIXSoln(
    const IndexEntry& index,
    const CanonicalQuery& query,
    const QueryPlannerIXSelect::QueryContext& queryContext,
    const QueryPlannerParams& params,
    const boost::optional<int>& direction = boost::none) {
    tassert(6499400,
            "Cannot pass both an explicit direction and a traversal preference",
            !(direction.has_value() && params.traversalPreference));
    std::unique_ptr<QuerySolutionNode> solnRoot(QueryPlannerAccess::scanWholeIndex(
        index, query, queryContext, params, direction.value_or(1)));
    return QueryPlannerAnalysis::analyzeDataAccess(query, params, std::move(solnRoot));
}

StatusWith<std::unique_ptr<PlanCacheIndexTree>> QueryPlanner::cacheDataFromTaggedTree(
    const MatchExpression* const taggedTree, const vector<IndexEntry>& relevantIndices) {
    if (!taggedTree) {
        return Status(ErrorCodes::BadValue, "Cannot produce cache data: tree is NULL.");
    }

    auto indexTree = std::make_unique<PlanCacheIndexTree>();

    if (taggedTree->getTag() &&
        taggedTree->getTag()->getType() == MatchExpression::TagData::Type::IndexTag) {
        IndexTag* itag = indexTagCast<IndexTag>(taggedTree->getTag());
        if (itag->index >= relevantIndices.size()) {
            str::stream ss;
            ss << "Index number is " << itag->index << " but there are only "
               << relevantIndices.size() << " relevant indices.";
            return Status(ErrorCodes::BadValue, ss);
        }

        // Make sure not to cache solutions which use '2d' indices.
        // A 2d index that doesn't wrap on one query may wrap on another, so we have to
        // check that the index is OK with the predicate. The only thing we have to do
        // this for is 2d.  For now it's easier to move ahead if we don't cache 2d.
        //
        // TODO SERVER-122499: revisit with a post-cached-index-assignment compatibility check
        if (is2DIndex(relevantIndices[itag->index].keyPattern)) {
            return Status(ErrorCodes::BadValue, "can't cache '2d' index");
        }

        IndexEntry* ientry = new IndexEntry(relevantIndices[itag->index]);
        indexTree->entry.reset(ientry);
        indexTree->index_pos = itag->pos;
        indexTree->canCombineBounds = itag->canCombineBounds;
    } else if (taggedTree->getTag() &&
               taggedTree->getTag()->getType() == MatchExpression::TagData::Type::OrPushdownTag) {
        OrPushdownTag* orPushdownTag = indexTagCast<OrPushdownTag>(taggedTree->getTag());

        if (orPushdownTag->getIndexTag()) {
            const IndexTag* itag = indexTagCast<const IndexTag>(orPushdownTag->getIndexTag());

            if (is2DIndex(relevantIndices[itag->index].keyPattern)) {
                return Status(ErrorCodes::BadValue, "can't cache '2d' index");
            }

            std::unique_ptr<IndexEntry> indexEntry =
                std::make_unique<IndexEntry>(relevantIndices[itag->index]);
            indexTree->entry = std::move(indexEntry);
            indexTree->index_pos = itag->pos;
            indexTree->canCombineBounds = itag->canCombineBounds;
        }

        for (const auto& dest : orPushdownTag->getDestinations()) {
            IndexTag* indexTag = checked_cast<IndexTag*>(dest.tagData.get());
            PlanCacheIndexTree::OrPushdown orPushdown{relevantIndices[indexTag->index].identifier,
                                                      indexTag->pos,
                                                      indexTag->canCombineBounds,
                                                      dest.route};
            indexTree->orPushdowns.push_back(std::move(orPushdown));
        }
    }

    for (size_t i = 0; i < taggedTree->numChildren(); ++i) {
        MatchExpression* taggedChild = taggedTree->getChild(i);
        auto statusWithTree = cacheDataFromTaggedTree(taggedChild, relevantIndices);
        if (!statusWithTree.isOK()) {
            return statusWithTree.getStatus();
        }
        indexTree->children.push_back(std::move(statusWithTree.getValue()));
    }

    return {std::move(indexTree)};
}

// static
Status QueryPlanner::tagAccordingToCache(MatchExpression* filter,
                                         const PlanCacheIndexTree* const indexTree,
                                         const std::map<IndexEntry::Identifier, size_t>& indexMap) {
    if (nullptr == filter) {
        return Status(ErrorCodes::NoQueryExecutionPlans, "Cannot tag tree: filter is NULL.");
    }
    if (nullptr == indexTree) {
        return Status(ErrorCodes::NoQueryExecutionPlans, "Cannot tag tree: indexTree is NULL.");
    }

    // We're tagging the tree here, so it shouldn't have
    // any tags hanging off yet.
    MONGO_verify(nullptr == filter->getTag());

    if (filter->numChildren() != indexTree->children.size()) {
        str::stream ss;
        ss << "Cache topology and query did not match: "
           << "query has " << filter->numChildren() << " children "
           << "and cache has " << indexTree->children.size() << " children.";
        return Status(ErrorCodes::NoQueryExecutionPlans, ss);
    }

    // Continue the depth-first tree traversal.
    for (size_t i = 0; i < filter->numChildren(); ++i) {
        Status s = tagAccordingToCache(filter->getChild(i), indexTree->children[i].get(), indexMap);
        if (!s.isOK()) {
            return s;
        }
    }

    if (!indexTree->orPushdowns.empty()) {
        filter->setTag(new OrPushdownTag());
        OrPushdownTag* orPushdownTag = indexTagCast<OrPushdownTag>(filter->getTag());
        for (const auto& orPushdown : indexTree->orPushdowns) {
            auto index = indexMap.find(orPushdown.indexEntryId);
            if (index == indexMap.end()) {
                return Status(ErrorCodes::NoQueryExecutionPlans,
                              str::stream() << "Did not find index: " << orPushdown.indexEntryId);
            }
            OrPushdownTag::Destination dest;
            dest.route = orPushdown.route;
            dest.tagData = std::make_unique<IndexTag>(
                index->second, orPushdown.position, orPushdown.canCombineBounds);
            orPushdownTag->addDestination(std::move(dest));
        }
    }

    if (indexTree->entry.get()) {
        const auto got = indexMap.find(indexTree->entry->identifier);
        if (got == indexMap.end()) {
            str::stream ss;
            ss << "Did not find index with name: " << indexTree->entry->identifier.catalogName;
            return Status(ErrorCodes::NoQueryExecutionPlans, ss);
        }
        if (filter->getTag()) {
            OrPushdownTag* orPushdownTag = indexTagCast<OrPushdownTag>(filter->getTag());
            orPushdownTag->setIndexTag(
                new IndexTag(got->second, indexTree->index_pos, indexTree->canCombineBounds));
        } else {
            filter->setTag(
                new IndexTag(got->second, indexTree->index_pos, indexTree->canCombineBounds));
        }
    }

    return Status::OK();
}

StatusWith<std::unique_ptr<QuerySolution>> QueryPlanner::planFromCache(
    const CanonicalQuery& query,
    const QueryPlannerParams& params,
    const SolutionCacheData& solnCacheData) {
    // Create an RAII object that prints the cached plan in the case of a tassert or crash.
    ScopedDebugInfo planCacheDiagnostics(
        "PlanCacheDiagnostics", diagnostic_printers::PlanCacheDiagnosticPrinter{solnCacheData});

    if (auto scoped = planFromCacheAlwaysFails.scoped();
        MONGO_unlikely(scoped.isActive())) {  // NOLINT
        tasserted(9319600, "Hit planFromCacheAlwaysFails fail point");
    }

    // A query not suitable for caching should not have made its way into the cache. The exception
    // is if `internalQueryDisablePlanCache` was enabled after a cache entry was made. Enabling this
    // knob blocks new cache entries from being inserted and blocks existing entries from
    // being retrieved, meaning that in the exception case we would end up in a state where a query
    // should not be cached, but is in the cache. This is why we check the knob.
    dassert(query.getExpCtx()->getQueryKnobConfiguration().getDisablePlanCache() ||
            shouldCacheQuery(query));

    if (SolutionCacheData::WHOLE_IXSCAN_SOLN == solnCacheData.solnType) {
        // The solution can be constructed by a scan over the entire index.
        auto soln = buildWholeIXSoln(*solnCacheData.tree->entry,
                                     query,
                                     {.collator = query.getCollator()},
                                     params,
                                     solnCacheData.wholeIXSolnDir);
        if (!soln) {
            return Status(ErrorCodes::NoQueryExecutionPlans,
                          "plan cache error: soln that uses index to provide sort");
        } else {
            return {std::move(soln)};
        }
    } else if (SolutionCacheData::COLLSCAN_SOLN == solnCacheData.solnType) {
        // The cached solution is a collection scan. We don't cache collscans
        // with tailable==true, hence the false below.
        auto soln = buildCollscanSoln(query, false, params, solnCacheData.wholeIXSolnDir);
        if (!soln) {
            return Status(ErrorCodes::NoQueryExecutionPlans,
                          "plan cache error: collection scan soln");
        }
        // Re-check COLLECTION_EXCEEDS_SCAN_BYTES on cache replay so that setting the parameter at
        // runtime takes effect even for queries whose COLLSCAN was already cached.
        if (rejectsUnboundedCollscan(query, params, soln.get())) {
            if (QueryPlannerCommon::isMaxEstimatedScanBytesDryRun(params.mainCollectionInfo)) {
                if (query.getExpCtx()->tryClaimMaxEstimatedScanBytesMetric()) {
                    LOGV2(10130231,
                          "maxEstimatedScanBytesDryRun: query would be rejected by "
                          "maxEstimatedScanBytes",
                          "namespace"_attr = query.nss().toStringForErrorMsg(),
                          "estimatedSize"_attr =
                              params.mainCollectionInfo.maxEstimatedScanBytesCollectionSize,
                          "threshold"_attr =
                              params.mainCollectionInfo.maxEstimatedScanBytesThreshold);
                    maxEstimatedScanBytesMetrics::maxEstimatedScanDryRunWouldReject.increment();
                }
            } else {
                if (query.getExpCtx()->tryClaimMaxEstimatedScanBytesMetric()) {
                    LOGV2_DEBUG(
                        13466400,
                        maxEstimatedScanBytesRejectionLogSeverity(query.nss().toStringForErrorMsg())
                            .toInt(),
                        "Query rejected by maxEstimatedScanBytes: plan requires an unbounded "
                        "COLLSCAN on a collection that exceeds the configured size threshold",
                        "namespace"_attr = query.nss().toStringForErrorMsg(),
                        "estimatedSize"_attr =
                            params.mainCollectionInfo.maxEstimatedScanBytesCollectionSize,
                        "threshold"_attr =
                            params.mainCollectionInfo.maxEstimatedScanBytesThreshold);
                    maxEstimatedScanBytesMetrics::maxEstimatedScanRejected.increment();
                }
                return Status(
                    ErrorCodes::NoQueryExecutionPlans,
                    "Query rejected by maxEstimatedScanBytes: plan requires an unbounded "
                    "COLLSCAN on a collection that exceeds the configured size threshold");
            }
        }
        return {std::move(soln)};
    } else if (SolutionCacheData::VIRTSCAN_SOLN == solnCacheData.solnType) {
        tassert(9049200,
                "Constructing a virtual scan plan from cache requires 'VirtualScanCacheData",
                solnCacheData.virtualScanData);
        const VirtualScanCacheData& vscd = *solnCacheData.virtualScanData;
        auto soln =
            buildVirtScanSoln(vscd.docs, vscd.hasRecordId, vscd.indexKeyPattern, query, params);
        if (!soln) {
            return Status(ErrorCodes::NoQueryExecutionPlans, "plan cache error: virtual scan soln");
        } else {
            return {std::move(soln)};
        }
    }

    // SolutionCacheData::USE_TAGS_SOLN == cacheData->solnType
    // If we're here then this is neither the whole index scan or collection scan
    // cases, and we proceed by using the PlanCacheIndexTree to tag the query tree.

    // Create a copy of the expression tree.  We use cachedSoln to annotate this with indices.
    unique_ptr<MatchExpression> clone = query.getPrimaryMatchExpression()->clone();

    LOGV2_DEBUG(20963,
                5,
                "Tagging the match expression according to cache data",
                "filter"_attr = redact(clone->debugString()),
                "cacheData"_attr = redact(solnCacheData.toString()));

    RelevantFieldIndexMap fields;
    QueryPlannerIXSelect::getFields(query.getPrimaryMatchExpression(), &fields);
    // We will not cache queries with 'hint'.
    std::vector<IndexEntry> expandedIndexes = QueryPlannerIXSelect::expandIndexes(
        fields, params.mainCollectionInfo.indexes, /*hintedIndexBson=*/false);

    // Map from index name to index number.
    std::map<IndexEntry::Identifier, size_t> indexMap;
    for (size_t i = 0; i < expandedIndexes.size(); ++i) {
        const IndexEntry& ie = expandedIndexes[i];
        const auto [it, success] = indexMap.insert(std::make_pair(ie.identifier, i));
        // Be sure the key was not already in the map.
        tassert(11321035,
                fmt::format("Failed to map index identifier {} to indexNumber {} because a mapping "
                            "to {} already existed",
                            ie.identifier.toString(),
                            i,
                            it->second),
                success);
        LOGV2_DEBUG(20964,
                    5,
                    "Index mapping: number and identifier",
                    "indexNumber"_attr = i,
                    "id"_attr = ie.identifier);
    }

    Status s = tagAccordingToCache(clone.get(), solnCacheData.tree.get(), indexMap);
    if (!s.isOK()) {
        return s;
    }

    // Must be performed before nodes are sorted in prepareForAccessPlanning(). See
    // QueryPlanner::plan() for details.
    const auto taggedMatchExpressionHash = hashTaggedMatchExpression(clone.get(), expandedIndexes);

    // The MatchExpression tree is in canonical order. We must order the nodes for access
    // planning.
    prepareForAccessPlanning(clone.get());

    LOGV2_DEBUG(20965, 5, "Tagged tree", "tree"_attr = redact(clone->debugString()));

    // Use the cached index assignments to build solnRoot.
    std::unique_ptr<QuerySolutionNode> solnRoot(QueryPlannerAccess::buildIndexedDataAccess(
        query, std::move(clone), expandedIndexes, params));

    if (!solnRoot) {
        return Status(ErrorCodes::NoQueryExecutionPlans,
                      str::stream() << "Failed to create data access plan from cache. Query: "
                                    << query.toStringShortForErrorMsg());
    }

    auto soln = QueryPlannerAnalysis::analyzeDataAccess(query, params, std::move(solnRoot));
    if (!soln) {
        return Status(ErrorCodes::NoQueryExecutionPlans,
                      str::stream() << "Failed to analyze plan from cache. Query: "
                                    << query.toStringShortForErrorMsg());
    }

    soln->taggedMatchExpressionHash = taggedMatchExpressionHash;

    LOGV2_DEBUG(20966,
                5,
                "Planner: solution constructed from the cache",
                "solution"_attr = redact(soln->toString()));
    return {std::move(soln)};
}

/**
 * For some reason this type is hard to construct inline and keep the compiler happy. Convenience
 * helper to do so since we do it a couple times.
 */
StatusWith<std::vector<std::unique_ptr<QuerySolution>>> singleSolution(
    std::unique_ptr<QuerySolution> soln) {
    std::vector<std::unique_ptr<QuerySolution>> out;
    out.push_back(std::move(soln));
    return {std::move(out)};
}

// If no table scan option is set the planner may not return any plan containing a collection scan.
// Yet clusteredIdxScans are still allowed as they are not a full collection scan but a bounded
// collection scan.
bool noTableScan(const QueryPlannerParams& params) {
    return (params.mainCollectionInfo.options & QueryPlannerParams::NO_TABLE_SCAN);
}

// Used internally if the planner should also avoid retruning a plan containing a clusteredIDX scan.
bool noTableAndClusteredIDXScan(const QueryPlannerParams& params) {
    return (params.mainCollectionInfo.options & QueryPlannerParams::STRICT_NO_TABLE_SCAN);
}

bool isClusteredScan(QuerySolutionNode* node) {
    if (node->getType() == STAGE_COLLSCAN) {
        auto collectionScanSolnNode = dynamic_cast<CollectionScanNode*>(node);
        return (collectionScanSolnNode->doClusteredCollectionScanClassic() ||
                collectionScanSolnNode->doClusteredCollectionScanSbe());
    }
    return false;
}

// Check if this is a real coll scan or a hidden ClusteredIDX scan.
bool isClusteredIDXScanSoln(QuerySolution* collscanSoln) {
    if (collscanSoln->root()->getType() == STAGE_SHARDING_FILTER) {
        auto child = collscanSoln->root()->children.begin();
        return isClusteredScan(child->get());
    }
    if (collscanSoln->root()->getType() == STAGE_COLLSCAN) {
        return isClusteredScan(collscanSoln->root());
    }
    return false;
}

bool rejectsUnboundedCollscan(const CanonicalQuery& query,
                              const QueryPlannerParams& params,
                              QuerySolution* soln) {
    return (params.mainCollectionInfo.options &
            QueryPlannerParams::COLLECTION_EXCEEDS_SCAN_BYTES) &&
        !isClusteredIDXScanSoln(soln) && !QueryPlannerCommon::hasEffectiveLimit(query);
}

StatusWith<std::vector<std::unique_ptr<QuerySolution>>> attemptCollectionScan(
    const CanonicalQuery& query, bool isTailable, const QueryPlannerParams& params) {
    if (auto soln = tryEofSoln(query)) {
        return singleSolution(std::move(soln));
    }
    if (noTableScan(params)) {
        return Status(ErrorCodes::NoQueryExecutionPlans,
                      "not allowed to output a collection scan because 'notablescan' is enabled");
    }
    auto soln = buildCollscanSoln(query, isTailable, params);
    // Check COLLECTION_EXCEEDS_SCAN_BYTES after building the solution to exempt bounded clustered
    // scans (minRecord/maxRecord) and resumeScanPoint from rejection.
    if (soln && rejectsUnboundedCollscan(query, params, soln.get())) {
        if (QueryPlannerCommon::isMaxEstimatedScanBytesDryRun(params.mainCollectionInfo)) {
            if (query.getExpCtx()->tryClaimMaxEstimatedScanBytesMetric()) {
                LOGV2(10130232,
                      "maxEstimatedScanBytesDryRun: query would be rejected by "
                      "maxEstimatedScanBytes",
                      "namespace"_attr = query.nss().toStringForErrorMsg(),
                      "estimatedSize"_attr =
                          params.mainCollectionInfo.maxEstimatedScanBytesCollectionSize,
                      "threshold"_attr = params.mainCollectionInfo.maxEstimatedScanBytesThreshold);
                maxEstimatedScanBytesMetrics::maxEstimatedScanDryRunWouldReject.increment();
            }
        } else {
            if (query.getExpCtx()->tryClaimMaxEstimatedScanBytesMetric()) {
                LOGV2_DEBUG(
                    13466401,
                    maxEstimatedScanBytesRejectionLogSeverity(query.nss().toStringForErrorMsg())
                        .toInt(),
                    "Query rejected by maxEstimatedScanBytes: plan requires an unbounded "
                    "COLLSCAN on a collection that exceeds the configured size threshold",
                    "namespace"_attr = query.nss().toStringForErrorMsg(),
                    "estimatedSize"_attr =
                        params.mainCollectionInfo.maxEstimatedScanBytesCollectionSize,
                    "threshold"_attr = params.mainCollectionInfo.maxEstimatedScanBytesThreshold);
                maxEstimatedScanBytesMetrics::maxEstimatedScanRejected.increment();
            }
            return Status(ErrorCodes::NoQueryExecutionPlans,
                          "Query rejected by maxEstimatedScanBytes: plan requires an unbounded "
                          "COLLSCAN on a collection that exceeds the configured size threshold");
        }
    }
    if (soln) {
        return singleSolution(std::move(soln));
    }
    return Status(ErrorCodes::NoQueryExecutionPlans, "Failed to build collection scan soln");
}

StatusWith<std::vector<std::unique_ptr<QuerySolution>>> handleNaturalHint(
    const CanonicalQuery& query,
    const QueryPlannerParams& params,
    BSONElement naturalHint,
    bool isTailable) {
    // The hint can be {$natural: +/-1}. If this happens, output a collscan. We expect any
    // $natural sort to have been normalized to a $natural hint upstream. Additionally, if
    // the hint matches the collection's cluster key, we also output a collscan utilizing
    // the cluster key.

    // Perform validation specific to $natural.
    LOGV2_DEBUG(20969, 5, "Forcing a table scan due to hinted $natural");
    if (!query.getFindCommandRequest().getMin().isEmpty() ||
        !query.getFindCommandRequest().getMax().isEmpty()) {
        return Status(ErrorCodes::NoQueryExecutionPlans,
                      "min and max are incompatible with $natural");
    }
    auto result = attemptCollectionScan(query, isTailable, params);
    if (result.isOK()) {
        return result;
    }
    return result.getStatus().withContext("could not force a collection scan with a $natural hint");
}

StatusWith<std::vector<std::unique_ptr<QuerySolution>>> handleClusteredScanHint(
    const CanonicalQuery& query, const QueryPlannerParams& params, bool isTailable) {
    // Perform validation specific to hinting on a cluster key.
    BSONObj minObj = query.getFindCommandRequest().getMin();
    BSONObj maxObj = query.getFindCommandRequest().getMax();

    const auto clusterKey = params.clusteredInfo->getIndexSpec().getKey();

    // Check if the query collator is compatible with the collection collator for the
    // provided min and max values.
    if ((!minObj.isEmpty() &&
         !indexCompatibleMaxMin(
             minObj, query.getCollator(), params.clusteredCollectionCollator, clusterKey)) ||
        (!maxObj.isEmpty() &&
         !indexCompatibleMaxMin(
             maxObj, query.getCollator(), params.clusteredCollectionCollator, clusterKey))) {
        return Status(ErrorCodes::Error(6137400),
                      "The clustered index is not compatible with the values provided "
                      "for min/max due to the query collation");
    }

    auto wellSorted = [&minObj, &maxObj, collator = query.getCollator()]() {
        if (collator) {
            auto min = stripFieldNamesAndApplyCollation(minObj, collator);
            auto max = stripFieldNamesAndApplyCollation(maxObj, collator);
            return min.woCompare(max) < 0;
        } else {
            return minObj.woCompare(maxObj) < 0;
        }
    };
    if (!minObj.isEmpty() && !maxObj.isEmpty() && !wellSorted()) {
        return Status(ErrorCodes::Error(6137401), "max() must be greater than min()");
    }
    return attemptCollectionScan(query, isTailable, params);
}

/**
 * Extends the candidate plan set with additional plans that the main PlanEnumerator doesn't
 * generate. This includes index-provided sort plans, covered projection plans, covered distinct
 * scan plans, and $search solutions. The potential extra plans are added to 'out'.
 */
void extendCandidatePlans(const CanonicalQuery& query,
                          const QueryPlannerParams& params,
                          const std::vector<IndexEntry>& fullIndexList,
                          const std::vector<IndexEntry>& relevantIndices,
                          bool hasHint,
                          QueryPlannerIXSelect::QueryContext queryContext,
                          ce::TopLevelSampleFields* relevantIndexOutput,
                          boost::optional<bool&> hasRelevantMultikeyIndex,
                          std::vector<std::unique_ptr<QuerySolution>>& out) {
    const bool isDistinctMultiplanningEnabled =
        query.getExpCtx()->isFeatureFlagShardFilteringDistinctScanEnabled();
    const auto& sortPattern = query.getSortPattern();
    const auto& sortRequirementForDistinct =
        query.getDistinct() ? query.getDistinct()->getSortRequirement() : boost::none;

    // If a sort order is requested, there may be an index that provides it, even if that
    // index is not over any predicates in the query. When planning a distinct scan query, a
    // sort might be required even when the query doesn't have an actual sort.
    if ((sortPattern || sortRequirementForDistinct) &&
        !QueryPlannerCommon::hasNode(query.getPrimaryMatchExpression(),
                                     MatchExpression::GEO_NEAR) &&
        !QueryPlannerCommon::hasNode(query.getPrimaryMatchExpression(), MatchExpression::TEXT)) {
        // See if we have a sort provided from an index already.
        // This is implied by the presence of a non-blocking solution.
        bool usingIndexToSort = false;
        for (size_t i = 0; i < out.size(); ++i) {
            auto soln = out[i].get();
            if (!soln->hasBlockingStage) {
                usingIndexToSort = true;
                break;
            }
        }

        if (!usingIndexToSort || !sortPattern) {
            for (size_t i = 0; i < fullIndexList.size(); ++i) {
                const IndexEntry& index = fullIndexList[i];
                // Only a regular index or the non-hashed prefix of a compound hashed index can
                // be used to provide a sort. In addition, the index needs to be a non-sparse
                // index.
                //
                // TODO SERVER-122500: Sparse indexes can't normally provide a sort, because
                // non-indexed documents could potentially be missing from the result set.  However,
                // if the query predicate can be used to guarantee that all documents to be returned
                // are indexed, then the index should be able to provide the sort.
                //
                // For example:
                // - Sparse index {a: 1, b: 1} should be able to provide a sort for
                //   find({b: 1}).sort({a: 1}).  SERVER-13908.
                // - Index {a: 1, b: "2dsphere"} (which is "geo-sparse", if
                //   2dsphereIndexVersion=2) should be able to provide a sort for
                //   find({b: GEO}).sort({a:1}).  SERVER-10801.
                if (index.type != INDEX_BTREE && index.type != INDEX_HASHED) {
                    continue;
                }
                if (index.sparse) {
                    continue;
                }

                // If the index collation differs from the query collation, the index should not
                // be used to provide a sort, because strings will be ordered incorrectly.
                if (!CollatorInterface::collatorsMatch(index.collator, query.getCollator())) {
                    continue;
                }

                // Partial indexes can only be used to provide a sort only if the query
                // predicate is compatible.
                if (index.filterExpr &&
                    !expression::isSubsetOf(query.getPrimaryMatchExpression(), index.filterExpr)) {
                    continue;
                }

                auto addPlansWithIndexProvidedSort = [&](const BSONObj& kp, const int direction) {
                    const bool providesSort =
                        sortPattern && QueryPlannerCommon::providesSort(query, kp);
                    if (!providesSort &&
                        !QueryPlannerCommon::providesSortRequirementForDistinct(query.getDistinct(),
                                                                                kp)) {
                        return;
                    }

                    LOGV2_DEBUG(
                        20981, 5, "Planner: outputting soln that uses index to provide sort");
                    auto index = fullIndexList[i];
                    auto soln = buildWholeIXSoln(index, query, queryContext, params, direction);
                    // If the solution was created to satisfy a sort requirement for distinct scan,
                    // ensure we have a distinct scan plan.
                    if (soln && (providesSort || soln->hasNode(STAGE_DISTINCT_SCAN))) {
                        if (relevantIndexOutput) {
                            // We generated a plan that used an index that was not over any of the
                            // predicates in the query and thus not in the list of relevantIndices.
                            // As a result, we need to add the fields of this index to the
                            // relevantIndexOutput set.
                            cost_based_ranker::addFieldsToRelevantIndexOutput(index,
                                                                              *relevantIndexOutput);
                        }
                        if (hasRelevantMultikeyIndex) {
                            *hasRelevantMultikeyIndex |= index.multikey;
                        }
                        PlanCacheIndexTree* indexTree = new PlanCacheIndexTree();
                        indexTree->setIndexEntry(fullIndexList[i]);
                        SolutionCacheData* scd = new SolutionCacheData();
                        scd->tree.reset(indexTree);
                        scd->solnType = SolutionCacheData::WHOLE_IXSCAN_SOLN;
                        scd->wholeIXSolnDir = direction;

                        soln->cacheData.reset(scd);
                        out.push_back(std::move(soln));
                    }
                };

                const BSONObj kp = QueryPlannerAnalysis::getSortPattern(index.keyPattern);
                addPlansWithIndexProvidedSort(kp, 1);
                addPlansWithIndexProvidedSort(QueryPlannerCommon::reverseSortObj(kp), -1);
            }
        }
    }

    // If a projection exists, there may be an index that allows for a covered plan, even if
    // none were considered earlier.
    const auto projection = query.getProj();
    if (params.mainCollectionInfo.options & QueryPlannerParams::GENERATE_COVERED_IXSCANS &&
        out.size() == 0 && query.getQueryObj().isEmpty() && projection &&
        !projection->requiresDocument()) {

        const auto* indicesToConsider = hasHint ? &relevantIndices : &fullIndexList;
        for (auto&& index : *indicesToConsider) {
            if (index.type != INDEX_BTREE || index.multikey || index.sparse || index.filterExpr ||
                !CollatorInterface::collatorsMatch(index.collator, query.getCollator())) {
                continue;
            }

            auto soln = buildWholeIXSoln(
                index,
                query,
                queryContext,
                // TODO SERVER-87683 Investigate why empty parameters are used instead of 'params'.
                QueryPlannerParams{
                    QueryPlannerParams::ArgsForTest{},
                });
            if (soln && !soln->root()->fetched()) {
                LOGV2_DEBUG(
                    20983, 5, "Planner: outputting soln that uses index to provide projection");
                if (relevantIndexOutput) {
                    // We generated a plan that used an index that was not over any of the
                    // predicates in the query and thus not in the list of relevantIndices used.
                    // As a result, we need to add the fields of this index to the
                    // relevantIndexOutput set.
                    cost_based_ranker::addFieldsToRelevantIndexOutput(index, *relevantIndexOutput);
                }
                if (hasRelevantMultikeyIndex) {
                    *hasRelevantMultikeyIndex |= index.multikey;
                }
                PlanCacheIndexTree* indexTree = new PlanCacheIndexTree();
                indexTree->setIndexEntry(index);

                SolutionCacheData* scd = new SolutionCacheData();
                scd->tree.reset(indexTree);
                scd->solnType = SolutionCacheData::WHOLE_IXSCAN_SOLN;
                scd->wholeIXSolnDir = 1;
                soln->cacheData.reset(scd);

                out.push_back(std::move(soln));
                break;
            }
        }
    }

    // Distinct queries can benefit from an index even without a sort or filter present. Without
    // these, the previous steps don't consider any indexed plans, so we try to generate a covered
    // distinct scan here. The direction of the index doesn't matter in this case.
    if (isDistinctMultiplanningEnabled && query.getDistinct() &&
        query.getFindCommandRequest().getFilter().isEmpty() && !sortPattern &&
        !sortRequirementForDistinct) {

        auto soln = constructCoveredDistinctScan(query, params, *query.getDistinct());
        if (soln) {
            out.push_back(std::move(soln));
        }
    }
}

StatusWith<std::vector<std::unique_ptr<QuerySolution>>> QueryPlanner::plan(
    const CanonicalQuery& query,
    const QueryPlannerParams& params,
    ce::TopLevelSampleFields* relevantIndexOutput,
    boost::optional<bool&> hasRelevantMultikeyIndex,
    bool includeCBROnlyPlans) {
    LOGV2_DEBUG(20967,
                5,
                "Beginning planning",
                "options"_attr = optionString(params.mainCollectionInfo.options),
                "query"_attr = redact(query.toString()));

    if (auto scoped = queryPlannerAlwaysFails.scoped(); MONGO_unlikely(scoped.isActive())) {
        if (!scoped.getData().hasField("namespace") ||
            scoped.getData().getStringField("namespace") ==
                NamespaceStringUtil::serialize(query.nss(), SerializationContext::stateDefault())) {
            tasserted(9656400, "Hit queryPlannerAlwaysFails fail point");
        }
    }

    for (size_t i = 0; i < params.mainCollectionInfo.indexes.size(); ++i) {
        LOGV2_DEBUG(20968,
                    5,
                    "Index number and details",
                    "indexNumber"_attr = i,
                    "index"_attr = params.mainCollectionInfo.indexes[i].toString());
    }

    const bool isTailable = query.getFindCommandRequest().getTailable();

    // If the query requests a tailable cursor, the only solution is a collscan + filter with
    // tailable set on the collscan.
    if (isTailable) {
        auto collScanResult = attemptCollectionScan(query, isTailable, params);
        if (collScanResult.isOK()) {
            return collScanResult;
        }
        return collScanResult.getStatus().withContext(
            "query is tailable so must do a collection scan");
    }

    // Hints require us to only consider the hinted index. If index filters in the query settings
    // were used to override the allowed indices for planning, we should not use the hinted index
    // requested in the query.
    boost::optional<BSONObj> hintedIndexBson = boost::none;
    if (!params.indexFiltersApplied && !params.querySettingsApplied) {
        if (auto hintObj = query.getFindCommandRequest().getHint(); !hintObj.isEmpty()) {
            if (params.mainCollectionInfo.stats.isTimeseries &&
                hintObj.firstElement().valueStringDataSafe() == IndexConstants::kIdIndexName) {
                // The index name '_id_' is reserved for the _id index on the underlying buckets
                // collection of a timeseries collection. The user will never be able to specify the
                // _id index name '_id_' in the hint.
                return Status(ErrorCodes::BadValue,
                              "cannot hint on '_id_' for timeseries collections");
            } else {
                hintedIndexBson = hintObj;
            }
        }
    }

    // geoNear and text queries *require* an index.
    // Also, if a hint is specified it indicates that we MUST use it.
    bool mustUseIndexedPlan =
        QueryPlannerCommon::hasNode(query.getPrimaryMatchExpression(), MatchExpression::GEO_NEAR) ||
        QueryPlannerCommon::hasNode(query.getPrimaryMatchExpression(), MatchExpression::TEXT) ||
        hintedIndexBson;

    if (hintedIndexBson) {
        // If we have a hint, check if it matches any "special" index before proceeding.
        const auto& hintObj = *hintedIndexBson;
        if (const auto naturalHint = hintObj[query_request_helper::kNaturalSortField]) {
            return handleNaturalHint(query, params, naturalHint, isTailable);
        } else if (hintMatchesClusterKey(params.clusteredInfo, hintObj)) {
            return handleClusteredScanHint(query, params, isTailable);
        }
    }

    // Either the list of indices passed in by the caller, or the list of indices filtered
    // according to the hint. This list is later expanded in order to allow the planner to
    // handle wildcard indexes.
    std::vector<IndexEntry> fullIndexList;

    // Will hold a copy of the index entry chosen by the hint.
    boost::optional<IndexEntry> hintedIndexEntry;
    if (!hintedIndexBson) {
        fullIndexList = params.mainCollectionInfo.indexes;
    } else {
        fullIndexList = QueryPlannerIXSelect::findIndexesByHint(*hintedIndexBson,
                                                                params.mainCollectionInfo.indexes);

        if (fullIndexList.empty()) {
            return Status(ErrorCodes::BadValue,
                          "hint provided does not correspond to an existing index");
        }
        if (fullIndexList.size() > 1) {
            return Status(ErrorCodes::IndexNotFound,
                          str::stream()
                              << "Hint matched multiple indexes, "
                              << "must hint by index name. Matched: " << fullIndexList[0].toString()
                              << " and " << fullIndexList[1].toString());
        }

        hintedIndexEntry.emplace(fullIndexList.front());
    }

    // Figure out what fields we care about.
    RelevantFieldIndexMap fields;
    QueryPlannerIXSelect::getFields(query.getPrimaryMatchExpression(), &fields);
    for (auto&& field : fields) {
        LOGV2_DEBUG(20970, 5, "Predicate over field", "field"_attr = field.first);
    }

    fullIndexList = QueryPlannerIXSelect::expandIndexes(
        fields, std::move(fullIndexList), hintedIndexBson != boost::none);
    std::vector<IndexEntry> relevantIndices;

    if (!hintedIndexEntry) {
        relevantIndices = QueryPlannerIXSelect::findRelevantIndices(fields, fullIndexList);
    } else {
        relevantIndices = fullIndexList;

        // Relevant indices should only ever exceed a size of 1 when there is a hint in the case
        // of
        // $** index.
        if (relevantIndices.size() > 1) {
            for (auto&& entry : relevantIndices) {
                tassert(11321036,
                        fmt::format("Expected all 'relevantIndices' to be of type INDEX_WILDCARD, "
                                    "but found type {}",
                                    toString(entry.type)),
                        entry.type == IndexType::INDEX_WILDCARD);
            }
        }
    }

    // Deal with the .min() and .max() query options.  If either exist we can only use an index
    // that matches the object inside.
    if (!query.getFindCommandRequest().getMin().isEmpty() ||
        !query.getFindCommandRequest().getMax().isEmpty()) {

        if (!hintedIndexEntry) {
            return Status(ErrorCodes::NoQueryExecutionPlans,
                          "When using min()/max() a hint of which index to use must be provided");
        }

        BSONObj minObj = query.getFindCommandRequest().getMin();
        BSONObj maxObj = query.getFindCommandRequest().getMax();

        if ((!minObj.isEmpty() &&
             !indexCompatibleMaxMin(minObj, query.getCollator(), *hintedIndexEntry)) ||
            (!maxObj.isEmpty() &&
             !indexCompatibleMaxMin(maxObj, query.getCollator(), *hintedIndexEntry))) {
            return Status(ErrorCodes::Error(51174),
                          "The index chosen is not compatible with min/max");
        }
        // Be sure that index expansion didn't do anything. As wildcard indexes are banned for
        // min/max, we expect to find a single hinted index entry.
        tassert(11321037,
                fmt::format("Expected a single element in fullIndexList, but found size={}",
                            fullIndexList.size()),
                fullIndexList.size() == 1);
        tassert(11321038,
                fmt::format("Expected 'fullIndexList' to be equal to [{}], but found [{}]",
                            hintedIndexEntry->toString(),
                            fullIndexList.front().toString()),
                *hintedIndexEntry == fullIndexList.front());

        // In order to be fully compatible, the min has to be less than the max according to the
        // index key pattern ordering. The first step in verifying this is "finish" the min and
        // max by replacing empty objects and stripping field names.
        BSONObj finishedMinObj = finishMinObj(*hintedIndexEntry, minObj, maxObj);
        BSONObj finishedMaxObj = finishMaxObj(*hintedIndexEntry, minObj, maxObj);

        // Now we have the final min and max. This index is only relevant for the min/max query
        // if min < max.
        if (finishedMinObj.woCompare(finishedMaxObj, hintedIndexEntry->keyPattern, false) >= 0) {
            return Status(ErrorCodes::Error(51175),
                          "The value provided for min() does not come before the value provided "
                          "for max() in the hinted index");
        }

        std::unique_ptr<QuerySolutionNode> solnRoot(QueryPlannerAccess::makeIndexScan(
            *hintedIndexEntry, query, params, finishedMinObj, finishedMaxObj));
        tassert(11321039, "solnRoot must not be null", solnRoot);

        auto soln = QueryPlannerAnalysis::analyzeDataAccess(query, params, std::move(solnRoot));
        if (!soln) {
            return Status(ErrorCodes::NoQueryExecutionPlans,
                          "Sort and covering analysis failed while planning hint/min/max query");
        }
        return singleSolution(std::move(soln));
    }

    for (size_t i = 0; i < relevantIndices.size(); ++i) {
        LOGV2_DEBUG(20971,
                    2,
                    "Relevant index",
                    "indexNumber"_attr = i,
                    "index"_attr = relevantIndices[i].toString());

        // If the relevantIndexOutput argument is given, then we populate it with the top level
        // field names of all the keys in the set of relevantIndices.
        if (relevantIndexOutput) {
            cost_based_ranker::addFieldsToRelevantIndexOutput(relevantIndices[i],
                                                              *relevantIndexOutput);
        }
        if (hasRelevantMultikeyIndex) {
            *hasRelevantMultikeyIndex |= relevantIndices[i].multikey;
        }
    }

    // Figure out how useful each index is to each predicate.
    QueryPlannerIXSelect::QueryContext queryContext;
    queryContext.collator = query.getCollator();
    queryContext.elemMatchContext = QueryPlannerIXSelect::ElemMatchContext{};
    queryContext.mustUseIndexedPlan = mustUseIndexedPlan;
    QueryPlannerIXSelect::rateIndices(
        query.getPrimaryMatchExpression(), "", relevantIndices, queryContext);
    QueryPlannerIXSelect::stripInvalidAssignments(query.getPrimaryMatchExpression(),
                                                  relevantIndices);

    // Unless we have GEO_NEAR, TEXT, or a projection, we may be able to apply an optimization
    // in which we strip unnecessary index assignments.
    //
    // Disallowed with projection because assignment to a non-unique index can allow the plan
    // to be covered.
    //
    // TEXT and GEO_NEAR are special because they require the use of a text/geo index in order
    // to be evaluated correctly. Stripping these "mandatory assignments" is therefore invalid.
    if (query.getFindCommandRequest().getProjection().isEmpty() &&
        !QueryPlannerCommon::hasNode(query.getPrimaryMatchExpression(),
                                     MatchExpression::GEO_NEAR) &&
        !QueryPlannerCommon::hasNode(query.getPrimaryMatchExpression(), MatchExpression::TEXT)) {
        QueryPlannerIXSelect::stripUnneededAssignments(query.getPrimaryMatchExpression(),
                                                       relevantIndices);
    }

    // query.getPrimaryMatchExpression() is now annotated with RelevantTag(s).
    LOGV2_DEBUG(20972,
                5,
                "Rated tree",
                "tree"_attr = redact(query.getPrimaryMatchExpression()->debugString()));

    // If there is a GEO_NEAR it must have an index it can use directly.
    const MatchExpression* gnNode = nullptr;
    if (QueryPlannerCommon::hasNode(
            query.getPrimaryMatchExpression(), MatchExpression::GEO_NEAR, &gnNode)) {
        // No index for GEO_NEAR?  No query.
        RelevantTag* tag = indexTagCast<RelevantTag>(gnNode->getTag());
        if (!tag || (0 == tag->first.size() && 0 == tag->notFirst.size())) {
            LOGV2_DEBUG(20973, 5, "Unable to find index for $geoNear query");
            // Don't leave tags on query tree.
            query.getPrimaryMatchExpression()->resetTag();
            return Status(ErrorCodes::NoQueryExecutionPlans,
                          "unable to find index for $geoNear query");
        }

        LOGV2_DEBUG(20974,
                    5,
                    "Rated tree after geonear processing",
                    "tree"_attr = redact(query.getPrimaryMatchExpression()->debugString()));
    }

    // Likewise, if there is a TEXT it must have an index it can use directly.
    const MatchExpression* textNode = nullptr;
    if (QueryPlannerCommon::hasNode(
            query.getPrimaryMatchExpression(), MatchExpression::TEXT, &textNode)) {
        RelevantTag* tag = indexTagCast<RelevantTag>(textNode->getTag());

        // Exactly one text index required for TEXT.  We need to check this explicitly because
        // the text stage can't be built if no text index exists or there is an ambiguity as to
        // which one to use.
        size_t textIndexCount = 0;
        for (size_t i = 0; i < fullIndexList.size(); i++) {
            if (INDEX_TEXT == fullIndexList[i].type) {
                textIndexCount++;
            }
        }
        if (textIndexCount != 1) {
            // Don't leave tags on query tree.
            query.getPrimaryMatchExpression()->resetTag();
            return Status(ErrorCodes::NoQueryExecutionPlans,
                          "need exactly one text index for $text query");
        }

        // Error if the text node is untagged (e.g. nested inside a kOther operator such as
        // $_internalSchemaCond that rateIndices does not recurse into) or tagged with zero indices.
        if (!tag || (0 == tag->first.size() && 0 == tag->notFirst.size())) {
            // Don't leave tags on query tree.
            query.getPrimaryMatchExpression()->resetTag();
            return Status(ErrorCodes::NoQueryExecutionPlans,
                          "failed to use text index to satisfy $text query (if text index is "
                          "compound, are equality predicates given for all prefix fields?)");
        }

        // At this point, we know that there is only one text index and that the TEXT node is
        // assigned to it.
        tassert(11321040,
                "Expected only one text index with TEXT node assigned to it",
                1 == tag->first.size() + tag->notFirst.size());

        LOGV2_DEBUG(20975,
                    5,
                    "Rated tree after text processing",
                    "tree"_attr = redact(query.getPrimaryMatchExpression()->debugString()));
    }

    const bool isDistinctMultiplanningEnabled =
        query.getExpCtx()->isFeatureFlagShardFilteringDistinctScanEnabled();
    const auto& sortPattern = query.getSortPattern();
    const auto& sortRequirementForDistinct =
        query.getDistinct() ? query.getDistinct()->getSortRequirement() : boost::none;
    tassert(9261501,
            "Expected distinct multiplanning to be enabled when sortRequirementForDistinct is set",
            !sortRequirementForDistinct || isDistinctMultiplanningEnabled);

    std::vector<std::unique_ptr<QuerySolution>> out;

    // Accumulates the planner-global explain flags so we can merge the same final state onto every
    // candidate solution before explain reads it from the winning plan.
    PlanEnumeratorExplainInfo enumeratorExplainInfo;

    // 'hitScanLimit' is computed from the built solution tree during analysis/setRoot(),
    // not by PlanEnumerator itself, so we need a separate accumulator.
    bool anyHitScanLimit = false;

    // If we have any relevant indices, we try to create indexed plans.
    if (!relevantIndices.empty()) {
        // The enumerator spits out trees tagged with IndexTag(s).
        plan_enumerator::PlanEnumeratorParams enumParams(
            query.getExpCtx()->getQueryKnobConfiguration());
        enumParams.intersect =
            params.mainCollectionInfo.options & QueryPlannerParams::INDEX_INTERSECTION;
        enumParams.root = query.getPrimaryMatchExpression();
        enumParams.indices = &relevantIndices;
        enumParams.enumerateOrChildrenLockstep =
            params.mainCollectionInfo.options & QueryPlannerParams::ENUMERATE_OR_CHILDREN_LOCKSTEP;
        enumParams.projection = query.getProj();
        // Ensure we don't prune indexes that could be used to satisfy the sort requirement for
        // distinct scan.
        enumParams.sort = sortPattern ? &sortPattern : &sortRequirementForDistinct;
        enumParams.shardKey = params.shardKey;
        enumParams.distinct = query.getDistinct().has_value();
        // TODO SERVER-94155: Enable index pruning for distinct-like queries when feature flag is
        // on.
        enumParams.shouldPruneDistinct =
            !query.getExpCtx()->isFeatureFlagShardFilteringDistinctScanEnabled();

        plan_enumerator::PlanEnumerator planEnumerator(enumParams);
        uassertStatusOKWithContext(planEnumerator.init(), "failed to initialize plan enumerator");

        const size_t maxIndexedSolutions = static_cast<size_t>(
            QueryKnobConfiguration::get(query.getExpCtx()->getOperationContext())
                .getPlannerMaxIndexedSolutions());
        unique_ptr<MatchExpression> nextTaggedTree;
        while ((nextTaggedTree = planEnumerator.getNext()) && (out.size() < maxIndexedSolutions)) {
            LOGV2_DEBUG(20976,
                        5,
                        "About to build solntree from tagged tree",
                        "tree"_attr = redact(nextTaggedTree->debugString()));

            // Store the plan cache index tree before calling prepareForAccessingPlanning(), so
            // that the PlanCacheIndexTree has the same sort as the MatchExpression used to
            // generate the plan cache key.
            std::unique_ptr<PlanCacheIndexTree> cacheData;
            auto statusWithCacheData =
                cacheDataFromTaggedTree(nextTaggedTree.get(), relevantIndices);
            if (!statusWithCacheData.isOK()) {
                LOGV2_DEBUG(20977,
                            5,
                            "Query is not cachable",
                            "reason"_attr = redact(statusWithCacheData.getStatus().reason()));
            } else {
                cacheData = std::move(statusWithCacheData.getValue());
            }

            // We must hash the tagged MatchExpression tree before sorting it in
            // 'prepareForAccessPlanning()' to be able to distinguish some plans. E.g. {a: 1, a: 2}
            // will be sorted such that the tagged comparison is always in the same place, and since
            // both comparisons have the same type and are on the same path, {(tag)a: 1, a: 2} and
            // {(tag)a: 2, a: 1} will get the same hash when constants are ignored.
            const size_t taggedMatchExpressionHash =
                hashTaggedMatchExpression(nextTaggedTree.get(), relevantIndices);

            // We have already cached the tree in canonical order, so now we can order the nodes
            // for access planning.
            prepareForAccessPlanning(nextTaggedTree.get());

            // This can fail if enumeration makes a mistake.
            std::unique_ptr<QuerySolutionNode> solnRoot(QueryPlannerAccess::buildIndexedDataAccess(
                query, std::move(nextTaggedTree), relevantIndices, params));

            if (!solnRoot) {
                continue;
            }

            auto soln = QueryPlannerAnalysis::analyzeDataAccess(query, params, std::move(solnRoot));
            if (soln) {
                soln->taggedMatchExpressionHash = taggedMatchExpressionHash;
                soln->_enumeratorExplainInfo.merge(planEnumerator._explainInfo);
                anyHitScanLimit = anyHitScanLimit || soln->_enumeratorExplainInfo.hitScanLimit;
                LOGV2_DEBUG(20978,
                            5,
                            "Planner: adding solution",
                            "solution"_attr = redact(soln->toString()));
                if (statusWithCacheData.isOK()) {
                    SolutionCacheData* scd = new SolutionCacheData();
                    scd->tree = std::move(cacheData);
                    soln->cacheData.reset(scd);
                }
                out.push_back(std::move(soln));
            }
        }
        // The PlanEnumerator explain flags are only generated while producing indexed plans, so we
        // capture them here after indexed enumeration finishes. However, we propagate outside this
        // if block such all plans (index and table scans) have the same/correct flag values.
        // If we were to propagate inside this if block, `out` would only contain indexed solutions
        // and thus the PlanEnumerator explain flags wouldn't be set on any table scan solutions
        // produced below.
        enumeratorExplainInfo = planEnumerator._explainInfo;
        enumeratorExplainInfo.hitScanLimit = enumeratorExplainInfo.hitScanLimit || anyHitScanLimit;
    }

    // Don't leave tags on query tree.
    query.getPrimaryMatchExpression()->resetTag();

    LOGV2_DEBUG(20979, 5, "Planner: outputted indexed solutions", "numSolutions"_attr = out.size());

    // Produce legible error message for failed OR planning with a TEXT child.
    // TODO SERVER-122501: support collection scan for non-TEXT children of OR.
    if (out.size() == 0 && textNode != nullptr &&
        MatchExpression::OR == query.getPrimaryMatchExpression()->matchType()) {
        MatchExpression* root = query.getPrimaryMatchExpression();
        for (size_t i = 0; i < root->numChildren(); ++i) {
            if (textNode == root->getChild(i)) {
                return Status(ErrorCodes::NoQueryExecutionPlans,
                              "Failed to produce a solution for TEXT under OR - "
                              "other non-TEXT clauses under OR have to be indexed as well.");
            }
        }
    }

    // Past this point, if an EOF solution is _possible_, it will be
    // used regardless of sort, project, skip, or limit. We explicitly
    // do this before considering a hint. Missing the opportunity for
    // an EOF plan may result in an unbounded index scan where all
    // fetched documents are filtered out by something like
    // $alwaysFalse.
    if (auto soln = tryEofSoln(query)) {
        // A query with a trivially false primary match expression will never have any
        // results, so a simple EOF is all that is required.
        return singleSolution(std::move(soln));
    }

    // An index was hinted. If there are any solutions, they use the hinted index.  If not, we
    // scan the entire index to provide results and output that as our plan.  This is the
    // desired behavior when an index is hinted that is not relevant to the query. In the case
    // that
    // $** index is hinted, we do not want this behavior.
    if (hintedIndexBson && relevantIndices.size() == 1) {
        if (out.size() > 0) {
            return {std::move(out)};
        }
        if (relevantIndices.front().type == IndexType::INDEX_WILDCARD) {
            return Status(
                ErrorCodes::NoQueryExecutionPlans,
                "$hint: refusing to build whole-index solution, because it's a wildcard index");
        }
        if (QueryPlannerCommon::hasNode(query.getPrimaryMatchExpression(),
                                        MatchExpression::GEO_NEAR)) {
            tassert(11306900,
                    "invalid non-compound index should be prohibited before planning for $geoNear",
                    relevantIndices.front().keyPattern.nFields() > 1);
            return Status(
                ErrorCodes::NoQueryExecutionPlans,
                "$hint: refusing to build whole-index solution, because it's a $geoNear query");
        }

        LOGV2_WARNING(
            2658100,
            "Hinted index could not provide a bounded scan, reverting to whole index scan",
            "hint"_attr = redact(hintedIndexBson->toString()));

        // Return hinted index solution if found.
        if (auto soln = buildWholeIXSoln(relevantIndices.front(), query, queryContext, params)) {
            LOGV2_DEBUG(20980, 5, "Planner: outputting soln that uses hinted index as scan");
            return singleSolution(std::move(soln));
        }
        return Status(ErrorCodes::NoQueryExecutionPlans,
                      "Failed to build whole-index solution for $hint");
    }

    extendCandidatePlans(query,
                         params,
                         fullIndexList,
                         relevantIndices,
                         hintedIndexBson.has_value(),
                         queryContext,
                         relevantIndexOutput,
                         hasRelevantMultikeyIndex,
                         out);

    // The caller can explicitly ask for a collscan. Plan ranking can also ask for one that only the
    // cost-based ranker may consider ('includeCBROnlyPlans'); it respects 'notablescan' and the
    // suppressions below like any other. It is skipped on clustered collections, whose scans the
    // cost-based ranker cannot estimate yet.
    const bool collscanIsCBROnly = includeCBROnlyPlans &&
        !(params.mainCollectionInfo.options & QueryPlannerParams::INCLUDE_COLLSCAN) &&
        !noTableScan(params) && !params.clusteredInfo;
    bool collscanRequested =
        (params.mainCollectionInfo.options & QueryPlannerParams::INCLUDE_COLLSCAN) ||
        collscanIsCBROnly;

    // Suppress INCLUDE_COLLSCAN when COLLECTION_EXCEEDS_SCAN_BYTES is active and the query has no
    // limit. An unbounded COLLSCAN on a large collection is disallowed in this case.
    // Note: this site does not branch on MAX_ESTIMATED_SCAN_BYTES_DRY_RUN. This is enumeration
    // suppression, not a rejection point, and it applies identically in both real and dry-run
    // mode; the actual reject-vs-dry-run branching happens later at the collScanRequired path.
    if (collscanRequested &&
        (params.mainCollectionInfo.options & QueryPlannerParams::COLLECTION_EXCEEDS_SCAN_BYTES) &&
        !QueryPlannerCommon::hasEffectiveLimit(query)) {
        collscanRequested = false;
    }

    // If there are no indexed alternatives, but this is a count request without a query predicate,
    // we can use a COUNT_SCAN of the entire _id index (if it exists). Shard filtering requires the
    // documents themselves, so a count scan cannot be used in that case.
    if (out.empty() && query.isCountLike() && query.getQueryObj().isEmpty() &&
        !(params.mainCollectionInfo.options & QueryPlannerParams::INCLUDE_SHARD_FILTER) &&
        query.getExpCtx()
            ->getQueryKnobConfiguration()
            .getPlannerEnableCountScanForUnfilteredCount()) {
        for (auto&& index : params.mainCollectionInfo.indexes) {
            if (IndexDescriptor::isIdIndexPattern(index.keyPattern)) {
                out.push_back(buildWholeIXSoln(index, query, queryContext, params));
                break;
            }
        }
    }

    // No indexed plans?  We must provide a collscan if possible or else we can't run the query.
    bool collScanRequired = out.empty();
    if (collScanRequired && noTableAndClusteredIDXScan(params)) {
        return Status(ErrorCodes::NoQueryExecutionPlans,
                      "No indexed plans available, and running with 'notablescan'");
    }
    bool clusteredCollection = params.clusteredInfo.has_value();

    if (collScanRequired && mustUseIndexedPlan) {
        return Status(ErrorCodes::NoQueryExecutionPlans, "No query solutions");
    }

    bool isClusteredIDXScan = false;
    if (!mustUseIndexedPlan && (collscanRequested || collScanRequired || clusteredCollection) &&
        !noTableAndClusteredIDXScan(params)) {
        boost::optional<int> clusteredScanDirection =
            QueryPlannerCommon::determineClusteredScanDirection(
                query, params.clusteredInfo, params.clusteredCollectionCollator);
        int direction = clusteredScanDirection.value_or(1);
        auto collscanSoln = buildCollscanSoln(query, isTailable, params, direction);
        if (!collscanSoln && collScanRequired) {
            return Status(ErrorCodes::NoQueryExecutionPlans,
                          "Failed to build collection scan soln");
        }
        isClusteredIDXScan = isClusteredIDXScanSoln(collscanSoln.get());
        // We output a collection scan in the following cases:
        // 1. collscanRequested - INCLUDE_COLLSCAN, or plan ranking asked for CBR-only plans.
        // The remaining cases output the scan regardless of any request
        // ('collscanOutputRegardless'):
        // 2. collScanRequired - there are no other possible plans, so we fall back to a full scan.
        // 3. the scan is bounded - the collection is clustered and the clustered index is used.
        // 4. clusteredScanDirection - the collection is clustered and the sort it provides is used.
        const bool collscanOutputRegardless = collscanSoln &&
            (collScanRequired || isSolutionBoundedCollscan(collscanSoln.get()) ||
             clusteredScanDirection);
        if (collscanSoln && (collscanRequested || collscanOutputRegardless)) {
            LOGV2_DEBUG(20984,
                        5,
                        "Planner: outputting a collection scan",
                        "collectionScan"_attr = redact(collscanSoln->toString()));
            SolutionCacheData* scd = new SolutionCacheData();
            scd->solnType = SolutionCacheData::COLLSCAN_SOLN;
            scd->wholeIXSolnDir = direction;
            collscanSoln->cacheData.reset(scd);
            // CBR-only when 'includeCBROnlyPlans' is the sole reason the scan is output.
            collscanSoln->cbrOnly = collscanIsCBROnly && !collscanOutputRegardless;
            out.push_back(std::move(collscanSoln));
        }
    }
    // Make sure to respect the notablescan option. A clustered IDX scan is allowed even under a
    // NOTABLE option. Only in the case of a strict NOTABLE scan option a clustered IDX scan is not
    // allowed. This option is used in mongoS for shardPruning.
    invariant(out.size() > 0);
    if (collScanRequired && noTableScan(params) && !isClusteredIDXScan) {
        return Status(ErrorCodes::NoQueryExecutionPlans,
                      "No indexed plans available, and running with 'notablescan' 2");
    }
    if (collScanRequired &&
        (params.mainCollectionInfo.options & QueryPlannerParams::COLLECTION_EXCEEDS_SCAN_BYTES) &&
        // Exempt bounded clustered scans (minRecord/maxRecord) and resumeScanPoint.
        !isClusteredIDXScan) {
        if (!QueryPlannerCommon::hasEffectiveLimit(query)) {
            if (QueryPlannerCommon::isMaxEstimatedScanBytesDryRun(params.mainCollectionInfo)) {
                if (query.getExpCtx()->tryClaimMaxEstimatedScanBytesMetric()) {
                    LOGV2(10130233,
                          "maxEstimatedScanBytesDryRun: query would be rejected by "
                          "maxEstimatedScanBytes",
                          "namespace"_attr = query.nss().toStringForErrorMsg(),
                          "estimatedSize"_attr =
                              params.mainCollectionInfo.maxEstimatedScanBytesCollectionSize,
                          "threshold"_attr =
                              params.mainCollectionInfo.maxEstimatedScanBytesThreshold);
                    maxEstimatedScanBytesMetrics::maxEstimatedScanDryRunWouldReject.increment();
                }
            } else {
                if (query.getExpCtx()->tryClaimMaxEstimatedScanBytesMetric()) {
                    LOGV2_DEBUG(
                        13466402,
                        maxEstimatedScanBytesRejectionLogSeverity(query.nss().toStringForErrorMsg())
                            .toInt(),
                        "Query rejected by maxEstimatedScanBytes: plan requires an unbounded "
                        "COLLSCAN on a collection that exceeds the configured size threshold",
                        "namespace"_attr = query.nss().toStringForErrorMsg(),
                        "estimatedSize"_attr =
                            params.mainCollectionInfo.maxEstimatedScanBytesCollectionSize,
                        "threshold"_attr =
                            params.mainCollectionInfo.maxEstimatedScanBytesThreshold);
                    maxEstimatedScanBytesMetrics::maxEstimatedScanRejected.increment();
                }
                return Status(
                    ErrorCodes::NoQueryExecutionPlans,
                    "Query rejected by maxEstimatedScanBytes: plan requires an unbounded "
                    "COLLSCAN on a collection that exceeds the configured size threshold");
            }
        }
    }

    // Explain reads the plan enumerator's explain info from the winning plan's solution.
    // The hitIndexedOrLimit flag is set only on the advanced plan that trips the limit so plans
    // generated before the limit will have a stale hitIndexedOrLimit value (false). Moreover, the
    // winning plan could be the fallback collection scan, which is built outside the indexed plan
    // enumerator loop and therefore would also have an incorrect hitIndexedOrLimit value. For these
    // reasons, we need to we need to propagate the plan enumerator's explain info onto every
    // candidate solution so whichever plan wins, we always report the limit flag correctly.
    for (auto& soln : out) {
        soln->_enumeratorExplainInfo.merge(enumeratorExplainInfo);
    }

    // If CanonicalQuery is distinct-like and we haven't generated a plan that features
    // a DISTINCT_SCAN, we should use SBE or subplanning if possible instead.
    if (isDistinctMultiplanningEnabled && query.getDistinct()) {
        const bool canSubplan =
            MatchExpression::OR == query.getPrimaryMatchExpression()->matchType() &&
            query.getPrimaryMatchExpression()->numChildren() > 0;
        if (query.isSbeCompatible() || canSubplan) {
            const bool noDistinctScans = std::none_of(out.begin(), out.end(), [](const auto& soln) {
                return soln->hasNode(STAGE_DISTINCT_SCAN);
            });
            if (noDistinctScans) {
                return Status(ErrorCodes::NoDistinctScansForDistinctEligibleQuery,
                              "No DISTINCT_SCAN plans available");
            }
        }
    }

    // We must wait until the set of candidates in the "out" vector is
    // complete before choosing a forced plan.
    if (auto solutionHash = query.getForcedPlanSolutionHash()) {
        uassert(ErrorCodes::IllegalOperation,
                "Use of forcedPlanSolutionHash not permitted.",
                internalQueryAllowForcedPlanByHash.load());

        for (auto&& soln : out) {
            if ((int64_t)soln->hash() == *solutionHash) {
                LOGV2_DEBUG(10872500,
                            5,
                            "Forced plan by solution hash",
                            "solution"_attr = redact(soln->toString()));
                return singleSolution(std::move(soln));
            }
        }
        return Status(ErrorCodes::NoQueryExecutionPlans,
                      "Forced plan solution hash not present in candidate plan set.");
    }

    // See if one of our solutions is a fast count hack in disguise.
    // If so, follow with the heuristic of choosing the first
    // fast-count plan, if available.
    // TODO(SERVER-118659): Disable this FOR CBR by supporting CountScanNode in CBR.
    if (query.isCountLike()) {
        for (size_t i = 0; i < out.size(); ++i) {
            if (QueryPlannerAnalysis::isCountScan(out[i].get())) {
                LOGV2_DEBUG(
                    20925, 2, "Using fast count", "query"_attr = redact(query.toStringShort()));
                return singleSolution(std::move(out[i]));
            }
        }
    }

    return {std::move(out)};
}  // QueryPlanner::plan

StatusWith<PlanRankingResult> QueryPlanner::planWithCostBasedRanking(
    const QueryPlannerParams& params,
    ce::SamplingEstimator* samplingEstimator,
    const ce::ExactCardinalityEstimator* exactCardinality,
    std::vector<std::unique_ptr<QuerySolution>> allSoln,
    const CanonicalQuery& query,
    QueryCBRCEModeEnum ceMode,
    bool considerZeroCESampledIXScanNonEstimable,
    const ce::FieldStatsEstimator* fieldStatsEstimator) {
    using namespace cost_based_ranker;
    auto cbrMode = ceMode;
    EstimateMap estimates;
    const auto& collInfo = params.mainCollectionInfo;
    tassert(9969001, "CBR received incomplete catalog statistics", collInfo.collStats != nullptr);
    auto ifrContext = IncrementalFeatureRolloutContext::get(query.getOpCtx());
    CardinalityEstimator cardEstimator(collInfo,
                                       samplingEstimator,
                                       estimates,
                                       cbrMode,
                                       *ifrContext,
                                       considerZeroCESampledIXScanNonEstimable,
                                       fieldStatsEstimator);
    CostEstimator costEstimator(estimates);

    // TODO SERVER-136418. Consider using bitsets instead of vectors here.
    // Plans are classified by their index into 'allSoln' and only extracted from it once the
    // classification is final into 'acceptedSoln' and 'rejectedSoln'.
    //
    // If a single index is accepted, that is the optimal (winning) plan chosen by the planner.
    // Otherwise all plans are sent to the multi-planner to choose the winning plan.
    std::vector<size_t> acceptedIdx;
    // Indices of the plans that definitely do not contain the optimal plan. Used by explain to
    // show all rejected plans.
    std::vector<size_t> rejectedIdx;

    const size_t numCandidates = allSoln.size();

    // Cost of every candidate plan; boost::none marks a candidate CBR could not cost.
    std::vector<boost::optional<CostEstimate>> candidateCosts;
    candidateCosts.reserve(numCandidates);

    CostEstimate bestCost = maxCost;
    boost::optional<size_t> bestIdx;
    // The best plan among the estimable plans that may be multiplanned (i.e. not CBR-only), and its
    // cost. Used when falling back to multi-planning.
    CostEstimate bestMPEligibleCost = maxCost;
    boost::optional<size_t> bestMPEligibleIdx;
    size_t numMPEligibleCandidates = 0;
    for (size_t solnIdx = 0; solnIdx < allSoln.size(); ++solnIdx) {
        const auto& soln = *allSoln[solnIdx];
        numMPEligibleCandidates += !soln.cbrOnly;
        const auto& ceRes = cbrMode == QueryCBRCEModeEnum::kExactCE
            ? exactCardinality->calculateExactCardinality(soln, estimates)
            : cardEstimator.estimatePlan(soln);
        if (!ceRes.isOK()) {
            // This plan's cardinality cannot be estimated.
            numPlansFailedCostEstimation.increment();
            candidateCosts.push_back(boost::none);
            if (ceRes.getStatus().code() == ErrorCodes::UnsupportedCbrNode) {
                // Fallback to multi-planning when the reason for the inestimable plan was an
                // unsupported node.
                acceptedIdx.push_back(solnIdx);
            } else if (considerZeroCESampledIXScanNonEstimable &&
                       ceRes.getStatus().code() == ErrorCodes::ZeroCEEstimate) {
                // An index scan that sampling estimated to scan zero keys means "no
                // matching data observed" rather than a true zero, so this plan's cost cannot be
                // compared with the others.
                acceptedIdx.push_back(solnIdx);
            } else {
                // All other CE modes are considered "strict", that is, when a CE method couldn't
                // be applied, this is considered a user error.
                return ceRes.getStatus();
            }
        } else {
            CostEstimate curCost = costEstimator.estimatePlan(soln);
            candidateCosts.push_back(curCost);
            if (!soln.cbrOnly && approxLt(curCost, bestMPEligibleCost)) {
                bestMPEligibleIdx = solnIdx;
                bestMPEligibleCost = curCost;
            }
            // The cost comparison here is epsilon-approximate (approxLt), so plans whose costs are
            // within epsilon of the best are treated as tied.
            if (approxLt(curCost, bestCost)) {
                if (bestIdx.has_value()) {
                    rejectedIdx.push_back(bestIdx.value());
                }
                bestIdx = solnIdx;
                bestCost = curCost;
            } else {
                // TODO SERVER-97933: handle equal cost plans in a deterministic way
                // For now, we pick one and put the other in rejected plans.
                rejectedIdx.push_back(solnIdx);

                if (curCost == bestCost) {
                    numPlansTiedCostEstimation.increment();
                }
            }
        }
    }

    if (auto ratios = adjacentPlanCostRatios(candidateCosts)) {
        averageAdjacentPlanCostRatioHistogram.increment(ratios->average);
        minimumAdjacentPlanCostRatioHistogram.increment(ratios->minimum);
    }

    if (!acceptedIdx.empty()) {
        // Some plans are inestimable, so the accepted plans go to the multi-planner. CBR-only plans
        // must never be multiplanned: reject them, and let the best multi-planner eligible plan
        // compete with the inestimable ones instead of the best overall plan.
        std::erase_if(acceptedIdx, [&](size_t idx) {
            if (allSoln[idx]->cbrOnly) {
                rejectedIdx.push_back(idx);
                return true;
            }
            return false;
        });
        if (!acceptedIdx.empty() && bestIdx.has_value() && allSoln[*bestIdx]->cbrOnly) {
            if (bestMPEligibleIdx.has_value()) {
                std::erase(rejectedIdx, *bestMPEligibleIdx);
            }
            rejectedIdx.push_back(*bestIdx);
            bestIdx = bestMPEligibleIdx;
        }
    }

    // CBR chose a winner if it costed every plan. Decided before 'bestIdx' joins the accepted set:
    // a lone inestimable plan is also accepted alone, without a decision.
    const bool successfullyChoseWinner = acceptedIdx.empty() && bestIdx.has_value();

    if (bestIdx.has_value()) {
        // Put the plan with lowest cost (among the estimated plans) first.
        acceptedIdx.insert(acceptedIdx.begin(), bestIdx.value());
    }
    auto extractSolutions = [&](const std::vector<size_t>& indexes) {
        std::vector<std::unique_ptr<QuerySolution>> solutions;
        solutions.reserve(indexes.size());
        for (size_t idx : indexes) {
            solutions.push_back(std::move(allSoln[idx]));
        }
        return solutions;
    };
    auto acceptedSoln = extractSolutions(acceptedIdx);
    auto rejectedSoln = extractSolutions(rejectedIdx);

    tassert(9751901,
            "Some plan has fallen into the gray zone between accepted and rejected QSNs.",
            acceptedSoln.size() + rejectedSoln.size() == numCandidates);

    if (!query.getExplain()) {
        // 'estimates' is keyed by raw QuerySolutionNode addresses and is about to outlive the
        // rejected solutions, which are destroyed when this function returns. Dropping their
        // entries now, while every node is still alive, is the only point at which the map can be
        // made to describe nothing but live nodes: afterwards a freshly allocated node - for
        // example one that 'extendWithAggPipeline' adds to the winning solution - can land on a
        // recycled address and silently inherit a discarded plan's estimate.
        //
        // The explain path keeps the rejected solutions alive to report them, so their entries
        // stay.
        stdx::unordered_set<const QuerySolutionNode*> liveNodes;
        auto collectNodes = [&](auto&& self, const QuerySolutionNode* node) -> void {
            liveNodes.insert(node);
            for (const auto& child : node->children) {
                self(self, child.get());
            }
        };
        for (const auto& solution : acceptedSoln) {
            collectNodes(collectNodes, solution->root());
        }
        absl::erase_if(estimates,
                       [&](const auto& entry) { return !liveNodes.contains(entry.first); });
    }

    if (successfullyChoseWinner) {
        cbrChoseWinningPlan.increment();
    }

    auto strategy = PlanSelectionStrategy::kMultiPlanner;
    if (numCandidates == 1) {
        // Nothing to rank, even if CBR was called to estimate the plan for explain purposes.
        strategy = PlanSelectionStrategy::kSinglePlan;
    } else if (successfullyChoseWinner) {
        strategy = PlanSelectionStrategy::kCostBasedRanker;
    } else if (numMPEligibleCandidates == 1) {
        // CBR could not decide and only one of the accepted plans may be multiplanned, so it
        // simply runs.
        strategy = PlanSelectionStrategy::kSinglePlan;
    }
    // A sole candidate is cached whether or not CBR could estimate it, as there was no decision
    // to get wrong. A CBR-only collection scan is never cached, not even through the one-candidate
    // works trial: whether a cached collection scan has become the worse plan cannot be detected
    // without multiplanning, so it is ranked again on every execution. Other CBR-only plans (index
    // intersection) take the usual works trial and are cached.
    const bool cacheWinner = (successfullyChoseWinner || numCandidates == 1) &&
        !isCBROnlyCollscan(*acceptedSoln.front());
    auto planRankingResult =
        PlanRankingResult{.solutions = std::move(acceptedSoln),
                          .maybeExplainData = PlanExplainerData{.estimates = std::move(estimates)},
                          .needsWorksMeasuredForPlanCache = cacheWinner,
                          .planSelectionStrategy = strategy};
    if (!successfullyChoseWinner && numCandidates > 1) {
        // Recorded here so that explain can name it even when a single plan is returned. A sole
        // candidate has no competitor and no decision, so it keeps reporting singlePlan.
        planRankingResult.maybeExplainData->planRankerReason =
            PlanRankerReason::kCBRInestimableNode;
    }
    if (query.getExplain()) {
        std::vector<SolutionWithPlanStage> rejectedSolnWithStages;
        rejectedSolnWithStages.reserve(rejectedSoln.size());
        std::transform(std::make_move_iterator(rejectedSoln.begin()),
                       std::make_move_iterator(rejectedSoln.end()),
                       std::back_inserter(rejectedSolnWithStages),
                       [](auto soln) {
                           return SolutionWithPlanStage{std::move(soln), nullptr /* rootStage */};
                       });
        planRankingResult.maybeExplainData->rejectedPlansWithStages =
            std::move(rejectedSolnWithStages);
        if (samplingEstimator) {
            const std::string serializedNss = NamespaceStringUtil::serialize(
                query.nss(), query.getExpCtx()->getSerializationContext());
            planRankingResult.maybeExplainData->ceSamplingMetadata.emplace(
                serializedNss, samplingEstimator->getSamplingMetadata());
            if (auto ndvMetadata = samplingEstimator->getPersistedNDVMetadata();
                !ndvMetadata.empty()) {
                planRankingResult.maybeExplainData->fieldStatsMetadata.emplace(
                    serializedNss, std::move(ndvMetadata));
            }
        }
    }
    return std::move(planRankingResult);
}

namespace {

bool eligibleForStreamingGroup(const CanonicalQuery& query,
                               QuerySolutionNode& input,
                               const DocumentSourceGroup& group) {
    if (group.doingMerge() || query.getCollator()) {
        return false;
    }
    StringSet paths;
    for (auto&& [field, expr] : group.getIdFields()) {
        auto* path = dynamic_cast<ExpressionFieldPath*>(expr.get());
        if (!path || path->isROOT() || path->isVariableReference() ||
            !group.getNonArrayIdFields().contains(field)) {
            return false;
        }
        paths.insert(path->getFieldPathWithoutCurrentPrefix().fullPath());
    }
    if (paths.empty()) {
        return false;
    }
    input.computeProperties();
    size_t matched = 0;
    // Not contains(): it skips point-bound fields, which a projection may have overwritten.
    for (auto&& sortField : input.providedSorts().getBaseSortPattern()) {
        if (matched == paths.size() || !paths.contains(sortField.fieldNameStringData())) {
            break;
        }
        ++matched;
    }
    return matched == paths.size();
}

}  // namespace

/**
 * If 'query.cqPipeline()' is non-empty, it contains a prefix of the aggregation pipeline that
 * can be pushed down to SBE. For now, we plan this separately here and attach the agg portion
 * of the plan to the solution(s) via the extendWith() call near the end.
 */
std::unique_ptr<QuerySolution> QueryPlanner::extendWithAggPipeline(
    const CanonicalQuery& query,
    std::unique_ptr<QuerySolution>&& solution,
    const std::map<NamespaceString, CollectionInfo>& secondaryCollInfos,
    bool skipProjectGroupOptimization) {
    if (query.cqPipeline().empty()) {
        return std::move(solution);
    }
    // Sub-pipelines created over secondary collections need to reference slots via internal
    // parameters. Use parameter indexes that are above the number of parameters that are injected
    // externally before a query starts.
    MatchExpression::InputParamId nextInternalParam = static_cast<MatchExpression::InputParamId>(
        query.getInputParamIdToMatchExpressionMap().size());
    std::unique_ptr<QuerySolutionNode> solnForAgg = std::make_unique<SentinelNode>();
    const std::vector<boost::intrusive_ptr<DocumentSource>>& innerPipelineStages =
        query.cqPipeline();
    for (size_t i = 0; i < innerPipelineStages.size(); ++i) {
        bool isLastSource =
            (i + 1 == (innerPipelineStages.size())) && query.containsEntirePipeline();
        const auto innerStage = innerPipelineStages[i].get();

        auto groupStage = dynamic_cast<DocumentSourceGroup*>(innerStage);
        if (groupStage) {
            const bool eligible =
                i == 0 && eligibleForStreamingGroup(query, *solution->root(), *groupStage);
            if (eligible &&
                query.getExpCtx()->getIfrContext()->getSavedFlagValue(
                    feature_flags::gFeatureFlagSbeStreamingGroup) &&
                !query.getExpCtx()->getQueryKnobConfiguration().getSbeDisableStreamingGroup()) {
                solnForAgg =
                    std::make_unique<StreamingGroupNode>(std::move(solnForAgg),
                                                         groupStage->getIdExpression(),
                                                         groupStage->getAccumulationStatements(),
                                                         groupStage->willBeMerged(),
                                                         /*shouldProduceBson=*/isLastSource,
                                                         groupStage->getNonArrayIdFields());
                continue;
            }
            solnForAgg = std::make_unique<GroupNode>(std::move(solnForAgg),
                                                     groupStage->getIdExpression(),
                                                     groupStage->getAccumulationStatements(),
                                                     groupStage->doingMerge(),
                                                     groupStage->willBeMerged(),
                                                     /*shouldProduceBson=*/isLastSource,
                                                     groupStage->getNonArrayIdFields(),
                                                     eligible);
            continue;
        }

        auto lookupStage = dynamic_cast<DocumentSourceLookUp*>(innerStage);
        if (lookupStage) {
            auto [strategy, idxEntry, scanDirection, collationCompatibleForDilj] =
                QueryPlannerAnalysis::determineLookupStrategy(
                    query,
                    lookupStage->getFromNs(),
                    lookupStage->getForeignField()->fullPath(),
                    secondaryCollInfos);

            std::vector<std::unique_ptr<QuerySolutionNode>> children;
            children.emplace_back(std::move(solnForAgg));
            if (strategy == EqLookupNode::LookupStrategy::kNonExistentForeignCollection) {
                children.emplace_back(
                    std::make_unique<EofNode>(eof_node::EOFType::NonExistentNamespace));
            }
            if (strategy == EqLookupNode::LookupStrategy::kIndexedLoopJoin ||
                strategy == EqLookupNode::LookupStrategy::kDynamicIndexedLoopJoin) {
                auto ixScan =
                    std::make_unique<IndexScanNode>(lookupStage->getFromNs(), std::move(*idxEntry));
                if (ixScan->index.type == IndexType::INDEX_WILDCARD) {
                    // The expanded wildcard IndexEntry's keyPattern is the logical
                    // {foreignField: 1}, but on-disk keys are {$_path: 1, foreignField: 1}.
                    // Insert '$_path' so the key pattern (and the 'iets' below) match reality.
                    BSONObjBuilder newKeyPattern;
                    size_t idx = 0;
                    for (auto&& elem : ixScan->index.keyPattern) {
                        if (idx == ixScan->index.wildcardFieldPos) {
                            newKeyPattern.append("$_path", 1);
                        }
                        newKeyPattern.append(elem);
                        idx++;
                    }
                    ixScan->index.keyPattern = newKeyPattern.obj();
                    // 'multikeyPaths' must stay the same size as 'keyPattern'.
                    ixScan->index.multikeyPaths.insert(ixScan->index.multikeyPaths.begin() +
                                                           ixScan->index.wildcardFieldPos,
                                                       MultikeyComponents{});
                    ixScan->index.wildcardFieldPos++;
                    // 'multikey' on an expanded wildcard entry can't be trusted, and dedup is
                    // needed across the searched local keys, so force both.
                    ixScan->index.multikey = true;
                    ixScan->shouldDedup = true;
                }
                BSONObjIterator it(ixScan->index.keyPattern);
                // For each key field, add an IET entry: a constant point interval for '$_path', a
                // new input parameter for the foreign field, or a full range otherwise.
                while (it.more()) {
                    BSONElement kpElt = it.next();
                    if (kpElt.fieldNameStringData() == "$_path"sv) {
                        OrderedIntervalList oil("$_path");
                        oil.intervals.push_back(IndexBoundsBuilder::makePointInterval(
                            lookupStage->getForeignField()->fullPath()));
                        ixScan->iets.push_back(
                            interval_evaluation_tree::IET::make<
                                interval_evaluation_tree::ConstNode>(std::move(oil)));
                    } else if (lookupStage->getForeignField()->fullPath() ==
                               kpElt.fieldNameStringData()) {
                        ixScan->iets.push_back(
                            interval_evaluation_tree::IET::make<interval_evaluation_tree::EvalNode>(
                                nextInternalParam++, MatchExpression::EQ));
                    } else {
                        OrderedIntervalList oil;
                        IndexBoundsBuilder::allValuesForField(kpElt, &oil);
                        ixScan->iets.push_back(
                            interval_evaluation_tree::IET::make<
                                interval_evaluation_tree::ConstNode>(std::move(oil)));
                    }
                }
                children.emplace_back(
                    std::make_unique<FetchNode>(std::move(ixScan), lookupStage->getFromNs()));
            }
            if (strategy == EqLookupNode::LookupStrategy::kHashJoin ||
                strategy == EqLookupNode::LookupStrategy::kNestedLoopJoin ||
                strategy == EqLookupNode::LookupStrategy::kDynamicIndexedLoopJoin) {
                auto collScan = std::make_unique<CollectionScanNode>(lookupStage->getFromNs());
                collScan->direction = isForward(scanDirection) ? 1 : -1;
                children.emplace_back(std::move(collScan));
            }
            if (!lookupStage->hasUnwindSrc()) {
                solnForAgg =
                    std::make_unique<EqLookupNode>(std::move(children),
                                                   lookupStage->getFromNs(),
                                                   lookupStage->getLocalField()->fullPath(),
                                                   lookupStage->getForeignField()->fullPath(),
                                                   lookupStage->getAsField().fullPath(),
                                                   strategy,
                                                   /*shouldProduceBson=*/isLastSource,
                                                   collationCompatibleForDilj);
            } else {
                const boost::intrusive_ptr<DocumentSourceUnwind>& unwindSrc =
                    lookupStage->getUnwindSource();
                solnForAgg =
                    std::make_unique<EqLookupNode>(std::move(children),
                                                   // $lookup-specific data members.
                                                   lookupStage->getFromNs(),
                                                   lookupStage->getLocalField()->fullPath(),
                                                   lookupStage->getForeignField()->fullPath(),
                                                   lookupStage->getAsField().fullPath(),
                                                   strategy,
                                                   /*shouldProduceBson=*/isLastSource,
                                                   // $unwind-specific data members.
                                                   unwindSrc->preserveNullAndEmptyArrays(),
                                                   unwindSrc->indexPath(),
                                                   collationCompatibleForDilj);
            }
            continue;
        }

        // 'projectionStage' pushdown pushes both $project and $addFields to SBE, as the latter
        // is implemented as a variant of the former.
        auto projectionStage = dynamic_cast<DocumentSourceInternalProjection*>(innerStage);
        if (projectionStage) {
            solnForAgg = std::make_unique<ProjectionNodeDefault>(
                std::move(solnForAgg), nullptr, projectionStage->projection());
            continue;
        }

        auto unwindStage = dynamic_cast<DocumentSourceUnwind*>(innerStage);
        if (unwindStage) {
            solnForAgg = std::make_unique<UnwindNode>(
                /*child=*/std::move(solnForAgg),
                UnwindNode::UnwindSpec{unwindStage->getUnwindPath() /* fieldPath */,
                                       unwindStage->preserveNullAndEmptyArrays(),
                                       unwindStage->indexPath()});
            continue;
        }

        auto replaceRootStage = dynamic_cast<DocumentSourceInternalReplaceRoot*>(innerStage);
        if (replaceRootStage) {
            solnForAgg = std::make_unique<ReplaceRootNode>(std::move(solnForAgg),
                                                           replaceRootStage->newRootExpression());
            continue;
        }

        auto matchStage = dynamic_cast<DocumentSourceMatch*>(innerStage);
        if (matchStage) {
            solnForAgg = std::make_unique<MatchNode>(std::move(solnForAgg),
                                                     matchStage->getMatchExpression()->clone());
            continue;
        }

        auto sortStage = dynamic_cast<DocumentSourceSort*>(innerStage);
        if (sortStage) {
            auto pattern =
                sortStage->getSortPattern()
                    .serialize(SortPattern::SortKeySerialization::kForPipelineSerialization)
                    .toBson();
            auto limit = sortStage->getLimit().get_value_or(0);
            solnForAgg =
                std::make_unique<SortNodeDefault>(std::move(solnForAgg),
                                                  std::move(pattern),
                                                  limit,
                                                  LimitSkipParameterization::Disabled,
                                                  query.getExpCtx()
                                                      ->getQueryKnobConfiguration()
                                                      .getQueryMaxBlockingSortMemoryUsageBytes());
            continue;
        }

        auto limitStage = dynamic_cast<DocumentSourceLimit*>(innerStage);
        if (limitStage) {
            solnForAgg = std::make_unique<LimitNode>(
                std::move(solnForAgg), limitStage->getLimit(), LimitSkipParameterization::Disabled);
            continue;
        }

        auto skipStage = dynamic_cast<DocumentSourceSkip*>(innerStage);
        if (skipStage) {
            solnForAgg = std::make_unique<SkipNode>(
                std::move(solnForAgg), skipStage->getSkip(), LimitSkipParameterization::Disabled);
            continue;
        }

        auto isSearch = search_helpers::isSearchStage(innerStage);
        auto isSearchMeta = search_helpers::isSearchMetaStage(innerStage);
        if (isSearch || isSearchMeta) {
            // In the $search case, we create the $search query solution node in
            // QueryPlanner::Plan instead of here. The empty branch here assures that we don't
            // hit the tassert below and continue in creating the query plan.
            continue;
        }

        auto unpackBucketStage = dynamic_cast<DocumentSourceInternalUnpackBucket*>(innerStage);
        if (unpackBucketStage) {
            const auto& unpacker = unpackBucketStage->bucketUnpacker();

            auto eventFilter = unpackBucketStage->eventFilter()
                ? unpackBucketStage->eventFilter()->clone()
                : nullptr;
            auto wholeBucketFilter = unpackBucketStage->wholeBucketFilter()
                ? unpackBucketStage->wholeBucketFilter()->clone()
                : nullptr;
            solnForAgg = std::make_unique<UnpackTsBucketNode>(std::move(solnForAgg),
                                                              unpacker.bucketSpec(),
                                                              std::move(eventFilter),
                                                              std::move(wholeBucketFilter),
                                                              unpacker.includeMetaField());
            continue;
        }

        tasserted(5842400, "Pipeline contains unsupported stage for SBE pushdown");
    }

    int extensionDepth = solution->extendWith(std::move(solnForAgg));

    // Assert a property that is important because of how plan-based pushdown is implemented. It
    // works by removing the number of rejected QSN stages from the canonical query pipeline,
    // assuming that one QSN stage is the equivalent of one pipeline DocumentSource.
    tassert(
        12152001,
        "Mismatch between number of stages in the QSN extension and the canonical query pipeline",
        static_cast<size_t>(extensionDepth) == innerPipelineStages.size());

    if (!skipProjectGroupOptimization) {
        solution = QueryPlannerAnalysis::removeInclusionProjectionBelowGroup(std::move(solution));
    }

    return std::move(solution);
}  // QueryPlanner::extendWithAggPipeline

StatusWith<std::unique_ptr<QuerySolution>> QueryPlanner::choosePlanForSubqueries(
    const CanonicalQuery& query,
    const QueryPlannerParams& params,
    QueryPlanner::SubqueriesPlanningResult planningResult,
    std::function<StatusWith<std::unique_ptr<QuerySolution>>(
        CanonicalQuery* cq, std::vector<unique_ptr<QuerySolution>>)> multiplanCallback) {
    for (size_t i = 0; i < planningResult.orExpression->numChildren(); ++i) {
        auto orChild = planningResult.orExpression->getChild(i);
        auto branchResult = planningResult.branches[i].get();

        if (branchResult->cachedData.get()) {
            // We can get the index tags we need out of the cache.
            Status tagStatus = tagOrChildAccordingToCache(
                branchResult->cachedData.get(), orChild, planningResult.indexMap);
            if (!tagStatus.isOK()) {
                return tagStatus;
            }
        } else if (1 == branchResult->solutions.size()) {
            QuerySolution* soln = branchResult->solutions.front().get();
            Status tagStatus =
                tagOrChildAccordingToCache(soln->cacheData.get(), orChild, planningResult.indexMap);

            // Check if 'soln' is a CLUSTERED_IXSCAN. This branch won't be tagged, and
            // 'tagStatus' will return 'NoQueryExecutionPlans'. However, this plan can be
            // executed by the OR stage.
            QuerySolutionNode* root = soln->root();
            if (!tagStatus.isOK()) {
                const bool allowPlanWithoutTag = tagStatus == ErrorCodes::NoQueryExecutionPlans &&
                    canUseClusteredCollScan(root, std::move(root->children));
                if (!allowPlanWithoutTag) {
                    return tagStatus;
                }
            }
        } else {
            // N solutions, rank them.
            tassert(11321041,
                    "branchResult->solutions must not be empty",
                    !branchResult->solutions.empty());

            auto multiPlanStatus = multiplanCallback(branchResult->canonicalQuery.get(),
                                                     std::move(branchResult->solutions));
            if (!multiPlanStatus.isOK()) {
                return multiPlanStatus;
            }

            auto bestSoln = std::move(multiPlanStatus.getValue());

            // Check that we have good cache data. For example, we don't cache things
            // for 2d indices.

            if (nullptr == bestSoln->cacheData.get()) {
                str::stream ss;
                ss << "No cache data for subchild " << orChild->debugString();
                return Status(ErrorCodes::NoQueryExecutionPlans, ss);
            }

            // The cached plan might be an indexed solution or a clustered collection scan.
            SolutionCacheData::SolutionType solnType = bestSoln->cacheData->solnType;
            bool useClusteredCollScan = false;
            if (SolutionCacheData::USE_INDEX_TAGS_SOLN != solnType) {
                if (!(SolutionCacheData::COLLSCAN_SOLN == solnType &&
                      canUseClusteredCollScan(bestSoln->root(),
                                              std::move(bestSoln->root()->children)))) {
                    str::stream ss;
                    ss << "No indexed cache data for subchild " << orChild->debugString();
                    return Status(ErrorCodes::NoQueryExecutionPlans, ss);
                } else {
                    useClusteredCollScan = true;
                }
            }

            // If the cached plan is not a clustered collection scan, add the index assignments
            // to the original query.
            if (!useClusteredCollScan) {
                Status tagStatus = QueryPlanner::tagAccordingToCache(
                    orChild, bestSoln->cacheData->tree.get(), planningResult.indexMap);
                if (!tagStatus.isOK()) {
                    str::stream ss;
                    ss << "Failed to extract indices from subchild " << orChild->debugString();
                    return tagStatus.withContext(ss);
                }
            }
        }
    }

    // We must hash the tagged MatchExpression tree before sorting it in
    // 'prepareForAccessPlanning()' to be able to distinguish some plans.
    const size_t taggedMatchExpressionHash = hashTaggedMatchExpression(
        planningResult.orExpression.get(), params.mainCollectionInfo.indexes);

    // Must do this before using the planner functionality.
    prepareForAccessPlanning(planningResult.orExpression.get());

    // Use the cached index assignments to build solnRoot. Takes ownership of '_orExpression'.
    std::unique_ptr<QuerySolutionNode> solnRoot(QueryPlannerAccess::buildIndexedDataAccess(
        query, std::move(planningResult.orExpression), params.mainCollectionInfo.indexes, params));

    if (!solnRoot) {
        str::stream ss;
        ss << "Failed to build indexed data path for subplanned query\n";
        return Status(ErrorCodes::NoQueryExecutionPlans, ss);
    }

    LOGV2_DEBUG(
        20602, 5, "Subplanner: fully tagged tree", "solnRoot"_attr = redact(solnRoot->toString()));

    auto compositeSolution =
        QueryPlannerAnalysis::analyzeDataAccess(query, params, std::move(solnRoot));

    if (nullptr == compositeSolution.get()) {
        str::stream ss;
        ss << "Failed to analyze subplanned query";
        return Status(ErrorCodes::NoQueryExecutionPlans, ss);
    }

    compositeSolution->taggedMatchExpressionHash = taggedMatchExpressionHash;

    LOGV2_DEBUG(20603,
                5,
                "Subplanner: Composite solution",
                "compositeSolution"_attr = redact(compositeSolution->toString()));

    return std::move(compositeSolution);
}

StatusWith<QueryPlanner::SubqueriesPlanningResult> QueryPlanner::planSubqueries(
    OperationContext* opCtx,
    std::function<std::unique_ptr<SolutionCacheData>(
        const CanonicalQuery& cq, const CollectionAcquisition& coll)> getSolutionCachedData,
    const CollectionAcquisition& collection,
    const CanonicalQuery& query,
    const QueryPlannerParams& params,
    ce::SamplingEstimator* samplingEstimator,
    const ce::ExactCardinalityEstimator* exactCardinality,
    ce::TopLevelSampleFields* topLevelSampleFieldNames) {
    tassert(11321042,
            fmt::format("Expected the primary match expression to be an OR, but found type {}",
                        static_cast<int>(query.getPrimaryMatchExpression()->matchType())),
            query.getPrimaryMatchExpression()->matchType() == MatchExpression::OR);  // NOLINT
    tassert(11321043,
            "Cannot plan subqueries for an $or with no children",
            query.getPrimaryMatchExpression()->numChildren() > 0);

    SubqueriesPlanningResult planningResult{query.getPrimaryMatchExpression()->clone()};
    for (size_t i = 0; i < params.mainCollectionInfo.indexes.size(); ++i) {
        const IndexEntry& ie = params.mainCollectionInfo.indexes[i];
        const auto [it, success] = planningResult.indexMap.insert(std::make_pair(ie.identifier, i));
        // Be sure the key was not already in the map.
        tassert(11321044,
                fmt::format(
                    "Failed mapping index identifier {} to {} because a {} mapping already existed",
                    ie.identifier.toString(),
                    i,
                    it->second),
                success);
        LOGV2_DEBUG(20598,
                    5,
                    "Subplanner: index number and entry",
                    "indexNumber"_attr = ie,
                    "indexEntry"_attr = i);
    }

    for (size_t i = 0; i < planningResult.orExpression->numChildren(); ++i) {
        // We need a place to shove the results from planning this branch.
        planningResult.branches.push_back(
            std::make_unique<SubqueriesPlanningResult::BranchPlanningResult>());
        auto branchResult = planningResult.branches.back().get();

        // Turn the i-th child into its own query.
        auto statusWithCQ = CanonicalQuery::makeForSubplanner(opCtx, query, i);
        if (!statusWithCQ.isOK()) {
            str::stream ss;
            ss << "Can't canonicalize subchild "
               << planningResult.orExpression->getChild(i)->debugString() << " "
               << statusWithCQ.getStatus().reason();
            return Status(ErrorCodes::BadValue, ss);
        }

        branchResult->canonicalQuery = std::move(statusWithCQ.getValue());
        branchResult->canonicalQuery->setSbeCompatible(query.isSbeCompatible());

        // Plan the i-th child. We might be able to find a plan for the i-th child in the plan
        // cache. If there's no cached plan, then we generate and rank plans using the MPS.

        // Populate branchResult->cachedData if an active cachedData entry exists.
        if (getSolutionCachedData) {
            branchResult->cachedData =
                getSolutionCachedData(*branchResult->canonicalQuery, collection);
        }

        if (branchResult->cachedData) {
            LOGV2_DEBUG(20599,
                        5,
                        "Subplanner: cached plan found",
                        "childIndex"_attr = i,
                        "numChildren"_attr = planningResult.orExpression->numChildren());
        } else {
            // No CachedSolution found. We'll have to plan from scratch.
            LOGV2_DEBUG(20600,
                        5,
                        "Subplanner: planning child",
                        "childIndex"_attr = i,
                        "numChildren"_attr = planningResult.orExpression->numChildren());

            // We don't set NO_TABLE_SCAN because peeking at the cache data will keep us from
            // considering any plan that's a collscan.
            tassert(
                11321045, "branchResult->solutions must be empty", branchResult->solutions.empty());

            auto statusWithMultiPlanSolns = samplingEstimator
                ? QueryPlanner::plan(
                      *branchResult->canonicalQuery, params, topLevelSampleFieldNames)
                : QueryPlanner::plan(*branchResult->canonicalQuery, params);

            if (!statusWithMultiPlanSolns.isOK()) {
                str::stream ss;
                ss << "Can't plan for subchild " << branchResult->canonicalQuery->toString() << " "
                   << statusWithMultiPlanSolns.getStatus().reason();
                return Status(ErrorCodes::BadValue, ss);
            }
            branchResult->solutions = std::move(statusWithMultiPlanSolns.getValue());

            LOGV2_DEBUG(20601,
                        5,
                        "Subplanner: number of solutions",
                        "numSolutions"_attr = branchResult->solutions.size());
        }
    }

    return std::move(planningResult);
}
}  // namespace mongo
