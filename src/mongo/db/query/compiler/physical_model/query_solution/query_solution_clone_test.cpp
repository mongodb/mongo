// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonmisc.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/fts/fts_query_noop.h"
#include "mongo/db/index/multikey_paths.h"
#include "mongo/db/matcher/expression_geo.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/query/collation/collator_interface_mock.h"
#include "mongo/db/query/compiler/logical_model/projection/projection_parser.h"
#include "mongo/db/query/compiler/logical_model/projection/projection_policies.h"
#include "mongo/db/query/compiler/metadata/index_entry.h"
#include "mongo/db/query/compiler/optimizer/index_bounds_builder/index_bounds_builder.h"
#include "mongo/db/query/compiler/optimizer/join/join_predicate.h"
#include "mongo/db/query/compiler/parsers/matcher/expression_parser.h"
#include "mongo/db/query/compiler/physical_model/query_solution/eof_node_type.h"
#include "mongo/db/query/compiler/physical_model/query_solution/query_solution.h"
#include "mongo/db/query/compiler/physical_model/query_solution/query_solution_test_util.h"
#include "mongo/db/query/compiler/physical_model/query_solution/stage_types.h"
#include "mongo/db/query/query_test_service_context.h"
#include "mongo/db/query/record_id_bound.h"
#include "mongo/db/query/record_id_range.h"
#include "mongo/db/query/record_id_range_list.h"
#include "mongo/db/record_id.h"
#include "mongo/unittest/unittest.h"

#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <typeinfo>
#include <vector>

#include <boost/algorithm/string/join.hpp>

namespace mongo {
namespace {

using namespace std::literals::string_view_literals;

/**
 * Asserts that 'copy' is a deep copy of 'original', recursing into the children. The comparison is
 * only as precise as what is observable from the node's public state: the dynamic type, the debug
 * string, the hash, the filter, and the provided sorts.
 */
void assertClonesMatch(const QuerySolutionNode& original, const QuerySolutionNode& copy) {
    ASSERT_NE(&original, &copy);
    ASSERT_TRUE(typeid(copy) == typeid(original)) << typeid(original).name();
    ASSERT_EQ(copy.getType(), original.getType());
    ASSERT_EQ(copy.toString(), original.toString());
    ASSERT_EQ(absl::Hash<QuerySolutionNode>{}(copy), absl::Hash<QuerySolutionNode>{}(original))
        << original.toString();
    // 'hitScanLimit' is deliberately not compared: it is recomputed from the tree by
    // QuerySolution::setRoot() and cloneBaseData() does not copy it.
    ASSERT_EQ(copy.physicalProps.has_value(), original.physicalProps.has_value())
        << original.toString();
    if (original.physicalProps) {
        ASSERT_TRUE(copy.distribution() == original.distribution()) << original.toString();
    }
    ASSERT_EQ(copy.providedSorts(), original.providedSorts()) << original.toString();

    ASSERT_EQ(static_cast<bool>(copy.filter), static_cast<bool>(original.filter))
        << original.toString();
    if (original.filter) {
        ASSERT_NE(copy.filter.get(), original.filter.get());
        ASSERT_TRUE(copy.filter->equivalent(original.filter.get())) << original.toString();
    }

    // The debug string of an IndexScanNode omits several of its fields.
    if (const auto* scan = dynamic_cast<const IndexScanNode*>(&original)) {
        const auto& copiedScan = static_cast<const IndexScanNode&>(copy);
        ASSERT_TRUE(copiedScan == *scan) << original.toString();
        ASSERT_TRUE(copiedScan.nss == scan->nss);
        ASSERT_EQ(copiedScan.index.multikey, scan->index.multikey);
        ASSERT_EQ(copiedScan.index.multikeyPaths, scan->index.multikeyPaths);
        ASSERT_EQ(copiedScan.allowBatching, scan->allowBatching);
        ASSERT_EQ(copiedScan.shouldDedup, scan->shouldDedup);
        ASSERT_EQ(copiedScan.queryCollator, scan->queryCollator);
        ASSERT_EQ(copiedScan.multikeyFields, scan->multikeyFields);
    }

    // The debug string of a VirtualScanNode only reports the number of documents, as printing all
    // of them would be unbounded.
    if (const auto* scan = dynamic_cast<const VirtualScanNode*>(&original)) {
        const auto& copiedScan = static_cast<const VirtualScanNode&>(copy);
        ASSERT_EQ(copiedScan.docs.size(), scan->docs.size());
        for (size_t i = 0; i < scan->docs.size(); ++i) {
            ASSERT_BSONOBJ_EQ(copiedScan.docs[i], scan->docs[i]);
        }
    }

    ASSERT_EQ(copy.children.size(), original.children.size()) << original.toString();
    for (size_t i = 0; i < original.children.size(); ++i) {
        assertClonesMatch(*original.children[i], *copy.children[i]);
    }
}

void verifyClone(const QuerySolutionNode& node) {
    auto clone = node.clone();
    assertClonesMatch(node, *clone);
}

/**
 * Builds nodes of every 'StageType' that is represented by a QuerySolutionNode, with all of their
 * fields set to non-default values, so that a clone() that forgets a field is observable.
 *
 * Every 'StageType' below 'kNumStageTypes' must either have an entry in the table of node makers
 * or be listed in 'isExecutionOnly()'. The test below enforces that at runtime, so a new stage
 * type cannot silently go untested.
 */
class CloneTestNodeFactory {
public:
    CloneTestNodeFactory() {
        registerNodeMakers();
    }

