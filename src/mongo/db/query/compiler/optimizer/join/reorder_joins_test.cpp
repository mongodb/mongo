// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/optimizer/join/reorder_joins.h"

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/json.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/query/compiler/optimizer/join/join_cost_estimator_impl.h"
#include "mongo/db/query/compiler/optimizer/join/join_estimates.h"
#include "mongo/db/query/compiler/optimizer/join/join_reordering_context.h"
#include "mongo/db/query/compiler/optimizer/join/plan_enumerator_helpers.h"
#include "mongo/db/query/compiler/optimizer/join/unit_test_helpers.h"
#include "mongo/unittest/golden_test.h"
#include "mongo/unittest/unittest.h"

namespace mongo::join_ordering {

unittest::GoldenTestConfig goldenTestConfig{"src/mongo/db/test_output/query/join"};

QuerySolutionMap cloneSolnMap(const QuerySolutionMap& qsm) {
    QuerySolutionMap ret;
    for (auto&& [cq, qs] : qsm) {
        auto newQs = std::make_unique<QuerySolution>();
        newQs->setRoot(qs->root()->clone());
        ret.insert({cq, std::move(newQs)});
    }
    return ret;
}

class ReorderGraphTest : public JoinOrderingTestFixture {
protected:
    // Helper struct for intializing a namespace, its embedding, any residual filter, and indexes
    // that are available.
    struct TestNamespaceParams {
        const std::string& collName;
        boost::optional<FieldPath> embedPath;
        BSONObj filter;
        std::vector<BSONObj> indexes;
    };

    NodeId addNssWithEmbedding(TestNamespaceParams&& params) {
        auto nss = NamespaceString::createNamespaceString_forTest("test", params.collName);
        namespaces.push_back(nss);
        auto cq = makeCanonicalQuery(nss, params.filter);
        auto plan = makeCollScanPlan(nss, cq->getPrimaryMatchExpression()->clone());
        cbrCqQsns.emplace(cq.get(), std::move(plan));
        perCollIdxs.emplace(nss, makeIndexCatalogEntries(std::move(params.indexes)));
        return *graph.addNode(nss, std::move(cq), params.embedPath);
    }

    void outputSolutions(std::ostream& out,
                         const JoinReorderingContext& jCtx,
                         PlanTreeShape planShape = PlanTreeShape::ZIG_ZAG,
                         EnabledJoinMethods enabledJoinMethods = {},
                         size_t retries = 0 /* No retries. */) {
        // Ensure each solution has a different base node.
        std::set<NodeId> baseNodes;
        for (auto seed : seeds) {
            auto clonedMap = cloneSolnMap(jCtx.singleTableAccess.cbrCqQsns);
            OpDebug::JoinOptimizationMetrics::PlanEnumerationMetrics metrics;
            auto r = constructSolutionWithRandomOrder(
                jCtx,
                nullptr,
                nullptr,
                EnumerationStrategy::make(
                    planShape, PlanEnumerationMode::CHEAPEST, enabledJoinMethods, false),
                seed,
                retries,
                metrics);
            // For tests expecting an error, we uassert.
            uassertStatusOK(r.getStatus());
            auto v = std::move(r.getValue());
            ASSERT(v.soln);
            // Ensure our seeds produce different base collections.
            ASSERT(!baseNodes.contains(v.baseNode));
            baseNodes.emplace(v.baseNode);

            out << "Solution with seed " << seed << ":" << std::endl;
            out << v.soln->toString() << std::endl;
        }
    }

    void outputSolutions(std::ostream& out,
                         PlanTreeShape planShape = PlanTreeShape::ZIG_ZAG,
                         EnabledJoinMethods enabledJoinMethods = {}) {
        auto jCtx = makeContext();
        outputSolutions(out, jCtx, planShape, enabledJoinMethods);
    }
};

TEST_F(ReorderGraphTest, SimpleGraph) {
    // Show that we can reorder the base in the simplest case.
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);
    goldenCtx.outStream() << "Graph:\nA -- B" << std::endl;
    seeds = {0, 1};

    auto id1 = addNssWithEmbedding({.collName = "a", .embedPath = {}, .filter = {}, .indexes = {}});
    auto id2 = addNssWithEmbedding(
        {.collName = "b", .embedPath = FieldPath{"b"}, .filter = {}, .indexes = {}});

    resolvedPaths = {
        ResolvedPath{.nodeId = id1, .underlyingFieldPath = FieldPath{"a"}},
        ResolvedPath{.nodeId = id2, .underlyingFieldPath = FieldPath{"b"}},
    };

    graph.addSimpleEqualityEdge(id1, id2, 0 /*a*/, 1 /*b.b*/);

    outputSolutions(
        goldenCtx.outStream(), PlanTreeShape::ZIG_ZAG, EnabledJoinMethods::only(JoinMethod::NLJ));
}

TEST_F(ReorderGraphTest, TwoJoins) {
    // This graph looks like:
    // C -- A -- B
    // where A is the main collection.
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);
    goldenCtx.outStream() << "Graph:\nC -- A -- B" << std::endl;

    auto id1 = addNssWithEmbedding({.collName = "a", .embedPath = {}, .filter = {}, .indexes = {}});
    auto id2 = addNssWithEmbedding(
        {.collName = "b", .embedPath = FieldPath{"b"}, .filter = {}, .indexes = {}});
    auto id3 = addNssWithEmbedding(
        {.collName = "c", .embedPath = FieldPath{"c"}, .filter = {}, .indexes = {}});

    resolvedPaths = {
        ResolvedPath{.nodeId = id1, .underlyingFieldPath = FieldPath{"a"}},
        ResolvedPath{.nodeId = id2, .underlyingFieldPath = FieldPath{"b"}},
        ResolvedPath{.nodeId = id3, .underlyingFieldPath = FieldPath{"c"}},
    };

    graph.addSimpleEqualityEdge(id1, id2, 0 /*a*/, 1 /*b.b*/);
    graph.addSimpleEqualityEdge(id1, id3, 0 /*a*/, 2 /*c.c*/);

    seeds = {0, 4};

    // Demonstrate that different join orders are constructed with different seeds
    outputSolutions(
        goldenCtx.outStream(), PlanTreeShape::ZIG_ZAG, EnabledJoinMethods::only(JoinMethod::NLJ));
}

TEST_F(ReorderGraphTest, SimpleINLJ) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);
    goldenCtx.outStream() << "Graph:\nA -- B" << std::endl;

    // Create namespaces with indexes.
    auto id1 = addNssWithEmbedding(
        {.collName = "a", .embedPath = {}, .filter = {}, .indexes = {BSON("a" << 1)}});
    auto id2 = addNssWithEmbedding(
        {.collName = "b", .embedPath = FieldPath{"b"}, .filter = {}, .indexes = {BSON("b" << 1)}});

    resolvedPaths = {
        ResolvedPath{.nodeId = id1, .underlyingFieldPath = FieldPath{"a"}},
        ResolvedPath{.nodeId = id2, .underlyingFieldPath = FieldPath{"b"}},
    };

    graph.addSimpleEqualityEdge(id1, id2, 0 /*a*/, 1 /*b.b*/);

    seeds = {0, 1};

    // Demonstrate that different join orders are constructed with different seeds
    outputSolutions(
        goldenCtx.outStream(), PlanTreeShape::ZIG_ZAG, EnabledJoinMethods::only(JoinMethod::INLJ));
}

TEST_F(ReorderGraphTest, SimpleINLJSwapEdge) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);
    goldenCtx.outStream() << "Graph:\nB -- A" << std::endl;

    // Create namespaces with indexes.
    auto id1 = addNssWithEmbedding(
        {.collName = "a", .embedPath = {}, .filter = {}, .indexes = {BSON("a" << 1)}});
    auto id2 = addNssWithEmbedding(
        {.collName = "b", .embedPath = FieldPath{"b"}, .filter = {}, .indexes = {BSON("b" << 1)}});

    resolvedPaths = {
        ResolvedPath{.nodeId = id1, .underlyingFieldPath = FieldPath{"a"}},
        ResolvedPath{.nodeId = id2, .underlyingFieldPath = FieldPath{"b"}},
    };

    // Swap edge dir compared to previous.
    graph.addSimpleEqualityEdge(id2, id1, 1 /*b.b*/, 0 /*a*/);

    seeds = {0, 1};

    // Demonstrate that different join orders are constructed with different seeds
    outputSolutions(
        goldenCtx.outStream(), PlanTreeShape::ZIG_ZAG, EnabledJoinMethods::only(JoinMethod::INLJ));
}

TEST_F(ReorderGraphTest, MultipleINLJ) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);

    // This graph looks like:
    // C -- A -- B
    // where A is the main collection.
    goldenCtx.outStream() << "Graph:\nC -- A -- B" << std::endl;

    auto id1 = addNssWithEmbedding({.collName = "a", .embedPath = {}, .filter = {}, .indexes = {}});
    auto id2 = addNssWithEmbedding(
        {.collName = "b", .embedPath = FieldPath{"b"}, .filter = {}, .indexes = {BSON("b" << 1)}});
    auto id3 = addNssWithEmbedding(
        {.collName = "c", .embedPath = FieldPath{"c"}, .filter = {}, .indexes = {BSON("c" << 1)}});

    resolvedPaths = {
        ResolvedPath{.nodeId = id1, .underlyingFieldPath = FieldPath{"a"}},
        ResolvedPath{.nodeId = id2, .underlyingFieldPath = FieldPath{"b"}},
        ResolvedPath{.nodeId = id3, .underlyingFieldPath = FieldPath{"c"}},
    };

    graph.addSimpleEqualityEdge(id1, id2, 0 /*a*/, 1 /*b.b*/);
    graph.addSimpleEqualityEdge(id1, id3, 0 /*a*/, 2 /*c.c*/);

    auto jCtx = makeContext();
    seeds = {5, 7};
    // Demonstrate that different join orders are constructed with different seeds
    outputSolutions(goldenCtx.outStream(), jCtx, PlanTreeShape::ZIG_ZAG);

    // We can't force INLJ for node with id1 (no indexes). Pick a seed that
    // uses id1 as the base node.
    seeds = {0};
    ASSERT_THROWS_CODE(outputSolutions(goldenCtx.outStream(),
                                       jCtx,
                                       PlanTreeShape::ZIG_ZAG,
                                       EnabledJoinMethods::only(JoinMethod::INLJ)),
                       AssertionException,
                       ErrorCodes::QueryRejectedBySettings);

    goldenCtx.outStream() << "With retries force INLJ, Graph:\n C -- A -- B" << std::endl;
    outputSolutions(goldenCtx.outStream(),
                    jCtx,
                    PlanTreeShape::ZIG_ZAG,
                    EnabledJoinMethods::only(JoinMethod::INLJ),
                    11);

    // Show we can prevent INLJ for the same seed.
    seeds = {0};
    ASSERT_THROWS_CODE(outputSolutions(goldenCtx.outStream(),
                                       jCtx,
                                       PlanTreeShape::ZIG_ZAG,
                                       EnabledJoinMethods::only(JoinMethod::INLJ)),
                       AssertionException,
                       ErrorCodes::QueryRejectedBySettings);

    goldenCtx.outStream() << "No INLJ solution, Graph:\n C -- A -- B" << std::endl;
    EnabledJoinMethods methods;
    methods.unset(JoinMethod::INLJ);
    outputSolutions(goldenCtx.outStream(), jCtx, PlanTreeShape::ZIG_ZAG, methods, 1);
}

TEST_F(ReorderGraphTest, JoinWithDeps) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);

    /**
     * This graph looks like:
     * BASE -- F1 -- F2
     * where BASE is the main collection.
     *
     * Example agg on collection "base": [
     *  {$lookup: {from: “f1”, localField: “a”, foreignField: “a”, as: “f1”}},
     *  {$unwind: “$f1”},
     *  {$lookup: {from: “f2”, localField: “f1.c”, foreignField: “c”, as: “f2”}},
     *  {$unwind: “$f2”}
     * ]
     */
    goldenCtx.outStream() << "Graph:\nBASE -- F1 -- F2" << std::endl;

    auto id1 =
        addNssWithEmbedding({.collName = "base", .embedPath = {}, .filter = {}, .indexes = {}});
    auto id2 = addNssWithEmbedding(
        {.collName = "f1", .embedPath = FieldPath{"f1"}, .filter = {}, .indexes = {}});
    auto id3 = addNssWithEmbedding(
        {.collName = "f2", .embedPath = FieldPath{"f2"}, .filter = {}, .indexes = {}});

    resolvedPaths = {
        ResolvedPath{.nodeId = id1, .underlyingFieldPath = FieldPath{"a"}},
        ResolvedPath{.nodeId = id2, .underlyingFieldPath = FieldPath{"a"}},
        ResolvedPath{.nodeId = id2, .underlyingFieldPath = FieldPath{"c"}},
        ResolvedPath{.nodeId = id3, .underlyingFieldPath = FieldPath{"c"}},
    };

    graph.addSimpleEqualityEdge(id1, id2, 0 /*a*/, 1 /*f1.a*/);
    graph.addSimpleEqualityEdge(id2, id3, 2 /*f1.c*/, 3 /*f2.c*/);

    seeds = {0, 4};

    // Demonstrate that different join orders are constructed with different seeds
    outputSolutions(
        goldenCtx.outStream(), PlanTreeShape::ZIG_ZAG, EnabledJoinMethods::only(JoinMethod::NLJ));
}

TEST_F(ReorderGraphTest, INLJResidualPred) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);

    auto id1 = addNssWithEmbedding(
        {.collName = "a", .embedPath = {}, .filter = {}, .indexes = {BSON("a" << 1)}});

    BSONObj filter = fromjson("{b: {$gt: 5}}");
    auto id2 = addNssWithEmbedding({.collName = "b",
                                    .embedPath = FieldPath{"b"},
                                    .filter = filter,
                                    .indexes = {BSON("b" << 1)}});

    resolvedPaths = {
        ResolvedPath{.nodeId = id1, .underlyingFieldPath = FieldPath{"a"}},
        ResolvedPath{.nodeId = id2, .underlyingFieldPath = FieldPath{"b"}},
    };

    graph.addSimpleEqualityEdge(id1, id2, 0 /*a*/, 1 /*b.b*/);

    seeds = {0};

    goldenCtx.outStream() << "Graph:\nA -- B" << std::endl;
    outputSolutions(
        goldenCtx.outStream(), PlanTreeShape::ZIG_ZAG, EnabledJoinMethods::only(JoinMethod::INLJ));
}