    /**
     * Execution-only stages are not represented by a QuerySolutionNode, so there is nothing to
     * clone.
     */
    static bool isExecutionOnly(StageType type) {
        static const std::set<StageType> kExecutionOnly{STAGE_BATCHED_DELETE,
                                                        STAGE_CACHED_PLAN,
                                                        STAGE_COLLSCAN_MULTI_RANGE,
                                                        STAGE_COUNT,
                                                        STAGE_DELETE,
                                                        STAGE_IDHACK,
                                                        STAGE_MOCK,
                                                        STAGE_MULTI_ITERATOR,
                                                        STAGE_MULTI_PLAN,
                                                        STAGE_QUEUED_DATA,
                                                        STAGE_RECORD_STORE_FAST_COUNT,
                                                        STAGE_SAMPLE_FROM_TIMESERIES_BUCKET,
                                                        STAGE_SPOOL,
                                                        STAGE_SUBPLAN,
                                                        STAGE_TIMESERIES_MODIFY,
                                                        STAGE_TRIAL,
                                                        STAGE_UNKNOWN,
                                                        STAGE_UNPACK_SAMPLED_TS_BUCKET,
                                                        STAGE_UPDATE};
        return kExecutionOnly.contains(type);
    }

    bool canMakeNodes(StageType type) const {
        return _makers.contains(type);
    }

    /**
     * Returns at least one node of the given type. More than one are returned for types whose
     * fields cannot all be non-default at the same time.
     */
    std::vector<std::unique_ptr<QuerySolutionNode>> makeNodes(StageType type) {
        auto nodes = _makers.at(type)();
        for (auto& node : nodes) {
            // Set the state shared by all nodes.
            if (canHaveFilter(type)) {
                node->filter = std::make_unique<EqualityMatchExpression>("filter"sv, Value(1));
            }
            if (type != STAGE_EXCHANGE) {
                // An exchange's distribution is derived from its routing.
                node->setDistribution(DistributionDesc::hashOn({FieldPath("a")}));
            }
            if (auto* withSortSet = dynamic_cast<QuerySolutionNodeWithSortSet*>(node.get())) {
                withSortSet->sortSet = ProvidedSortSet(BSON("b" << 1), {"a"});
            }
        }
        return nodes;
    }

private:
    using NodeMaker = std::function<std::vector<std::unique_ptr<QuerySolutionNode>>()>;