// Probe using prefix
TEST_F(ReorderGraphTest, INLJUseIndexPrefix) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);

    auto id1 = addNssWithEmbedding(
        {.collName = "a", .embedPath = {}, .filter = {}, .indexes = {BSON("a" << 1)}});

    auto id2 = addNssWithEmbedding({.collName = "b",
                                    .embedPath = FieldPath{"b"},
                                    .filter = {},
                                    .indexes = {BSON("b" << 1 << "c" << 1)}});

    resolvedPaths = {
        ResolvedPath{.nodeId = id1, .underlyingFieldPath = FieldPath{"a"}},
        ResolvedPath{.nodeId = id2, .underlyingFieldPath = FieldPath{"b"}},
    };

    graph.addSimpleEqualityEdge(id1, id2, 0 /*a*/, 1 /*b.b*/);

    seeds = {0};

    goldenCtx.outStream() << "Graph:\nA -- B" << std::endl;
    outputSolutions(
        goldenCtx.outStream(), PlanTreeShape::ZIG_ZAG, EnabledJoinMethods::only(JoinMethod::INLJ));
}

// Index {b: 1, c: 1} cannot be used to satisfy join predicate on c
TEST_F(ReorderGraphTest, AvoidINLJOverIneligibleIndex) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);

    auto id1 = addNssWithEmbedding(
        {.collName = "a", .embedPath = {}, .filter = {}, .indexes = {BSON("a" << 1)}});
    auto id2 = addNssWithEmbedding({.collName = "b",
                                    .embedPath = FieldPath{"c"},
                                    .filter = {},
                                    .indexes = {BSON("b" << 1 << "c" << 1)}});

    resolvedPaths = {
        ResolvedPath{.nodeId = id1, .underlyingFieldPath = FieldPath{"a"}},
        ResolvedPath{.nodeId = id2, .underlyingFieldPath = FieldPath{"c"}},
    };

    graph.addSimpleEqualityEdge(id1, id2, 0 /*a*/, 1 /*b.c*/);

    seeds = {0, 1};
    auto jCtx = makeContext();

    goldenCtx.outStream() << "Graph:\nA -- B" << std::endl;
    outputSolutions(goldenCtx.outStream(), jCtx);

    // If we force INLJ when id2 is on the RHS we must try to use it in the enumerator & fail.
    seeds = {9};
    ASSERT_THROWS_CODE(outputSolutions(goldenCtx.outStream(),
                                       jCtx,
                                       PlanTreeShape::ZIG_ZAG,
                                       EnabledJoinMethods::only(JoinMethod::INLJ)),
                       AssertionException,
                       ErrorCodes::QueryRejectedBySettings);

    goldenCtx.outStream() << "With retries force INLJ, Graph:\nA -- B" << std::endl;
    outputSolutions(goldenCtx.outStream(),
                    jCtx,
                    PlanTreeShape::ZIG_ZAG,
                    EnabledJoinMethods::only(JoinMethod::INLJ),
                    3);
}

TEST_F(ReorderGraphTest, INLJCompoundJoinPredicate) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);

    auto id1 = addNssWithEmbedding(
        {.collName = "a", .embedPath = {}, .filter = {}, .indexes = {BSON("a" << 1)}});

    auto id2 = addNssWithEmbedding({.collName = "b",
                                    .embedPath = FieldPath{"b"},
                                    .filter = {},
                                    .indexes = {BSON("c" << 1 << "d" << 1)}});

    resolvedPaths = {
        ResolvedPath{.nodeId = id1, .underlyingFieldPath = FieldPath{"a"}},
        ResolvedPath{.nodeId = id1, .underlyingFieldPath = FieldPath{"b"}},
        ResolvedPath{.nodeId = id2, .underlyingFieldPath = FieldPath{"c"}},
        ResolvedPath{.nodeId = id2, .underlyingFieldPath = FieldPath{"d"}},
    };

    graph.addSimpleEqualityEdge(id1, id2, 0 /*a*/, 2 /*b.c*/);
    graph.addSimpleEqualityEdge(id1, id2, 1 /*b*/, 3 /*b.d*/);

    seeds = {0};

    goldenCtx.outStream() << "Graph:\nA -- B" << std::endl;
    outputSolutions(
        goldenCtx.outStream(), PlanTreeShape::ZIG_ZAG, EnabledJoinMethods::only(JoinMethod::INLJ));
}

IndexedJoinPredicate makeIndexedPredicate(std::string path) {
    return IndexedJoinPredicate{
        .op = QSNJoinPredicate::ComparisonOp::Eq,
        .field = path,
    };
}

class DetailedJoinExplainTest : public ReorderGraphTest {
protected:
    // Plans the join A -- B bottom-up. The returned solution owns the nodes keyed in 'estimates'.
    ReorderedJoinSolution plan(JoinExplainMode explainMode) {
        auto idA = addNssWithEmbedding({.collName = "a"});
        auto idB = addNssWithEmbedding({.collName = "b", .embedPath = FieldPath{"b"}});
        resolvedPaths = {{.nodeId = idA, .underlyingFieldPath = FieldPath{"a"}},
                         {.nodeId = idB, .underlyingFieldPath = FieldPath{"b"}}};
        graph.addSimpleEqualityEdge(idA, idB, 0 /*a*/, 1 /*b.b*/);
        for (const auto& nss : namespaces) {
            catStats.collStats.emplace(nss, CollectionStats{1000.0, 1000.0});
        }

        auto jCtx = makeContext();
        jCtx.explainMode = explainMode;
        FakeJoinCardinalityEstimator cardEstimator(jCtx);
        JoinCostEstimatorImpl costEstimator(jCtx, cardEstimator);
        OpDebug::JoinOptimizationMetrics::PlanEnumerationMetrics metrics;
        return uassertStatusOK(constructSolutionBottomUp(
            jCtx,
            cardEstimator,
            costEstimator,
            EnumerationStrategy::make(
                PlanTreeShape::ZIG_ZAG, PlanEnumerationMode::CHEAPEST, {}, true),
            /*populateCachedPlan=*/false,
            metrics));
    }
};

TEST_F(DetailedJoinExplainTest, NoExplainInformationWithoutExplain) {
    auto result = plan(JoinExplainMode::kNone);
    ASSERT_TRUE(result.estimates.empty());
    ASSERT_TRUE(result.rejectedSolns.empty());
}

TEST_F(DetailedJoinExplainTest, DefaultExplainOmitsDetailedEstimates) {
    auto result = plan(JoinExplainMode::kDefault);
    ASSERT_FALSE(result.estimates.empty());
    ASSERT_TRUE(result.rejectedSolns.empty());
    for (const auto& [node, est] : result.estimates) {
        ASSERT_EQ(dynamic_cast<const JoinExtraEstimateInfo*>(est.get()), nullptr)
            << node->toString();
    }
}

TEST_F(DetailedJoinExplainTest, DetailedExplainIncludesDetailedEstimates) {
    auto result = plan(JoinExplainMode::kDetailed);
    ASSERT_FALSE(result.estimates.empty());
    ASSERT_FALSE(result.rejectedSolns.empty());
    for (const auto& [node, est] : result.estimates) {
        ASSERT_NE(dynamic_cast<const JoinExtraEstimateInfo*>(est.get()), nullptr)
            << node->toString();
    }
}

TEST_F(DetailedJoinExplainTest, DefaultExplainOmitsJoinNodeIds) {
    auto result = plan(JoinExplainMode::kDefault);
    auto* join = dynamic_cast<const BinaryJoinEmbeddingNode*>(result.soln->root());
    ASSERT(join);
    ASSERT_FALSE(join->leftJoinNodeId);
    ASSERT_FALSE(join->rightJoinNodeId);
}

TEST_F(DetailedJoinExplainTest, DetailedExplainIncludesJoinNodeIds) {
    auto result = plan(JoinExplainMode::kDetailed);
    auto* join = dynamic_cast<const BinaryJoinEmbeddingNode*>(result.soln->root());
    ASSERT(join);
    // Each child scans the collection named by its join node ID, which is its index in
    // 'namespaces'.
    for (const auto& [child, id] : {std::pair{join->children[0].get(), join->leftJoinNodeId},
                                    std::pair{join->children[1].get(), join->rightJoinNodeId}}) {
        ASSERT(id) << join->toString();
        auto* scan = dynamic_cast<const CollectionScanNode*>(child);
        ASSERT(scan) << join->toString();
        ASSERT_EQ(scan->nss, namespaces.at(*id)) << join->toString();
    }
}

TEST(IndexSatisfiesJoinPredicates, SingleFieldIndex) {
    ASSERT_TRUE(indexSatisfiesJoinPredicates(fromjson("{a: 1}"),
                                             std::vector<IndexedJoinPredicate>{
                                                 makeIndexedPredicate("a"),
                                             }));
    // Field not in index.
    ASSERT_FALSE(indexSatisfiesJoinPredicates(fromjson("{a: 1}"),
                                              std::vector<IndexedJoinPredicate>{
                                                  makeIndexedPredicate("b"),
                                              }));
    // Predicate on _id satisfied by the _id index.
    ASSERT_TRUE(indexSatisfiesJoinPredicates(fromjson("{_id: 1}"),
                                             std::vector<IndexedJoinPredicate>{
                                                 makeIndexedPredicate("_id"),
                                             }));
    // Multiple predicates cannot be satisfied by a single-field index.
    ASSERT_FALSE(indexSatisfiesJoinPredicates(fromjson("{a: 1}"),
                                              std::vector<IndexedJoinPredicate>{
                                                  makeIndexedPredicate("a"),
                                                  makeIndexedPredicate("b"),
                                              }));
}

TEST(IndexSatisfiesJoinPredicates, CompoundIndex) {
    ASSERT_TRUE(indexSatisfiesJoinPredicates(
        fromjson("{a: 1, b: 1}"), std::vector<IndexedJoinPredicate>{makeIndexedPredicate("a")}));
    ASSERT_TRUE(indexSatisfiesJoinPredicates(
        fromjson("{a: 1, b: 1}"),
        std::vector<IndexedJoinPredicate>{makeIndexedPredicate("a"), makeIndexedPredicate("b")}));
    // Predicates in different order than index components
    ASSERT_TRUE(indexSatisfiesJoinPredicates(
        fromjson("{a: 1, b: 1}"),
        std::vector<IndexedJoinPredicate>{makeIndexedPredicate("b"), makeIndexedPredicate("a")}));
    ASSERT_TRUE(indexSatisfiesJoinPredicates(
        fromjson("{a: 1, b: 1, c: 1}"),
        std::vector<IndexedJoinPredicate>{makeIndexedPredicate("a"), makeIndexedPredicate("b")}));

    // Not using prefix
    ASSERT_FALSE(indexSatisfiesJoinPredicates(
        fromjson("{a: 1, b: 1}"), std::vector<IndexedJoinPredicate>{makeIndexedPredicate("b")}));
    ASSERT_FALSE(indexSatisfiesJoinPredicates(
        fromjson("{a: 1, b: 1, c: 1}"),
        std::vector<IndexedJoinPredicate>{makeIndexedPredicate("b"), makeIndexedPredicate("c")}));
    ASSERT_FALSE(indexSatisfiesJoinPredicates(
        fromjson("{a: 1, b: 1, c: 1}"),
        std::vector<IndexedJoinPredicate>{makeIndexedPredicate("a"), makeIndexedPredicate("c")}));
    // Not all components eligle to be probed
    ASSERT_FALSE(indexSatisfiesJoinPredicates(
        fromjson("{a: 1, b: 1}"), std::vector<IndexedJoinPredicate>{makeIndexedPredicate("c")}));
    ASSERT_FALSE(indexSatisfiesJoinPredicates(
        fromjson("{a: 1, b: 1}"),
        std::vector<IndexedJoinPredicate>{makeIndexedPredicate("a"), makeIndexedPredicate("c")}));
}

TEST(IndexSatisfiesJoinPredicates, DottedPaths) {
    ASSERT_TRUE(indexSatisfiesJoinPredicates(
        fromjson("{'a.a': 1, 'b.b': 1}"),
        std::vector<IndexedJoinPredicate>{makeIndexedPredicate("a.a")}));
    ASSERT_TRUE(indexSatisfiesJoinPredicates(
        fromjson("{'a.a': 1, 'b.b': 1}"),
        std::vector<IndexedJoinPredicate>{makeIndexedPredicate("a.a"),
                                          makeIndexedPredicate("b.b")}));
    ASSERT_FALSE(indexSatisfiesJoinPredicates(
        fromjson("{'a.a': 1, 'b.b': 1}"),
        std::vector<IndexedJoinPredicate>{makeIndexedPredicate("b.b")}));
}

TEST(IndexSatisfyingJoinPredicates, PreferShorterKeyPattern) {
    auto indexEntries = makeIndexCatalogEntries({
        fromjson("{a: 1, b: 1, c: 1}"),
        fromjson("{a: 1, b: 1}"),
    });
    auto res = bestIndexSatisfyingJoinPredicates(indexEntries,
                                                 std::vector<IndexedJoinPredicate>{
                                                     makeIndexedPredicate("a"),
                                                     makeIndexedPredicate("b"),
                                                 });
    ASSERT_NE(res, nullptr);
    ASSERT_BSONOBJ_EQ(BSON("a" << 1 << "b" << 1), res->descriptor()->keyPattern());
}

TEST(IndexSatisfyingJoinPredicates, SameNumberOfKeys) {
    auto indexEntries = makeIndexCatalogEntries({
        fromjson("{a: 1, b: 1, d: 1}"),
        fromjson("{a: 1, b: 1, c: 1}"),
    });
    auto res = bestIndexSatisfyingJoinPredicates(indexEntries,
                                                 std::vector<IndexedJoinPredicate>{
                                                     makeIndexedPredicate("a"),
                                                     makeIndexedPredicate("b"),
                                                 });
    ASSERT_NE(res, nullptr);
    ASSERT_BSONOBJ_EQ(fromjson("{a: 1, b: 1, c: 1}"), res->descriptor()->keyPattern());
}

TEST(IndexSatisfyingJoinPredicates, NoSatisfyingIndex) {
    auto indexEntries = makeIndexCatalogEntries({
        fromjson("{a: 1, b: 1, d: 1}"),
        fromjson("{a: 1, b: 1, c: 1}"),
    });
    auto res = bestIndexSatisfyingJoinPredicates(indexEntries,
                                                 std::vector<IndexedJoinPredicate>{
                                                     makeIndexedPredicate("a"),
                                                     makeIndexedPredicate("c"),
                                                 });
    ASSERT_EQ(res, nullptr);
}