    /**
     * Whether the planner can attach a 'filter' to a node of this type and the stage builders apply
     * it.
     */
    static bool canHaveFilter(StageType type) {
        switch (type) {
            case STAGE_COLLSCAN:
            case STAGE_VIRTUAL_SCAN:
            case STAGE_IXSCAN:
            case STAGE_FETCH:
            case STAGE_BATCHED_FETCH:
            case STAGE_MATCH:
            case STAGE_OR:
            case STAGE_TEXT_OR:
            case STAGE_GEO_NEAR_2D:
            case STAGE_GEO_NEAR_2DSPHERE:
                return true;
            default:
                return false;
        }
    }

    const NamespaceString _nss = NamespaceString::createNamespaceString_forTest("db.main");
    const NamespaceString _foreignNss =
        NamespaceString::createNamespaceString_forTest("db.foreign");
    QueryTestServiceContext _serviceCtx;
    ServiceContext::UniqueOperationContext _opCtx = _serviceCtx.makeOperationContext();
    boost::intrusive_ptr<ExpressionContext> _expCtx =
        ExpressionContextBuilder{}.opCtx(_opCtx.get()).ns(_nss).build();
    CollatorInterfaceMock _collator{CollatorInterfaceMock::MockType::kReverseString};
    // Referenced, but not owned, by the $geoNear nodes.
    const GeoNearExpression _geoNear{"a"};

    // Referenced, but not owned, by the projection nodes.
    std::unique_ptr<MatchExpression> _projectionMatchExpr =
        uassertStatusOK(MatchExpressionParser::parse(BSONObj(), _expCtx));

    std::map<StageType, NodeMaker> _makers;

    // Registers a maker of a single node. Types that need several nodes, because their fields
    // cannot all be non-default at once, register a 'NodeMaker' in '_makers' directly.
    void addMaker(StageType type,
                  std::function<std::unique_ptr<QuerySolutionNode>()> makeSingleNode) {
        _makers[type] = [makeSingleNode = std::move(makeSingleNode)] {
            std::vector<std::unique_ptr<QuerySolutionNode>> nodes;
            nodes.push_back(makeSingleNode());
            return nodes;
        };
    }

    IndexEntry makeIndex() const {
        auto index = buildSimpleIndexEntry(BSON("a" << 1 << "b" << 1));
        index.multikey = true;
        index.multikeyPaths = MultikeyPaths{{0U}, {}};
        return index;
    }

    IndexBounds makeBounds() const {
        IndexBounds bounds;
        bounds.isSimpleRange = true;
        bounds.startKey = BSON("a" << 1 << "b" << 1);
        bounds.endKey = BSON("a" << 2 << "b" << 2);
        bounds.boundInclusion = BoundInclusion::kIncludeBothStartAndEndKeys;
        return bounds;
    }

    std::vector<interval_evaluation_tree::IET> makeIets() const {
        // One IET per field of the index key pattern.
        std::vector<interval_evaluation_tree::IET> iets;
        for (const auto* field : {"a", "b"}) {
            OrderedIntervalList oil{};
            oil.name = field;
            oil.intervals.push_back(IndexBoundsBuilder::makePointInterval(BSON("" << 1)));
            iets.push_back(
                interval_evaluation_tree::IET::make<interval_evaluation_tree::ConstNode>(oil));
        }
        return iets;
    }

    std::unique_ptr<QuerySolutionNode> makeIndexScan() const {
        auto scan = std::make_unique<IndexScanNode>(_nss, makeIndex());
        scan->direction = -1;
        scan->allowBatching = true;
        scan->addKeyMetadata = true;
        scan->shouldDedup = false;
        scan->bounds = makeBounds();
        scan->queryCollator = &_collator;
        scan->multikeyFields.insert("a");
        scan->iets = makeIets();
        return scan;
    }

    std::unique_ptr<QuerySolutionNode> makeLeaf() const {
        return std::make_unique<CollectionScanNode>(_nss);
    }

    std::vector<std::unique_ptr<QuerySolutionNode>> makeLeaves() const {
        std::vector<std::unique_ptr<QuerySolutionNode>> leaves;
        leaves.push_back(makeIndexScan());
        leaves.push_back(makeLeaf());
        return leaves;
    }

    template <typename NodeType>
    std::unique_ptr<NodeType> withTwoChildren(std::unique_ptr<NodeType> node) const {
        node->addChildren(makeLeaves());
        return node;
    }