class CachedJoinPlanTest : public ReorderGraphTest {
protected:
    // Override to mark canonical queries as SBE-compatible so they satisfy planFromCache's
    // shouldCacheQuery() check. In production, queries that reach the join plan cache are
    // always cache-eligible; this makes test CQs match that invariant.
    NodeId addNssWithEmbedding(ReorderGraphTest::TestNamespaceParams&& params) {
        auto nss = NamespaceString::createNamespaceString_forTest("test", params.collName);
        namespaces.push_back(nss);
        auto cq = makeCanonicalQuery(nss, params.filter);
        cq->setSbeCompatible(true);
        auto plan = makeCollScanPlan(nss, cq->getPrimaryMatchExpression()->clone());
        cbrCqQsns.emplace(cq.get(), std::move(plan));
        perCollIdxs.emplace(nss, makeIndexCatalogEntries(std::move(params.indexes)));
        return *graph.addNode(nss, std::move(cq), params.embedPath);
    }

    std::unique_ptr<QuerySolution> makeSolnWithCacheData(NamespaceString nss) {
        auto soln = makeCollScanPlan(std::move(nss));
        auto scd = std::make_unique<SolutionCacheData>();
        scd->solnType = SolutionCacheData::COLLSCAN_SOLN;
        soln->cacheData = std::move(scd);
        return soln;
    }

    // Build a CachedAccessPath node for the given namespace and NodeId with COLLSCAN cache data.
    std::unique_ptr<CachedJoinPlan> makeCachedAccessPath(NodeId nodeId) {
        auto scd = std::make_unique<SolutionCacheData>();
        scd->solnType = SolutionCacheData::COLLSCAN_SOLN;
        return std::make_unique<CachedJoinPlan>(
            CachedAccessPath{.nodeId = nodeId, .solnCacheData = std::move(scd)});
    }

    JoinCostEstimate zeroCostEstimate() {
        return JoinCostEstimate(zeroCE, zeroCE, zeroCE, zeroCE);
    }
};

TEST_F(CachedJoinPlanTest, BaseNodeToCachedAccessPath) {
    auto nodeId =
        addNssWithEmbedding({.collName = "a", .embedPath = {}, .filter = {}, .indexes = {}});
    auto jCtx = makeContext();

    auto soln = makeSolnWithCacheData(namespaces[0]);

    JoinPlanNodeRegistry registry;
    auto baseId = registry.registerBaseNode(nodeId, soln.get(), namespaces[0], zeroCostEstimate());

    auto result = toCachedJoinPlan(jCtx, registry, baseId);
    ASSERT(result);
    auto* ap = std::get_if<CachedAccessPath>(&result->node);
    ASSERT_NE(ap, nullptr);
    ASSERT_EQ(ap->nodeId, nodeId);
    ASSERT_NE(ap->solnCacheData, nullptr);
    ASSERT_EQ(ap->solnCacheData->solnType, SolutionCacheData::COLLSCAN_SOLN);
}

TEST_F(CachedJoinPlanTest, INLJRHSNodeToCachedInljNode) {
    auto nodeId =
        addNssWithEmbedding({.collName = "b", .embedPath = {}, .filter = {}, .indexes = {}});
    auto jCtx = makeContext();

    auto entries = makeIndexCatalogEntries({BSON("b" << 1)});
    ASSERT_EQ(entries.size(), 1u);

    JoinPlanNodeRegistry registry;
    auto inljId = registry.registerINLJRHSNode(nodeId, 0, entries[0], namespaces[0]);

    auto result = toCachedJoinPlan(jCtx, registry, inljId);
    ASSERT(result);
    auto* cached = std::get_if<CachedInljNode>(&result->node);
    ASSERT_NE(cached, nullptr);
    ASSERT_EQ(cached->nodeId, nodeId);
    // makeIndexDescriptor always assigns the name "name".
    ASSERT_EQ(cached->inljForeignIndexName, "name");
}

TEST_F(CachedJoinPlanTest, INLJJoinNodeToCachedJoinNode) {
    auto idA = addNssWithEmbedding({.collName = "a", .embedPath = {}, .filter = {}, .indexes = {}});
    auto idB = addNssWithEmbedding(
        {.collName = "b", .embedPath = {}, .filter = {}, .indexes = {BSON("b" << 1)}});

    resolvedPaths = {
        ResolvedPath{.nodeId = idA, .underlyingFieldPath = FieldPath{"a"}},
        ResolvedPath{.nodeId = idB,
                     .underlyingFieldPath = FieldPath{"b"},
                     .fieldPathAfterRenames = FieldPath{"b_renamed"}},
    };
    auto edgeId = graph.addSimpleEqualityEdge(idA, idB, 0 /*a*/, 1 /*b*/);

    auto jCtx = makeContext();
    auto solnA = makeSolnWithCacheData(namespaces[0]);

    auto entries = makeIndexCatalogEntries({BSON("b" << 1)});
    ASSERT_EQ(entries.size(), 1u);

    JoinPlanNodeRegistry registry;
    auto baseAId = registry.registerBaseNode(idA, solnA.get(), namespaces[0], zeroCostEstimate());
    auto inljBId = registry.registerINLJRHSNode(idB, *edgeId, entries[0], namespaces[1]);

    JoinSubset joinSubset(makeNodeSet(idA, idB));
    auto joinId = registry.registerJoinNode(
        joinSubset, JoinMethod::INLJ, baseAId, inljBId, zeroCostEstimate());

    auto result = toCachedJoinPlan(jCtx, registry, joinId);
    ASSERT(result);

    auto* joinNode = std::get_if<CachedJoinNode>(&result->node);
    ASSERT_NE(joinNode, nullptr);
    ASSERT_EQ(joinNode->method, JoinMethod::INLJ);
    ASSERT_EQ(joinNode->joinPredicates.size(), 1u);
    ASSERT_EQ(joinNode->joinPredicates[0].leftField.fullPath(), "a");
    ASSERT_EQ(joinNode->joinPredicates[0].rightField.fullPath(), "b_renamed");
    ASSERT_EQ(joinNode->probePredicates.size(), 1u);
    ASSERT_EQ(joinNode->probePredicates[0].leftField.fullPath(), "a");
    ASSERT_EQ(joinNode->probePredicates[0].rightField.fullPath(), "b");
    ASSERT(!joinNode->leftEmbeddingField.has_value());
    ASSERT(!joinNode->rightEmbeddingField.has_value());

    auto* leftAP = std::get_if<CachedAccessPath>(&joinNode->left->node);
    ASSERT_NE(leftAP, nullptr);

    auto* rightINLJ = std::get_if<CachedInljNode>(&joinNode->right->node);
    ASSERT_NE(rightINLJ, nullptr);
    ASSERT_EQ(rightINLJ->inljForeignIndexName, "name");
}