    template <typename NodeType>
    std::unique_ptr<NodeType> withOneChild(std::unique_ptr<NodeType> node) const {
        node->children.push_back(makeIndexScan());
        return node;
    }

    boost::intrusive_ptr<Expression> makeExpression() const {
        return ExpressionFieldPath::parse(_expCtx.get(), "$a", _expCtx->variablesParseState);
    }

    std::vector<AccumulationStatement> makeAccumulators() const {
        std::vector<AccumulationStatement> accs;
        accs.push_back(AccumulationStatement::parseAccumulationStatement(
            _expCtx.get(),
            BSON("sum" << BSON("$sum" << "$a")).firstElement(),
            _expCtx->variablesParseState));
        return accs;
    }

    std::vector<QSNJoinPredicate> makeJoinPredicates() const {
        return {{QSNJoinPredicate::ComparisonOp::Eq, FieldPath("x"), FieldPath("y")}};
    }

    std::unique_ptr<QuerySolutionNode> makeEqLookup(bool withUnwind) const {
        auto children = makeLeaves();
        if (withUnwind) {
            return std::make_unique<EqLookupNode>(std::move(children),
                                                  _foreignNss,
                                                  "local",
                                                  "foreign",
                                                  "as",
                                                  EqLookupNode::LookupStrategy::kHashJoin,
                                                  /*shouldProduceBson=*/true,
                                                  /*preserveNullAndEmptyArrays=*/true,
                                                  FieldPath("idx"),
                                                  /*collationCompatibleForDilj=*/false);
        }
        return std::make_unique<EqLookupNode>(std::move(children),
                                              _foreignNss,
                                              "local",
                                              "foreign",
                                              "as",
                                              EqLookupNode::LookupStrategy::kHashJoin,
                                              /*shouldProduceBson=*/true,
                                              /*collationCompatibleForDilj=*/false);
    }

    std::unique_ptr<QuerySolutionNode> makeProjection(StageType type) {
        auto proj = projection_ast::parseAndAnalyze(
            _expCtx, BSON("a" << 1), _projectionMatchExpr.get(), BSONObj(), ProjectionPolicies{});
        switch (type) {
            case STAGE_PROJECTION_DEFAULT:
                return std::make_unique<ProjectionNodeDefault>(
                    makeIndexScan(), _projectionMatchExpr.get(), std::move(proj));
            case STAGE_PROJECTION_COVERED:
                return std::make_unique<ProjectionNodeCovered>(
                    makeIndexScan(), _projectionMatchExpr.get(), std::move(proj), BSON("a" << 1));
            default:
                return std::make_unique<ProjectionNodeSimple>(
                    makeIndexScan(), _projectionMatchExpr.get(), std::move(proj));
        }
    }

    template <typename GeoNearNode>
    std::unique_ptr<QuerySolutionNode> makeGeoNear() const {
        auto node = std::make_unique<GeoNearNode>(_nss, makeIndex());
        node->nq = &_geoNear;
        node->baseBounds = makeBounds();
        node->addPointMeta = true;
        node->addDistMeta = true;
        node->residualFilter = std::make_unique<EqualityMatchExpression>("residual"sv, Value(3));
        return node;
    }