TEST_F(CachedJoinPlanTest, HJTwoBaseNodesToCachedJoinNode) {
    auto idA = addNssWithEmbedding({.collName = "a", .embedPath = {}, .filter = {}, .indexes = {}});
    auto idB = addNssWithEmbedding({.collName = "b", .embedPath = {}, .filter = {}, .indexes = {}});

    // PathId 0 maps to field "x" on node A; PathId 1 maps to field "y" on node B.
    resolvedPaths = {
        ResolvedPath{.nodeId = idA, .underlyingFieldPath = FieldPath{"x"}},
        ResolvedPath{.nodeId = idB, .underlyingFieldPath = FieldPath{"y"}},
    };
    graph.addSimpleEqualityEdge(idA, idB, 0 /*x*/, 1 /*y*/);

    auto jCtx = makeContext();

    auto solnA = makeSolnWithCacheData(namespaces[0]);
    auto solnB = makeSolnWithCacheData(namespaces[1]);

    JoinPlanNodeRegistry registry;
    auto leftId = registry.registerBaseNode(idA, solnA.get(), namespaces[0], zeroCostEstimate());
    auto rightId = registry.registerBaseNode(idB, solnB.get(), namespaces[1], zeroCostEstimate());

    JoinSubset joinSubset(makeNodeSet(idA, idB));
    auto joinId =
        registry.registerJoinNode(joinSubset, JoinMethod::HJ, leftId, rightId, zeroCostEstimate());

    auto result = toCachedJoinPlan(jCtx, registry, joinId);
    ASSERT(result);
    auto* joinNode = std::get_if<CachedJoinNode>(&result->node);
    ASSERT_NE(joinNode, nullptr);
    ASSERT_EQ(joinNode->method, JoinMethod::HJ);
    ASSERT_EQ(joinNode->joinPredicates.size(), 1u);
    ASSERT_EQ(joinNode->joinPredicates[0].leftField.fullPath(), "x");
    ASSERT_EQ(joinNode->joinPredicates[0].rightField.fullPath(), "y");
    ASSERT_EQ(joinNode->probePredicates.size(), 0u);
    ASSERT(!joinNode->leftEmbeddingField.has_value());
    ASSERT(!joinNode->rightEmbeddingField.has_value());

    auto* leftAP = std::get_if<CachedAccessPath>(&joinNode->left->node);
    ASSERT_NE(leftAP, nullptr);

    auto* rightAP = std::get_if<CachedAccessPath>(&joinNode->right->node);
    ASSERT_NE(rightAP, nullptr);
}

TEST_F(CachedJoinPlanTest, EmbeddingFieldPreserved) {
    auto idA = addNssWithEmbedding({.collName = "a", .embedPath = {}, .filter = {}, .indexes = {}});
    auto idB = addNssWithEmbedding(
        {.collName = "b", .embedPath = FieldPath{"b"}, .filter = {}, .indexes = {}});

    resolvedPaths = {
        ResolvedPath{.nodeId = idA, .underlyingFieldPath = FieldPath{"a"}},
        ResolvedPath{.nodeId = idB, .underlyingFieldPath = FieldPath{"b"}},
    };
    graph.addSimpleEqualityEdge(idA, idB, 0 /*a*/, 1 /*b*/);

    auto jCtx = makeContext();

    auto solnA = makeSolnWithCacheData(namespaces[0]);
    auto solnB = makeSolnWithCacheData(namespaces[1]);

    JoinPlanNodeRegistry registry;
    auto leftId = registry.registerBaseNode(idA, solnA.get(), namespaces[0], zeroCostEstimate());
    auto rightId = registry.registerBaseNode(idB, solnB.get(), namespaces[1], zeroCostEstimate());

    JoinSubset joinSubset(makeNodeSet(idA, idB));
    auto joinId =
        registry.registerJoinNode(joinSubset, JoinMethod::NLJ, leftId, rightId, zeroCostEstimate());

    auto result = toCachedJoinPlan(jCtx, registry, joinId);
    auto* joinNode = std::get_if<CachedJoinNode>(&result->node);
    ASSERT_NE(joinNode, nullptr);
    ASSERT(!joinNode->leftEmbeddingField.has_value());
    ASSERT(joinNode->rightEmbeddingField.has_value());
    ASSERT_EQ(joinNode->rightEmbeddingField->fullPath(), "b");
}

TEST_F(CachedJoinPlanTest, NestedJoinNodeThreeCollections) {
    // Graph: A -- B -- C, join plan is (A join B) join C.
    auto idA = addNssWithEmbedding({.collName = "a", .embedPath = {}, .filter = {}, .indexes = {}});
    auto idB = addNssWithEmbedding({.collName = "b", .embedPath = {}, .filter = {}, .indexes = {}});
    auto idC = addNssWithEmbedding({.collName = "c", .embedPath = {}, .filter = {}, .indexes = {}});

    resolvedPaths = {
        ResolvedPath{.nodeId = idA, .underlyingFieldPath = FieldPath{"a"}},
        ResolvedPath{.nodeId = idB, .underlyingFieldPath = FieldPath{"b"}},
        ResolvedPath{.nodeId = idC, .underlyingFieldPath = FieldPath{"c"}},
    };
    graph.addSimpleEqualityEdge(idA, idB, 0 /*a*/, 1 /*b*/);
    graph.addSimpleEqualityEdge(idB, idC, 1 /*b*/, 2 /*c*/);

    auto jCtx = makeContext();

    auto solnA = makeSolnWithCacheData(namespaces[0]);
    auto solnB = makeSolnWithCacheData(namespaces[1]);
    auto solnC = makeSolnWithCacheData(namespaces[2]);

    JoinPlanNodeRegistry registry;
    auto baseAId = registry.registerBaseNode(idA, solnA.get(), namespaces[0], zeroCostEstimate());
    auto baseBId = registry.registerBaseNode(idB, solnB.get(), namespaces[1], zeroCostEstimate());
    auto baseCId = registry.registerBaseNode(idC, solnC.get(), namespaces[2], zeroCostEstimate());

    // A join B
    JoinSubset innerSubset(makeNodeSet(idA, idB));
    auto innerJoinId = registry.registerJoinNode(
        innerSubset, JoinMethod::NLJ, baseAId, baseBId, zeroCostEstimate());

    // (A join B) join C
    JoinSubset outerSubset(makeNodeSet(idA, idB, idC));
    auto outerJoinId = registry.registerJoinNode(
        outerSubset, JoinMethod::HJ, innerJoinId, baseCId, zeroCostEstimate());

    auto result = toCachedJoinPlan(jCtx, registry, outerJoinId);
    ASSERT(result);

    // Outer node is a CachedJoinNode (HJ).
    auto* outerJoin = std::get_if<CachedJoinNode>(&result->node);
    ASSERT_NE(outerJoin, nullptr);
    ASSERT_EQ(outerJoin->method, JoinMethod::HJ);

    // Left child of outer is another CachedJoinNode (NLJ for A join B).
    ASSERT(outerJoin->left);
    auto* innerJoin = std::get_if<CachedJoinNode>(&outerJoin->left->node);
    ASSERT_NE(innerJoin, nullptr);
    ASSERT_EQ(innerJoin->method, JoinMethod::NLJ);

    // Leaves are CachedAccessPaths for A, B, C.
    auto* leafA = std::get_if<CachedAccessPath>(&innerJoin->left->node);
    ASSERT_NE(leafA, nullptr);

    auto* leafB = std::get_if<CachedAccessPath>(&innerJoin->right->node);
    ASSERT_NE(leafB, nullptr);

    auto* leafC = std::get_if<CachedAccessPath>(&outerJoin->right->node);
    ASSERT_NE(leafC, nullptr);
}

TEST_F(CachedJoinPlanTest, CachedAccessPathToQSN) {
    auto idA = addNssWithEmbedding({.collName = "a", .embedPath = {}, .filter = {}, .indexes = {}});
    auto jCtx = makeContext();

    auto cached = makeCachedAccessPath(idA);
    auto qsn = fromCachedJoinPlan(operationContext(),
                                  jCtx.joinGraph,
                                  MultipleCollectionAccessor{},
                                  jCtx.perCollIdxs,
                                  *cached);

    ASSERT_NE(qsn, nullptr);
    ASSERT_EQ(qsn->getType(), STAGE_COLLSCAN);
}

TEST_F(CachedJoinPlanTest, INLJJoinRoundTrip) {
    auto idA = addNssWithEmbedding({.collName = "a", .embedPath = {}, .filter = {}, .indexes = {}});
    auto idB = addNssWithEmbedding(
        {.collName = "b", .embedPath = {}, .filter = {}, .indexes = {BSON("b" << 1)}});

    resolvedPaths = {
        ResolvedPath{.nodeId = idA, .underlyingFieldPath = FieldPath{"a"}},
        ResolvedPath{.nodeId = idB, .underlyingFieldPath = FieldPath{"b"}},
    };
    auto edgeId = graph.addSimpleEqualityEdge(idB, idA, 1 /*b*/, 0 /*a*/);

    auto jCtx = makeContext();

    auto solnA = makeSolnWithCacheData(namespaces[0]);
    auto entries = makeIndexCatalogEntries({BSON("b" << 1)});

    JoinPlanNodeRegistry registry;
    auto baseAId = registry.registerBaseNode(idA, solnA.get(), namespaces[0], zeroCostEstimate());
    auto inljBId = registry.registerINLJRHSNode(idB, *edgeId, entries[0], namespaces[1]);

    JoinSubset joinSubset(makeNodeSet(idA, idB));
    auto joinId = registry.registerJoinNode(
        joinSubset, JoinMethod::INLJ, baseAId, inljBId, zeroCostEstimate());

    auto cached = toCachedJoinPlan(jCtx, registry, joinId);
    auto qsn = fromCachedJoinPlan(operationContext(),
                                  jCtx.joinGraph,
                                  MultipleCollectionAccessor{},
                                  jCtx.perCollIdxs,
                                  *cached);

    ASSERT_NE(qsn, nullptr);
    ASSERT_EQ(qsn->getType(), STAGE_INDEXED_NESTED_LOOP_JOIN_EMBEDDING_NODE);
    auto* inljNode = dynamic_cast<IndexedNestedLoopJoinEmbeddingNode*>(qsn.get());
    ASSERT_NE(inljNode, nullptr);
    ASSERT_EQ(inljNode->probePredicates.size(), 1u);
    ASSERT_EQ(inljNode->probePredicates[0].leftField.fullPath(), "a");
    ASSERT_EQ(inljNode->probePredicates[0].rightField.fullPath(), "b");
    ASSERT_EQ(qsn->children.size(), 2u);
    ASSERT_EQ(qsn->children[0]->getType(), STAGE_COLLSCAN);
    ASSERT_EQ(qsn->children[1]->getType(), STAGE_FETCH);
}

TEST_F(CachedJoinPlanTest, HJTwoBaseNodesRoundTrip) {
    auto idA = addNssWithEmbedding({.collName = "a", .embedPath = {}, .filter = {}, .indexes = {}});
    auto idB = addNssWithEmbedding({.collName = "b", .embedPath = {}, .filter = {}, .indexes = {}});

    resolvedPaths = {
        ResolvedPath{.nodeId = idA, .underlyingFieldPath = FieldPath{"x"}},
        ResolvedPath{.nodeId = idB, .underlyingFieldPath = FieldPath{"y"}},
    };
    graph.addSimpleEqualityEdge(idA, idB, 0 /*x*/, 1 /*y*/);

    auto jCtx = makeContext();

    auto solnA = makeSolnWithCacheData(namespaces[0]);
    auto solnB = makeSolnWithCacheData(namespaces[1]);

    JoinPlanNodeRegistry registry;
    auto leftId = registry.registerBaseNode(idA, solnA.get(), namespaces[0], zeroCostEstimate());
    auto rightId = registry.registerBaseNode(idB, solnB.get(), namespaces[1], zeroCostEstimate());

    JoinSubset joinSubset(makeNodeSet(idA, idB));
    auto joinId =
        registry.registerJoinNode(joinSubset, JoinMethod::HJ, leftId, rightId, zeroCostEstimate());

    auto cached = toCachedJoinPlan(jCtx, registry, joinId);
    auto qsn = fromCachedJoinPlan(operationContext(),
                                  jCtx.joinGraph,
                                  MultipleCollectionAccessor{},
                                  jCtx.perCollIdxs,
                                  *cached);

    ASSERT_NE(qsn, nullptr);
    ASSERT_EQ(qsn->getType(), STAGE_HASH_JOIN_EMBEDDING_NODE);
    ASSERT_EQ(qsn->children.size(), 2u);
    ASSERT_EQ(qsn->children[0]->getType(), STAGE_COLLSCAN);
    ASSERT_EQ(qsn->children[1]->getType(), STAGE_COLLSCAN);

    auto* hjNode = dynamic_cast<HashJoinEmbeddingNode*>(qsn.get());
    ASSERT_NE(hjNode, nullptr);
    ASSERT_EQ(hjNode->joinPredicates.size(), 1u);
    ASSERT_EQ(hjNode->joinPredicates[0].leftField.fullPath(), "x");
    ASSERT_EQ(hjNode->joinPredicates[0].rightField.fullPath(), "y");
    ASSERT(!hjNode->leftEmbeddingField.has_value());
    ASSERT(!hjNode->rightEmbeddingField.has_value());
}

TEST_F(CachedJoinPlanTest, EmbeddingFieldPreservedRoundTrip) {
    auto idA = addNssWithEmbedding({.collName = "a", .embedPath = {}, .filter = {}, .indexes = {}});
    auto idB = addNssWithEmbedding(
        {.collName = "b", .embedPath = FieldPath{"b"}, .filter = {}, .indexes = {}});

    resolvedPaths = {
        ResolvedPath{.nodeId = idA, .underlyingFieldPath = FieldPath{"a"}},
        ResolvedPath{.nodeId = idB, .underlyingFieldPath = FieldPath{"b"}},
    };
    graph.addSimpleEqualityEdge(idA, idB, 0 /*a*/, 1 /*b*/);

    auto jCtx = makeContext();

    auto solnA = makeSolnWithCacheData(namespaces[0]);
    auto solnB = makeSolnWithCacheData(namespaces[1]);

    JoinPlanNodeRegistry registry;
    auto leftId = registry.registerBaseNode(idA, solnA.get(), namespaces[0], zeroCostEstimate());
    auto rightId = registry.registerBaseNode(idB, solnB.get(), namespaces[1], zeroCostEstimate());

    JoinSubset joinSubset(makeNodeSet(idA, idB));
    auto joinId =
        registry.registerJoinNode(joinSubset, JoinMethod::NLJ, leftId, rightId, zeroCostEstimate());

    auto cached = toCachedJoinPlan(jCtx, registry, joinId);
    auto qsn = fromCachedJoinPlan(operationContext(),
                                  jCtx.joinGraph,
                                  MultipleCollectionAccessor{},
                                  jCtx.perCollIdxs,
                                  *cached);

    ASSERT_NE(qsn, nullptr);
    ASSERT_EQ(qsn->getType(), STAGE_NESTED_LOOP_JOIN_EMBEDDING_NODE);

    auto* nljNode = dynamic_cast<NestedLoopJoinEmbeddingNode*>(qsn.get());
    ASSERT_NE(nljNode, nullptr);
    ASSERT(!nljNode->leftEmbeddingField.has_value());
    ASSERT(nljNode->rightEmbeddingField.has_value());
    ASSERT_EQ(nljNode->rightEmbeddingField->fullPath(), "b");
}