    void registerNodeMakers() {
        _makers[STAGE_COLLSCAN] = [this] {
            // Resume scan points and RecordId bounds are mutually exclusive, so the fields that
            // are specific to one or the other need a node each.
            auto resumable = std::make_unique<CollectionScanNode>(_nss);
            resumable->hasCompatibleCollation = true;
            resumable->requestResumeToken = true;
            resumable->resumeScanPoint = ResumeScanPoint{RecordId(5), true};
            resumable->tailable = true;
            resumable->shouldTrackLatestOplogTimestamp = true;
            resumable->assertTsHasNotFallenOff = Timestamp(1, 2);
            resumable->direction = -1;
            resumable->isClustered = true;
            resumable->isOplog = true;
            resumable->shouldWaitForOplogVisibility = true;
            resumable->stopApplyingFilterAfterFirstMatch = true;

            auto bounded = std::make_unique<CollectionScanNode>(_nss);
            RecordIdRange range;
            range.maybeNarrowMin(RecordIdBound(RecordId(10)), /*inclusive=*/true);
            range.maybeNarrowMax(RecordIdBound(RecordId(20)), /*inclusive=*/false);
            bounded->rangeList = RecordIdRangeList(std::move(range));
            bounded->clusteredIndex = ClusteredIndexSpec(BSON("_id" << 1), /*unique=*/true);
            bounded->isClustered = true;

            std::vector<std::unique_ptr<QuerySolutionNode>> nodes;
            nodes.push_back(std::move(resumable));
            nodes.push_back(std::move(bounded));
            return nodes;
        };
        addMaker(STAGE_VIRTUAL_SCAN, [this] {
            return std::make_unique<VirtualScanNode>(
                std::vector<BSONArray>{BSON_ARRAY(BSON("a" << 1))},
                VirtualScanNode::ScanType::kIxscan,
                /*hasRecordId=*/true,
                BSON("a" << 1));
        });
        addMaker(STAGE_AND_HASH,
                 [this] { return withTwoChildren(std::make_unique<AndHashNode>()); });
        addMaker(STAGE_AND_SORTED,
                 [this] { return withTwoChildren(std::make_unique<AndSortedNode>()); });
        addMaker(STAGE_OR, [this] {
            auto node = withTwoChildren(std::make_unique<OrNode>());
            node->dedup = false;
            return node;
        });
        addMaker(STAGE_SORT_MERGE, [this] {
            auto node = withTwoChildren(std::make_unique<MergeSortNode>());
            node->dedup = false;
            node->sort = BSON("a" << 1);
            return node;
        });
        addMaker(STAGE_FETCH,
                 [this] { return std::make_unique<FetchNode>(makeIndexScan(), _nss); });
        addMaker(STAGE_BATCHED_FETCH,
                 [this] { return std::make_unique<BatchedFetchNode>(makeIndexScan(), _nss); });
        addMaker(STAGE_IXSCAN, [this] { return makeIndexScan(); });
        addMaker(STAGE_RETURN_KEY, [this] {
            return std::make_unique<ReturnKeyNode>(
                makeIndexScan(), std::vector<FieldPath>{FieldPath("a"), FieldPath("b.c")});
        });
        addMaker(STAGE_MATCH, [this] {
            return std::make_unique<MatchNode>(
                makeIndexScan(), std::make_unique<EqualityMatchExpression>("m"sv, Value(2)));
        });
        addMaker(STAGE_UNWIND, [this] {
            return std::make_unique<UnwindNode>(
                makeIndexScan(), UnwindNode::UnwindSpec{FieldPath("a"), true, FieldPath("idx")});
        });
        addMaker(STAGE_REPLACE_ROOT, [this] {
            return std::make_unique<ReplaceRootNode>(makeIndexScan(), makeExpression());
        });
        for (auto type :
             {STAGE_PROJECTION_DEFAULT, STAGE_PROJECTION_COVERED, STAGE_PROJECTION_SIMPLE}) {
            addMaker(type, [this, type] { return makeProjection(type); });
        }
        addMaker(STAGE_SORT_KEY_GENERATOR, [this] {
            auto node = withOneChild(std::make_unique<SortKeyGeneratorNode>());
            node->sortSpec = BSON("a" << 1);
            return node;
        });
        addMaker(STAGE_SORT_DEFAULT, [this] {
            auto node = std::make_unique<SortNodeDefault>(makeIndexScan(),
                                                          BSON("a" << 1),
                                                          /*limit=*/7,
                                                          LimitSkipParameterization::Enabled,
                                                          /*maxMemoryUsageBytes=*/1 << 20);
            node->addSortKeyMetadata = true;
            return node;
        });
        addMaker(STAGE_SORT_SIMPLE, [this] {
            auto node = std::make_unique<SortNodeSimple>(makeIndexScan(),
                                                         BSON("a" << 1),
                                                         /*limit=*/7,
                                                         LimitSkipParameterization::Enabled,
                                                         /*maxMemoryUsageBytes=*/1 << 20);
            node->addSortKeyMetadata = true;
            return node;
        });
        addMaker(STAGE_LIMIT, [this] {
            return std::make_unique<LimitNode>(
                makeIndexScan(), 5, LimitSkipParameterization::Enabled);
        });
        addMaker(STAGE_SKIP, [this] {
            return std::make_unique<SkipNode>(
                makeIndexScan(), 3, LimitSkipParameterization::Enabled);
        });
        addMaker(STAGE_GEO_NEAR_2D, [this] { return makeGeoNear<GeoNear2DNode>(); });
        addMaker(STAGE_GEO_NEAR_2DSPHERE, [this] { return makeGeoNear<GeoNear2DSphereNode>(); });
        addMaker(STAGE_SHARDING_FILTER,
                 [this] { return withOneChild(std::make_unique<ShardingFilterNode>()); });
        addMaker(STAGE_DISTINCT_SCAN, [this] {
            auto node = std::make_unique<DistinctNode>(_nss, makeIndex());
            node->bounds = makeBounds();
            node->queryCollator = &_collator;
            node->fieldNo = 1;
            node->direction = -1;
            node->isShardFiltering = true;
            node->isFetching = true;
            node->unwindsArrays = true;
            return node;
        });
        addMaker(STAGE_COUNT_SCAN, [this] {
            auto node = std::make_unique<CountScanNode>(_nss, makeIndex());
            node->startKey = BSON("a" << 1 << "b" << 1);
            node->startKeyInclusive = true;
            node->endKey = BSON("a" << 2 << "b" << 2);
            node->endKeyInclusive = true;
            node->iets = makeIets();
            return node;
        });
        addMaker(STAGE_EOF,
                 [] { return std::make_unique<EofNode>(eof_node::PredicateEvalsToFalse); });
        addMaker(STAGE_TEXT_OR, [this] {
            auto node = withTwoChildren(std::make_unique<TextOrNode>());
            node->dedup = false;
            return node;
        });
        addMaker(STAGE_TEXT_MATCH, [this] {
            auto ftsQuery = std::make_unique<fts::FTSQueryNoop>();
            ftsQuery->setQuery("search terms");
            ftsQuery->setLanguage("english");
            ftsQuery->setCaseSensitive(true);
            ftsQuery->setDiacriticSensitive(true);
            auto node = std::make_unique<TextMatchNode>(
                _nss, makeIndex(), std::move(ftsQuery), /*wantTextScore=*/true);
            node->indexPrefix = BSON("p" << 1);
            node->numPrefixFields = 2;
            return node;
        });
        addMaker(STAGE_GROUP, [this] {
            return std::make_unique<GroupNode>(makeIndexScan(),
                                               makeExpression(),
                                               makeAccumulators(),
                                               /*merging=*/true,
                                               /*willBeMerged=*/true,
                                               /*shouldProduceBson=*/false,
                                               OrderedPathSet{"_id", "a.b"},
                                               /*eligibleForStreamingGroup=*/true);
        });
        addMaker(STAGE_STREAMING_GROUP, [this] {
            return std::make_unique<StreamingGroupNode>(makeIndexScan(),
                                                        makeExpression(),
                                                        makeAccumulators(),
                                                        /*shouldProduceBson=*/false,
                                                        OrderedPathSet{"_id", "a.b"});
        });
        addMaker(STAGE_EXCHANGE, [this] {
            return std::make_unique<ExchangeNode>(makeIndexScan(),
                                                  ExchangeRouting::hashOn({FieldPath("a")}));
        });
        addMaker(STAGE_EQ_LOOKUP, [this] { return makeEqLookup(/*withUnwind=*/false); });
        addMaker(STAGE_EQ_LOOKUP_UNWIND, [this] { return makeEqLookup(/*withUnwind=*/true); });
        addMaker(STAGE_SENTINEL, [] { return std::make_unique<SentinelNode>(); });
        addMaker(STAGE_SEARCH, [this] {
            return std::make_unique<SearchNode>(_nss,
                                                /*isSearchMeta=*/true,
                                                BSON("query" << "q"),
                                                /*limit=*/10,
                                                BSON("score" << 1),
                                                /*remoteCursorId=*/42,
                                                BSON("var" << 1));
        });
        addMaker(STAGE_UNPACK_TS_BUCKET, [this] {
            timeseries::BucketSpec spec{"time",
                                        std::string("tag"),
                                        {"_id", "a", "time"},
                                        timeseries::BucketSpec::Behavior::kInclude};
            spec.addComputedMetaProjFields("tag");
            spec.setUsesExtendedRange(true);
            return std::make_unique<UnpackTsBucketNode>(
                makeIndexScan(),
                spec,
                std::make_unique<EqualityMatchExpression>("event"sv, Value(4)),
                std::make_unique<EqualityMatchExpression>("bucket"sv, Value(5)),
                /*includeMeta=*/true);
        });
        addMaker(STAGE_HASH_JOIN_EMBEDDING_NODE, [this] {
            return std::make_unique<HashJoinEmbeddingNode>(makeIndexScan(),
                                                           makeLeaf(),
                                                           makeJoinPredicates(),
                                                           FieldPath("left"),
                                                           FieldPath("right"));
        });
        addMaker(STAGE_NESTED_LOOP_JOIN_EMBEDDING_NODE, [this] {
            return std::make_unique<NestedLoopJoinEmbeddingNode>(makeIndexScan(),
                                                                 makeLeaf(),
                                                                 makeJoinPredicates(),
                                                                 FieldPath("left"),
                                                                 FieldPath("right"));
        });
        addMaker(STAGE_INDEXED_NESTED_LOOP_JOIN_EMBEDDING_NODE, [this] {
            return std::make_unique<IndexedNestedLoopJoinEmbeddingNode>(
                makeIndexScan(),
                std::make_unique<FetchNode>(
                    std::make_unique<IndexProbeNode>(_foreignNss, makeIndex()), _foreignNss),
                makeJoinPredicates(),
                std::vector<QSNJoinPredicate>{
                    {QSNJoinPredicate::ComparisonOp::Eq, FieldPath("p"), FieldPath("q")}},
                FieldPath("left"),
                FieldPath("right"));
        });
        addMaker(STAGE_INDEX_PROBE_NODE,
                 [this] { return std::make_unique<IndexProbeNode>(_foreignNss, makeIndex()); });
    }
};

TEST(QuerySolutionCloneTest, CloneMatchesOriginalForEveryNodeType) {
    CloneTestNodeFactory factory;
    std::vector<std::string> failures;
    for (int i = 0; i < kNumStageTypes; ++i) {
        const auto type = static_cast<StageType>(i);
        if (CloneTestNodeFactory::isExecutionOnly(type)) {
            ASSERT_FALSE(factory.canMakeNodes(type))
                << "stage type " << i << " is listed as execution-only but has a node maker";
            continue;
        }
        // A failure here means that a stage type was added: write a node maker for it, or list it
        // as execution-only if it is not represented by a QuerySolutionNode.
        ASSERT_TRUE(factory.canMakeNodes(type)) << "no node maker for stage type " << i;

        auto nodes = factory.makeNodes(type);
        ASSERT_FALSE(nodes.empty()) << "no nodes made for stage type " << i;
        for (size_t variant = 0; variant < nodes.size(); ++variant) {
            const auto& node = nodes[variant];
            ASSERT_EQ(node->getType(), type)
                << "node maker built the wrong node for stage type " << i;
            // Keep going after a failure so that a single run reports every node type that is
            // broken.
            try {
                verifyClone(*node);
            } catch (const unittest::TestAssertionFailureException&) {
                // 'nodeStageTypeToString' returns "UNKNOWN" for the stage types it does not name,
                // so the enumerator is reported alongside it to keep the failure identifiable.
                failures.emplace_back(str::stream() << nodeStageTypeToString(node.get()) << " ("
                                                    << i << ", variant " << variant << ")");
            }
        }
    }
    ASSERT_TRUE(failures.empty()) << "clone() does not preserve all of the state of: "
                                  << boost::algorithm::join(failures, ", ");
}

}  // namespace
}  // namespace mongo