TEST_F(CachedJoinPlanTest, NestedJoinRoundTrip) {
    // Graph: A -- B -- C, plan is (A NLJ B) HJ C.
    auto idA = addNssWithEmbedding({.collName = "a", .embedPath = {}, .filter = {}, .indexes = {}});
    auto idB = addNssWithEmbedding({.collName = "b", .embedPath = {}, .filter = {}, .indexes = {}});
    auto idC = addNssWithEmbedding({.collName = "c", .embedPath = {}, .filter = {}, .indexes = {}});

    resolvedPaths = {
        ResolvedPath{.nodeId = idA, .underlyingFieldPath = FieldPath{"a"}},
        ResolvedPath{.nodeId = idB, .underlyingFieldPath = FieldPath{"b"}},
        ResolvedPath{.nodeId = idC, .underlyingFieldPath = FieldPath{"c"}},
    };
    graph.addSimpleEqualityEdge(idA, idB, 0 /*a*/, 1 /*b*/);
    graph.addSimpleEqualityEdge(idB, idC, 1 /*b*/, 2 /*c*/);

    auto jCtx = makeContext();

    auto solnA = makeSolnWithCacheData(namespaces[0]);
    auto solnB = makeSolnWithCacheData(namespaces[1]);
    auto solnC = makeSolnWithCacheData(namespaces[2]);

    JoinPlanNodeRegistry registry;
    auto baseAId = registry.registerBaseNode(idA, solnA.get(), namespaces[0], zeroCostEstimate());
    auto baseBId = registry.registerBaseNode(idB, solnB.get(), namespaces[1], zeroCostEstimate());
    auto baseCId = registry.registerBaseNode(idC, solnC.get(), namespaces[2], zeroCostEstimate());

    JoinSubset innerSubset(makeNodeSet(idA, idB));
    auto innerJoinId = registry.registerJoinNode(
        innerSubset, JoinMethod::NLJ, baseAId, baseBId, zeroCostEstimate());

    JoinSubset outerSubset(makeNodeSet(idA, idB, idC));
    auto outerJoinId = registry.registerJoinNode(
        outerSubset, JoinMethod::HJ, innerJoinId, baseCId, zeroCostEstimate());

    auto cached = toCachedJoinPlan(jCtx, registry, outerJoinId);
    auto qsn = fromCachedJoinPlan(operationContext(),
                                  jCtx.joinGraph,
                                  MultipleCollectionAccessor{},
                                  jCtx.perCollIdxs,
                                  *cached);

    ASSERT_NE(qsn, nullptr);
    ASSERT_EQ(qsn->getType(), STAGE_HASH_JOIN_EMBEDDING_NODE);
    ASSERT_EQ(qsn->children.size(), 2u);

    // Left child is the inner NLJ.
    ASSERT_EQ(qsn->children[0]->getType(), STAGE_NESTED_LOOP_JOIN_EMBEDDING_NODE);
    ASSERT_EQ(qsn->children[0]->children.size(), 2u);
    ASSERT_EQ(qsn->children[0]->children[0]->getType(), STAGE_COLLSCAN);
    ASSERT_EQ(qsn->children[0]->children[1]->getType(), STAGE_COLLSCAN);

    // Right child is collection C.
    ASSERT_EQ(qsn->children[1]->getType(), STAGE_COLLSCAN);
}

TEST_F(CachedJoinPlanTest, SelfJoinRoundTrip) {
    // Graph: A -- A, plan is A NLJ A.
    auto idA = addNssWithEmbedding({.collName = "a", .embedPath = {}, .filter = {}, .indexes = {}});
    auto idA2 = addNssWithEmbedding(
        {.collName = "a", .embedPath = FieldPath("a"), .filter = {}, .indexes = {}});

    resolvedPaths = {
        ResolvedPath{.nodeId = idA, .underlyingFieldPath = FieldPath{"x"}},
    };
    graph.addSimpleEqualityEdge(idA, idA2, 0, 0);

    auto jCtx = makeContext();

    auto solnA1 = makeSolnWithCacheData(namespaces[0]);
    auto solnA2 = makeSolnWithCacheData(namespaces[0]);

    JoinPlanNodeRegistry registry;
    auto leftId = registry.registerBaseNode(idA, solnA1.get(), namespaces[0], zeroCostEstimate());
    auto rightId = registry.registerBaseNode(idA2, solnA2.get(), namespaces[0], zeroCostEstimate());

    JoinSubset joinSubset(makeNodeSet(idA));
    auto joinId =
        registry.registerJoinNode(joinSubset, JoinMethod::NLJ, leftId, rightId, zeroCostEstimate());

    auto cached = toCachedJoinPlan(jCtx, registry, joinId);
    auto qsn = fromCachedJoinPlan(operationContext(),
                                  jCtx.joinGraph,
                                  MultipleCollectionAccessor{},
                                  jCtx.perCollIdxs,
                                  *cached);

    ASSERT_NE(qsn, nullptr);
    ASSERT_EQ(qsn->getType(), STAGE_NESTED_LOOP_JOIN_EMBEDDING_NODE);
    ASSERT_EQ(qsn->children.size(), 2u);
    ASSERT_EQ(qsn->children[0]->getType(), STAGE_COLLSCAN);
    ASSERT_EQ(qsn->children[1]->getType(), STAGE_COLLSCAN);
}

TEST_F(CachedJoinPlanTest, ConstructSolutionBottomUpPopulatesCachedJoinPlan) {
    // Set up a simple 2-node join graph A -- B to exercise constructSolutionBottomUp.
    auto idA = addNssWithEmbedding({.collName = "a", .embedPath = {}, .filter = {}, .indexes = {}});
    auto idB = addNssWithEmbedding(
        {.collName = "b", .embedPath = FieldPath{"b"}, .filter = {}, .indexes = {}});

    resolvedPaths = {
        ResolvedPath{.nodeId = idA, .underlyingFieldPath = FieldPath{"a"}},
        ResolvedPath{.nodeId = idB, .underlyingFieldPath = FieldPath{"b"}},
    };
    graph.addSimpleEqualityEdge(idA, idB, 0 /*a*/, 1 /*b.b*/);

    // Provide catalog stats required by JoinCostEstimatorImpl.
    for (const auto& nss : namespaces) {
        catStats.collStats.emplace(nss, CollectionStats{1000.0, 1000.0});
    }

    // toCachedJoinPlan requires cacheData on each leaf solution. Replace plans in cbrCqQsns
    // with fresh collscan plans that carry SolutionCacheData.
    for (auto& [cq, soln] : cbrCqQsns) {
        soln = makeSolnWithCacheData(cq->nss());
    }

    auto jCtx = makeContext();
    FakeJoinCardinalityEstimator cardEstimator(jCtx);
    JoinCostEstimatorImpl costEstimator(jCtx, cardEstimator);

    OpDebug::JoinOptimizationMetrics::PlanEnumerationMetrics metrics;  // Unused for testing.
    auto swResult = constructSolutionBottomUp(
        jCtx,
        cardEstimator,
        costEstimator,
        EnumerationStrategy::make(PlanTreeShape::ZIG_ZAG, PlanEnumerationMode::CHEAPEST, {}, true),
        true,
        metrics);

    ASSERT_OK(swResult.getStatus());
    ASSERT_NE(nullptr, swResult.getValue().cachedJoinPlan);
}

}  // namespace mongo::join_ordering
