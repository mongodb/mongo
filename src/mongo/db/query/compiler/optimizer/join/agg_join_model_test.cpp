// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/optimizer/join/agg_join_model.h"

#include "mongo/base/checked_cast.h"
#include "mongo/bson/json.h"
#include "mongo/db/matcher/expression_leaf.h"
#include "mongo/db/matcher/expression_text_noop.h"
#include "mongo/db/pipeline/document_source_group.h"
#include "mongo/db/query/canonical_query.h"
#include "mongo/db/query/collation/collator_factory_interface.h"
#include "mongo/db/query/collation/collator_factory_mock.h"
#include "mongo/db/query/collation/collator_interface_mock.h"
#include "mongo/db/query/compiler/optimizer/join/agg_join_model_fixture.h"
#include "mongo/db/query/compiler/optimizer/join/predicate_inferer.h"
#include "mongo/db/query/compiler/parsers/matcher/parsed_match_expression_for_test.h"
#include "mongo/db/service_context.h"
#include "mongo/unittest/golden_test.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/tick_source_mock.h"

#include <memory>
#include <string_view>

namespace mongo::join_ordering {
namespace {

using namespace std::literals::string_view_literals;

unittest::GoldenTestConfig goldenTestConfig{"src/mongo/db/test_output/query/join/agg_join_model"};

using mongo::ParsedMatchExpressionForTest;
using PipelineAnalyzerTest = AggJoinModelFixture;

// Pipeline with join A.a = B.a and STP 'B.a = 3', so 'a = 3' is inferred onto node 0.
constexpr auto kSameFieldLookupPipeline = R"([
    {
        $lookup: {
            from: "B",
            localField: "a",
            foreignField: "a",
            pipeline: [{$match: {a: 3}}],
            as: "final"
        }
    },
    { $unwind: "$final" }
    ])";

void useReverseStringCollator(ExpressionContext* expCtx) {
    CollatorFactoryInterface::set(expCtx->getOperationContext()->getServiceContext(),
                                  std::make_unique<CollatorFactoryMock>());
    expCtx->setCollator(
        std::make_shared<CollatorInterfaceMock>(CollatorInterfaceMock::MockType::kReverseString));
}

std::vector<std::string> sortedAndChildStrings(const MatchExpression* expr) {
    ASSERT_EQ(expr->matchType(), MatchExpression::AND);
    auto* andExpr = static_cast<const AndMatchExpression*>(expr);
    size_t start = 0;
    if (andExpr->numChildren() > 0 &&
        andExpr->getChild(0)->matchType() == MatchExpression::EXPRESSION) {
        // Treat leading $expr child as redundant and ignore it.
        start = 1;
    }
    std::vector<std::string> out;
    out.reserve(andExpr->numChildren());
    for (size_t i = start; i < andExpr->numChildren(); ++i) {
        out.push_back(andExpr->getChild(i)->toString());
    }
    std::sort(out.begin(), out.end());
    return out;
}

class JoinTypeInferenceMetricsTest : public AggJoinModelFixture {
public:
    std::unique_ptr<ScopedGlobalServiceContextForTest> makeScopedServiceContext() override {
        auto tickSource = std::make_unique<TickSourceMock<Microseconds>>();
        tickSource->setAdvanceOnRead(Microseconds{1});
        return std::make_unique<ScopedGlobalServiceContextForTest>(
            ServiceContext::make(nullptr, nullptr, std::move(tickSource)),
            shouldSetupTransportLayer());
    }

private:
    unittest::ServerParameterGuard _typeInferenceGuard{"featureFlagQueryTypeInference", true};
};

TEST_F(JoinTypeInferenceMetricsTest, RecordsTypeInferenceMetricsOnSuccess) {
    auto pipeline = makePipeline(R"([
        {$match: {a: {$not: {$type: 'array'}}}},
        {$lookup: {from: 'B', localField: 'a', foreignField: 'b', as: 'fromB', pipeline: [
            {$match: {b: {$not: {$type: 'array'}}}}
        ]}},
        {$unwind: '$fromB'}
    ])",
                                 {"B"});
    markFieldsAsScalar(*pipeline, {}, {{"B", {"b"sv}}});

    auto model =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());

    ASSERT_OK(model);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_EQ(getJoinOptMetrics().typeInferenceTimeMicros, 1);
    ASSERT_EQ(getJoinOptMetrics().numTypeInferenceRequests, 1);
    ASSERT_EQ(getJoinOptMetrics().numNonArrayTypeInferenceRequests, 1);
}

TEST_F(JoinTypeInferenceMetricsTest, RecordsTypeInferenceMetricsOnFallback) {
    auto pipeline = makePipeline(R"([
        {$match: {a: {$not: {$type: 'array'}}}},
        {$lookup: {from: 'B', localField: 'a', foreignField: 'b', as: 'fromB', pipeline: [
            {$match: {b: {$not: {$type: 'array'}}}}
        ]}},
        {$unwind: '$fromB'},
        {$lookup: {from: 'C', as: 'fromC', pipeline: [{$match: {c: 1}}]}},
        {$unwind: '$fromC'}
    ])",
                                 {"B", "C"});
    markFieldsAsScalar(*pipeline, {}, {{"B", {"b"sv}}});

    auto model =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());

    ASSERT_NOT_OK(model);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kGraphDisconnected));
    ASSERT_EQ(getJoinOptMetrics().typeInferenceTimeMicros, 1);
    ASSERT_EQ(getJoinOptMetrics().numTypeInferenceRequests, 1);
    ASSERT_EQ(getJoinOptMetrics().numNonArrayTypeInferenceRequests, 1);
}

TEST_F(JoinTypeInferenceMetricsTest, RecordsIneffectiveNonArrayTypeInference) {
    auto pipeline = makePipeline(R"([
        {$match: {a: {$type: 'number'}}},
        {$lookup: {from: 'B', localField: 'a', foreignField: 'b', as: 'fromB'}},
        {$unwind: '$fromB'}
    ])",
                                 {"B"});
    markFieldsAsScalar(*pipeline, {}, {{"B", {"b"sv}}});

    auto model =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());

    ASSERT_NOT_OK(model);
    ASSERT_EQ(getJoinOptMetrics().fallbackReason, JoinFallbackReason::kPredicateFieldCouldBeArray);
    ASSERT_EQ(getJoinOptMetrics().typeInferenceTimeMicros, 1);
    ASSERT_EQ(getJoinOptMetrics().numTypeInferenceRequests, 1);
    ASSERT_EQ(getJoinOptMetrics().numNonArrayTypeInferenceRequests, 0);
}

TEST_F(JoinTypeInferenceMetricsTest, ScalarMetadataNeedsNoTypeInference) {
    auto pipeline = makePipeline(R"([
        {$match: {a: {$not: {$type: 'array'}}}},
        {$lookup: {from: 'B', localField: 'a', foreignField: 'b', as: 'fromB'}},
        {$unwind: '$fromB'}
    ])",
                                 {"B"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"B", {"b"sv}}});

    auto model =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());

    ASSERT_OK(model);
    ASSERT_EQ(getJoinOptMetrics().typeInferenceTimeMicros, 0);
    ASSERT_EQ(getJoinOptMetrics().numTypeInferenceRequests, 0);
    ASSERT_EQ(getJoinOptMetrics().numNonArrayTypeInferenceRequests, 0);
}

TEST_F(PipelineAnalyzerTest, InferSingleTablePredicateOnSameField) {
    // For join A.a = B.a and STP B.a = 3, we can infer access path A.a = 3
    auto pipeline = makePipeline(kSameFieldLookupPipeline, {"B"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"B", {"a"sv}}});
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 1);
    // a single edge: trivially a clique, a chain, and a star.
    ASSERT_TRUE(getJoinOptMetrics().isClique);
    ASSERT_FALSE(getJoinOptMetrics().isCycle);
    ASSERT_TRUE(getJoinOptMetrics().isChain);
    ASSERT_TRUE(getJoinOptMetrics().isStar);
    auto& joinModel = swJoinModel.getValue();
    auto& joinGraph = joinModel.getGraph();

    ASSERT_EQ(joinGraph.numNodes(), 2);

    auto* baseCollCQ = joinGraph.accessPathAt((NodeId)0);
    ASSERT_EQ(baseCollCQ->nss().coll(), "pipeline_test");
    auto expectedChildren = "{ a: { $eq: 3 } }";
    ASSERT_EQ(expectedChildren, baseCollCQ->getPrimaryMatchExpression()->toString());

    auto* bCollCQ = joinGraph.accessPathAt((NodeId)1);
    ASSERT_EQ(bCollCQ->nss().coll(), "B");
    expectedChildren = "{ a: { $eq: 3 } }";
    ASSERT_EQ(expectedChildren, bCollCQ->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, InferSingleTablePredicatePreservesExpressionContextState) {
    getExpCtx()->setAllowDiskUse(true);
    getExpCtx()->setExplain(ExplainOptions::Verbosity::kQueryPlanner);
    useReverseStringCollator(getExpCtx().get());
    const auto letVarId = getExpCtx()->variablesParseState.defineVariable("joinTestVar");
    getExpCtx()->variables.setConstantValue(letVarId, Value(17));

    auto pipeline = makePipeline(kSameFieldLookupPipeline, {"B"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"B", {"a"sv}}});
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 1);

    auto& joinGraph = swJoinModel.getValue().getGraph();
    ASSERT_EQ(joinGraph.numNodes(), 2);
    for (size_t i = 0; i < joinGraph.numNodes(); ++i) {
        const auto* accessPath = joinGraph.accessPathAt((NodeId)i);
        ASSERT_TRUE(accessPath->getExpCtx()->getAllowDiskUse())
            << "node " << i << " (" << accessPath->nss().toStringForErrorMsg()
            << ") lost 'allowDiskUse' from the original ExpressionContext";
        ASSERT_TRUE(CollatorInterface::collatorsMatch(accessPath->getCollatorShared().get(),
                                                      getExpCtx()->getCollator()))
            << "node " << i << " (" << accessPath->nss().toStringForErrorMsg()
            << ") lost the collator from the original ExpressionContext";
        ASSERT_TRUE(accessPath->getExpCtx()->getExplain() ==
                    ExplainOptions::Verbosity::kQueryPlanner)
            << "node " << i << " (" << accessPath->nss().toStringForErrorMsg()
            << ") lost the explain verbosity from the original ExpressionContext";
        ASSERT_EQ(accessPath->getExpCtx()->variables.getValue(letVarId, Document{}).getInt(), 17)
            << "node " << i << " (" << accessPath->nss().toStringForErrorMsg()
            << ") lost let variables from the original ExpressionContext";
    }
}

TEST_F(PipelineAnalyzerTest, CloneCQWithUpdatedFilterPreservesSourceState) {
    getExpCtx()->setAllowDiskUse(true);
    getExpCtx()->setExplain(ExplainOptions::Verbosity::kQueryPlanner);
    useReverseStringCollator(getExpCtx().get());
    const auto letVarId = getExpCtx()->variablesParseState.defineVariable("joinTestVar");
    getExpCtx()->variables.setConstantValue(letVarId, Value(17));
    const auto& nss = getExpCtx()->getNamespaceString();
    auto pathArrayness = std::make_shared<PathArrayness>();
    pathArrayness->addPath(FieldPath("a"), MultikeyComponents{}, /*isFullRebuild=*/true);
    getExpCtx()->setPathArraynessForNss(nss, std::move(pathArrayness));

    const auto projectionBson = fromjson("{_id: 0, a: 1}");
    const auto collationBson = getExpCtx()->getCollatorBSON().getOwned();
    auto fcrOld = std::make_unique<FindCommandRequest>(nss);
    fcrOld->setFilter(fromjson("{a: 3}"));
    fcrOld->setProjection(projectionBson);
    fcrOld->setCollation(collationBson);
    auto cqOld = uassertStatusOK(CanonicalQuery::make(
        {.expCtx = getExpCtx(),
         .parsedFind = ParsedFindCommandParams{.findCommand = std::move(fcrOld)}}));

    ParsedMatchExpressionForTest newFilter("{b: 5}");
    auto swCq =
        cloneCQWithUpdatedFilter(*cqOld, newFilter.release(), /*enableSimplification=*/true);
    ASSERT_OK(swCq);

    const auto& rebuiltFcr = swCq.getValue()->getFindCommandRequest();
    ASSERT_EQ(swCq.getValue()->nss(), cqOld->nss());
    ASSERT_BSONOBJ_EQ(rebuiltFcr.getFilter(), fromjson("{b: {$eq: 5}}"));
    ASSERT_BSONOBJ_EQ(rebuiltFcr.getProjection(), projectionBson);
    ASSERT_BSONOBJ_EQ(rebuiltFcr.getCollation(), collationBson);
    ASSERT_EQ(swCq.getValue()->getPrimaryMatchExpression()->matchType(), MatchExpression::EQ);

    const auto& rebuiltExpCtx = swCq.getValue()->getExpCtx();
    ASSERT_TRUE(rebuiltExpCtx->getAllowDiskUse());
    ASSERT_TRUE(rebuiltExpCtx->getExplain() == ExplainOptions::Verbosity::kQueryPlanner);
    ASSERT_EQ(rebuiltExpCtx->getCollator(), getExpCtx()->getCollator());
    ASSERT_EQ(rebuiltExpCtx->variables.getValue(letVarId, Document{}).getInt(), 17);
    ASSERT_FALSE(rebuiltExpCtx->canPathBeArrayForNss(FieldRef("a"sv), nss));
    ASSERT_TRUE(rebuiltExpCtx->canPathBeArrayForNss(FieldRef("b"sv), nss));
}

TEST_F(PipelineAnalyzerTest, CloneCQWithUpdatedFilterSimplifiesOnlyWhenEnabled) {
    getExpCtx()->setInLookup(true);
    auto fcrOld = std::make_unique<FindCommandRequest>(getExpCtx()->getNamespaceString());

    fcrOld->setFilter(fromjson("{$and: [{a: 1}, {$or: [{a: 1}, {b: 2}]}]}"));
    auto cqOld = uassertStatusOK(CanonicalQuery::make(
        {.expCtx = getExpCtx(),
         .parsedFind = ParsedFindCommandParams{.findCommand = std::move(fcrOld)}}));

    auto snapshot = cloneCQWithUpdatedFilter(
        *cqOld, cqOld->getPrimaryMatchExpression()->clone(), /*enableSimplification=*/false);
    ASSERT_OK(snapshot.getStatus());
    ASSERT_EQ(snapshot.getValue()->getPrimaryMatchExpression()->toString(),
              cqOld->getPrimaryMatchExpression()->toString());

    // The Boolean simplifier absorbs 'a = 1 AND (a = 1 OR b = 2)' to 'a = 1'.
    auto rebuilt = cloneCQWithUpdatedFilter(
        *cqOld, cqOld->getPrimaryMatchExpression()->clone(), /*enableSimplification=*/true);
    ASSERT_OK(rebuilt.getStatus());
    const auto* rebuiltFilter = rebuilt.getValue()->getPrimaryMatchExpression();
    ASSERT_EQ(rebuiltFilter->matchType(), MatchExpression::EQ);
    ASSERT_EQ(rebuiltFilter->path(), "a"sv);
    ASSERT_EQ(static_cast<const EqualityMatchExpression*>(rebuiltFilter)->getData().number(), 1);
}

TEST_F(PipelineAnalyzerTest, InferSingleTablePredicateExprNonSimpleCollation) {
    useReverseStringCollator(getExpCtx().get());

    // $expr STP 'C.c = 10' over join A.c = C.c, so a predicate is inferred onto node 0.
    auto query = R"([
    {
        $lookup: {
            from: "C",
            let: { c_val: "$c" },
            pipeline: [
                { $match: { $expr: { $and: [ { $eq: ["$c", "$$c_val"] }, { $eq: ["$c", 10] } ] } } }
            ],
            as: "Cdocs"
        }
    },
    { $unwind: "$Cdocs" }
    ])";
    auto pipeline = makePipeline(query, {"C"});
    markFieldsAsScalar(*pipeline, {"c"sv}, {{"C", {"c"sv}}});
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 1);

    auto& joinGraph = swJoinModel.getValue().getGraph();
    ASSERT_EQ(joinGraph.numNodes(), 2);

    // The inferred predicate reached the rebuilt node 0.
    const auto* rebuiltAccessPath = joinGraph.accessPathAt((NodeId)0);
    ASSERT_EQ("{ c: { $eq: 10 } }", rebuiltAccessPath->getPrimaryMatchExpression()->toString());

    ASSERT_TRUE(CollatorInterface::collatorsMatch(rebuiltAccessPath->getCollatorShared().get(),
                                                  getExpCtx()->getCollator()))
        << "the rebuilt node lost the collator from the original ExpressionContext";

    const auto* inferredEq = rebuiltAccessPath->getPrimaryMatchExpression();
    ASSERT_EQ(inferredEq->matchType(), MatchExpression::EQ);
    ASSERT_EQ(static_cast<const ComparisonMatchExpressionBase*>(inferredEq)->getCollator(),
              rebuiltAccessPath->getExpCtx()->getCollator())
        << "the rebuilt filter is not bound to its own ExpressionContext's collator";
}

TEST_F(PipelineAnalyzerTest, InferSingleTablePredicateOnDiffField) {
    // For join A.a = B.b and STP B.b = 3, we can infer access path A.a = 3
    auto query = R"([
    {
        $lookup: {
            from: "B",
            localField: "a",
            foreignField: "b",
            pipeline: [{$match: {b: 3}}],
            as: "final"
        }
    },
    { $unwind: "$final" }
    ])";

    auto pipeline = makePipeline(query, {"B"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"B", {"b"sv}}});
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 1);
    auto& joinModel = swJoinModel.getValue();
    auto& joinGraph = joinModel.getGraph();

    ASSERT_EQ(joinGraph.numNodes(), 2);

    auto* baseCollCQ = joinGraph.accessPathAt((NodeId)0);
    ASSERT_EQ(baseCollCQ->nss().coll(), "pipeline_test");
    auto expectedChildren = "{ a: { $eq: 3 } }";
    ASSERT_EQ(expectedChildren, baseCollCQ->getPrimaryMatchExpression()->toString());

    auto* bCollCQ = joinGraph.accessPathAt((NodeId)1);
    ASSERT_EQ(bCollCQ->nss().coll(), "B");
    expectedChildren = "{ b: { $eq: 3 } }";
    ASSERT_EQ(expectedChildren, bCollCQ->getPrimaryMatchExpression()->toString());

    // For join A.a = B.b and STP A.a = 100, we can infer access path B.b = 100.
    query = R"([
        { $match: { a: 100 } },
        {
            $lookup: {
                from: "B",
                localField: "a",
                foreignField: "b",
                as: "joined"
            }
        },
        { $unwind: "$joined" }
    ])";

    pipeline = makePipeline(query, {"B"});
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 1);
    auto& joinModel2 = swJoinModel.getValue();
    auto& joinGraph2 = joinModel2.getGraph();
    ASSERT_EQ(joinGraph2.numNodes(), 2);

    baseCollCQ = joinGraph2.accessPathAt((NodeId)0);
    ASSERT_EQ(baseCollCQ->nss().coll(), "pipeline_test");
    expectedChildren = "{ a: { $eq: 100 } }";
    ASSERT_EQ(expectedChildren, baseCollCQ->getPrimaryMatchExpression()->toString());

    bCollCQ = joinGraph2.accessPathAt((NodeId)1);
    ASSERT_EQ(bCollCQ->nss().coll(), "B");
    expectedChildren = "{ b: { $eq: 100 } }";
    ASSERT_EQ(expectedChildren, bCollCQ->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, PropagateSomeButNotAllSTPs) {
    // For join A.a = B.b and STPs A.x = 100, B.b = 3, we propagate A.a = 3 but *not*  B.x = 100.
    const auto query = R"([
        { $match: { x: 100 } },
        {
            $lookup: {
                from: "B",
                localField: "a",
                foreignField: "b",
                pipeline: [{$match: {b: 3}}],
                as: "joined"
            }
        },
        { $unwind: "$joined" }
    ])";
    auto pipeline = makePipeline(query, {"B"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"B", {"b"sv}}});
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 1);
    auto& joinModel = swJoinModel.getValue();
    auto& joinGraph = joinModel.getGraph();

    const auto* baseCollCQ = joinGraph.accessPathAt((NodeId)0);
    ASSERT_EQ(baseCollCQ->nss().coll(), "pipeline_test");
    auto expectedChildren = "{ $and: [ { a: { $eq: 3 } }, { x: { $eq: 100 } } ] }";
    ASSERT_EQ(expectedChildren, baseCollCQ->getPrimaryMatchExpression()->toString());

    const auto* bCollCQ = joinGraph.accessPathAt((NodeId)1);
    ASSERT_EQ(bCollCQ->nss().coll(), "B");
    expectedChildren = "{ b: { $eq: 3 } }";
    ASSERT_EQ(expectedChildren, bCollCQ->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, PropagateSTPsThruJoinChain) {
    // For joins A.a = B.a, A.b = B.b and C.a = B.a and STP B.a = 3 and B.b = 4, we
    // can infer A.a = 3, A.b = 4 and C.a = 3.
    const auto query = R"([
    {
        $lookup: {
            from: "B",
            as: "joined",
            let: { a_val: "$a", b_val: "$b" },
            pipeline: [
                {
                    $match: {
                        $expr: {
                            $and: [
                                { $eq: ["$a", "$$a_val"] },
                                { $eq: ["$b", "$$b_val"] },
                                { $eq: ["$a", 3] },
                                { $eq: ["$b", 4] }
                            ]
                        }
                    }
                }
            ]
        }
    },
    { $unwind: "$joined" },
    {
        $lookup: {
            from: "C",
            localField: "joined.a",
            foreignField: "a",
            as: "final"
        }
    },
    { $unwind: "$final" }
    ])";

    auto pipeline = makePipeline(query, {"B", "C"});
    markFieldsAsScalar(*pipeline, {"a"sv, "b"sv}, {{"B", {"a"sv, "b"sv}}, {"C", {"a"sv}}});
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 3);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 3);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 4);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 3);
    // a triangle, which for 3 nodes is also a clique.
    ASSERT_TRUE(getJoinOptMetrics().isClique);
    ASSERT_TRUE(getJoinOptMetrics().isCycle);
    ASSERT_FALSE(getJoinOptMetrics().isChain);
    ASSERT_FALSE(getJoinOptMetrics().isStar);
    auto& joinModel = swJoinModel.getValue();
    auto& joinGraph = joinModel.getGraph();
    ASSERT_EQ(joinGraph.numNodes(), 3);

    const auto* baseCollCQ = joinGraph.accessPathAt((NodeId)0);
    ASSERT_EQ(baseCollCQ->nss().coll(), "pipeline_test");
    auto expectedChildren = "{ $and: [ { a: { $eq: 3 } }, { b: { $eq: 4 } } ] }";

    ASSERT_EQ(expectedChildren, baseCollCQ->getPrimaryMatchExpression()->toString());

    const auto* bCollCQ = joinGraph.accessPathAt((NodeId)1);
    ASSERT_EQ(bCollCQ->nss().coll(), "B");
    expectedChildren =
        "{ $and: [ { $expr: { $and: [ { $eq: [ \"$a\", { $const: 3 } ] }, { $eq: [ \"$b\", { "
        "$const: 4 } ] } ] } }, { a: { $_internalExprEq: 3 } }, { b: { $_internalExprEq: 4 } } ] }";
    ASSERT_EQ(expectedChildren, bCollCQ->getPrimaryMatchExpression()->toString());

    const auto* cCollCQ = joinGraph.accessPathAt((NodeId)2);
    ASSERT_EQ(cCollCQ->nss().coll(), "C");
    expectedChildren = "{ a: { $eq: 3 } }";
    ASSERT_EQ(expectedChildren, cCollCQ->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, JoinChainWithPartialSTPPropagation) {
    /**
     * For joins B.b = A.a, B.x = A.x and STPs A.y = 5, B.x = 100 and B.p = 10 and B.m = 500, we
     * propagate A.x = 100.
     *
     * For joins C.c = joinedB.b, C.x = joinedB.x, C.n = B.m and STP C.q = 42, we propagate C.x
     * 100 and C.n = 500.
     *
     * For join D.d = joinedC.c and join D.o = joinedC.n and STP D.r ∈ {7,8}, we propagate D.d =
     * 500.
     */
    const auto query = R"([
        { $match: { y: 5 } },
        {
            $lookup: {
                from: "B",
                let: { a_val: "$a", x_val: "$x" },
                pipeline: [
                    { $match: {
                        $expr: {
                            $and: [
                                { $eq: ["$b", "$$a_val"] },
                                { $eq: ["$x", "$$x_val"] },
                                { $eq: ["$x", 100] },
                                { $eq: ["$p", 10] },
                                { $eq: ["$m", 500]}
                            ]
                        }
                    }}
                ],
                as: "joinedB"
            }
        },
        { $unwind: "$joinedB" },
        {
            $lookup: {
                from: "C",
                let: { b_val: "$joinedB.b", x_val: "$joinedB.x", m_val: "$joinedB.m" },
                pipeline: [
                    { $match: {
                        $expr: {
                            $and: [
                                { $eq: ["$c", "$$b_val"] },
                                { $eq: ["$x", "$$x_val"] },
                                { $eq: ["$n", "$$m_val"] },
                                { $eq: ["$q", 42] }
                            ]
                        }
                    }}
                ],
                as: "joinedC"
            }
        },
        { $unwind: "$joinedC" },
        {
            $lookup: {
                from: "D",
                let: { c_val: "$joinedC.c", n_val: "$joinedC.n" },
                pipeline: [
                    { $match: {
                        $expr: {
                            $and: [
                                { $eq: ["$d", "$$c_val"] },
                                { $eq: ["$o", "$$n_val"] },
                                { $or: [
                                    { $eq: ["$r", 7] },
                                    { $eq: ["$r", 8] }
                                ] }
                            ]
                        }
                    }}
                ],
                as: "joinedD"
            }
        },
        { $unwind: "$joinedD" }
    ])";

    auto pipeline = makePipeline(query, {"B", "C", "D"});
    markFieldsAsScalar(
        *pipeline,
        {"a"sv, "x"sv},
        {{"B", {"b"sv, "x"sv, "m"sv}}, {"C", {"c"sv, "x"sv, "n"sv}}, {"D", {"d"sv, "o"sv}}});
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 4);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 4);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 3);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 7);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 3);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 12);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 4);
    // every pair of nodes is joined, i.e. a clique.
    ASSERT_TRUE(getJoinOptMetrics().isClique);
    ASSERT_TRUE(getJoinOptMetrics().isCycle);
    ASSERT_FALSE(getJoinOptMetrics().isChain);
    ASSERT_FALSE(getJoinOptMetrics().isStar);
    auto& joinModel = swJoinModel.getValue();
    auto& joinGraph = joinModel.getGraph();
    ASSERT_EQ(joinGraph.numNodes(), 4);

    auto* baseCollCQ = joinGraph.accessPathAt((NodeId)0);
    ASSERT_EQ(baseCollCQ->nss().coll(), "pipeline_test");
    auto expectedChildren = "{ $and: [ { x: { $eq: 100 } }, { y: { $eq: 5 } } ] }";
    ASSERT_EQ(expectedChildren, baseCollCQ->getPrimaryMatchExpression()->toString());

    auto* bCollCQ = joinGraph.accessPathAt((NodeId)1);
    ASSERT_EQ(bCollCQ->nss().coll(), "B");
    expectedChildren =
        "{ $and: [ { $expr: { $and: [ { $eq: [ \"$x\", { $const: 100 } ] }, { $eq: [ \"$p\", { "
        "$const: 10 } ] }, { $eq: [ \"$m\", { $const: 500 } ] } ] } }, { m: { $_internalExprEq: "
        "500 } }, { p: { $_internalExprEq: 10 } }, { x: { $_internalExprEq: 100 } } ] }";
    ASSERT_EQ(expectedChildren, bCollCQ->getPrimaryMatchExpression()->toString());

    auto* cCollCQ = joinGraph.accessPathAt((NodeId)2);
    ASSERT_EQ(cCollCQ->nss().coll(), "C");
    std::vector<std::string> expectedChildrenVec = {
        "{ $expr: { $eq: [ \"$q\", { $const: 42 } ] } }",
        "{ n: { $eq: 500 } }",
        "{ q: { $_internalExprEq: 42 } }",
        "{ x: { $eq: 100 } }"};
    ASSERT_EQ(expectedChildrenVec, sortedAndChildStrings(cCollCQ->getPrimaryMatchExpression()));

    auto* dCollCQ = joinGraph.accessPathAt((NodeId)3);
    ASSERT_EQ(dCollCQ->nss().coll(), "D");
    expectedChildren =
        "{ $and: [ { $or: [ { r: { $_internalExprEq: 7 } }, { r: { $_internalExprEq: 8 } } ] }, { "
        "o: { $eq: 500 } }, { $expr: { $or: [ { $eq: [ \"$r\", { $const: 7 } ] }, { $eq: [ \"$r\", "
        "{ $const: 8 } ] } ] } } ] }";
    ASSERT_EQ(expectedChildren, dCollCQ->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, DoNotPropagateOrNorNinSingleTablePredicates) {
    // For the join A.joinKey1 = B.joinKey1 and STP B.joinKey1 ∈ {10,20} - we do not
    // propagate the STP to A because the STP is an $or.
    // For the join B.joinKey2 = C.joinKey2 and STP C.joinKey2 ∉ {400, 500, 600}
    // we do not propagate the STP to B because the STP is a $nor.
    const auto query = R"([
    {
        $match: {
        $nor: [
            { joinKey1: 10 },
            { joinKey1: 20 }
        ]
        }
    },
    {
        $lookup: {
        from: "B",
        localField: "joinKey1",
        foreignField: "joinKey1",
        as: "B",
        pipeline: [
            {
            $match: {
                $expr: {
                $and: [
                    { $eq: ["$a", true] },
                    {
                    $or: [
                        { $eq: ["$joinKey2", 1] },
                        { $eq: ["$joinKey2", -1] }
                    ]
                    }
                ]
                }
            }
            }
        ]
        }
    },
    { $unwind: "$B" },
    {
        $lookup: {
        from: "C",
        localField: "B.joinKey2",
        foreignField: "joinKey2",
        as: "C",
        pipeline: [
            {
            $match: {
                joinKey2: { $nin: [400, 500, 600] }
            }
            }
        ]
        }
    },
    { $unwind: "$C" }
    ])";

    auto pipeline = makePipeline(query, {"B", "C"});

    markFieldsAsScalar(*pipeline,
                       {"joinKey1"sv, "joinKey2"sv},
                       {{"B", {"joinKey1"sv, "joinKey2"sv}}, {"C", {"joinKey2"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 3);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 3);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    // a 3-node path, which is both a chain and a star.
    ASSERT_FALSE(getJoinOptMetrics().isClique);
    ASSERT_FALSE(getJoinOptMetrics().isCycle);
    ASSERT_TRUE(getJoinOptMetrics().isChain);
    ASSERT_TRUE(getJoinOptMetrics().isStar);
    auto& joinModel = swJoinModel.getValue();
    auto& joinGraph = joinModel.getGraph();
    ASSERT_EQ(joinGraph.numNodes(), 3);

    auto* baseCollCQ = joinGraph.accessPathAt((NodeId)0);
    ASSERT_EQ(baseCollCQ->nss().coll(), "pipeline_test");
    auto expectedChildren = "{ $nor: [ { joinKey1: { $eq: 10 } }, { joinKey1: { $eq: 20 } } ] }";
    ASSERT_EQ(expectedChildren, baseCollCQ->getPrimaryMatchExpression()->toString());

    auto* bCollCQ = joinGraph.accessPathAt((NodeId)1);
    ASSERT_EQ(bCollCQ->nss().coll(), "B");
    expectedChildren =
        "{ $and: [ { $or: [ { joinKey2: { $_internalExprEq: 1 } }, { joinKey2: { $_internalExprEq: "
        "-1 } } ] }, { $expr: { $and: [ { $eq: [ \"$a\", { $const: true } ] }, { $or: [ { $eq: [ "
        "\"$joinKey2\", { $const: 1 } ] }, { $eq: [ \"$joinKey2\", { $const: -1 } ] } ] } ] } }, { "
        "a: { $_internalExprEq: true } } ] }";
    ASSERT_EQ(expectedChildren, bCollCQ->getPrimaryMatchExpression()->toString());

    auto* cCollCQ = joinGraph.accessPathAt((NodeId)2);
    ASSERT_EQ(cCollCQ->nss().coll(), "C");
    expectedChildren = "{ joinKey2: { $not: { $in: [ 400, 500, 600 ] } } }";
    ASSERT_EQ(expectedChildren, cCollCQ->getPrimaryMatchExpression()->toString());
}


TEST_F(PipelineAnalyzerTest, PropagateInSingleTablePredicate) {
    // At the moment the only disjunctive predicate we support propagating is $in.
    // Consider join A.a = B.b and STP {$or: [{B.b: 100}, {B.b: 200}]}. The STP
    // gets optimized/rewritten to { b: { $in: [ 100, 200 ] } }, making it therefore eligible
    // for propagation to A.
    const auto query = R"([
    {
        $lookup: {
        from: "B",
        localField: "a",
        foreignField: "b",
        as: "joinedB",
        pipeline: [
            {
            $match: {
                $and: [
                {
                    $or: [
                    { b: 100 },
                    { b: 200 }
                    ]
                }
                ]
            }
            }
        ]
        }
    },
    { $unwind: "$joinedB" }
    ])";
    auto pipeline = makePipeline(query, {"B"});
    markFieldsAsScalar(*pipeline, {"a"sv, "c"sv}, {{"B", {"b"sv}}});
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 1);
    auto& joinModel = swJoinModel.getValue();
    auto& joinGraph = joinModel.getGraph();

    const auto* baseCollCQ = joinGraph.accessPathAt((NodeId)0);
    ASSERT_EQ(baseCollCQ->nss().coll(), "pipeline_test");
    auto expectedChildren = "{ a: { $in: [ 100, 200 ] } }";
    ASSERT_EQ(expectedChildren, baseCollCQ->getPrimaryMatchExpression()->toString());

    const auto* bCollCQ = joinGraph.accessPathAt((NodeId)1);
    ASSERT_EQ(bCollCQ->nss().coll(), "B");
    expectedChildren = "{ b: { $in: [ 100, 200 ] } }";
    ASSERT_EQ(expectedChildren, bCollCQ->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, PreserveEqExprSemantics) {

    // This query has STPs with a mix of $eq and $expr semantics.
    // For join A.a = B.b and B.b = 5 ($eq semantics) and A.c = C.c and C.c = 10 ($expr semantics),
    // we propagate A.a = 5 and A.c = 10, both with $eq semantics. C keeps its $expr predicate.
    const auto query = R"([
    {
        $lookup: {
        from: "B",
        localField: "a",
        foreignField: "b",   
        pipeline: [
            { $match: { b: 5 } }
        ],
        as: "Bdocs"
        }
    },
    { $unwind: "$Bdocs" },
    {
        $lookup: {
        from: "C",
        let: { c_val: "$c" },
        pipeline: [
            {
            $match: {
                $expr: {
                $and: [
                    { $eq: ["$c", "$$c_val"] },
                    { $eq: ["$c", 10] }
                ]
                }
            }
            }
        ],
        as: "Cdocs"
        }
    },
    { $unwind: "$Cdocs" }
    ])";
    auto pipeline = makePipeline(query, {"B", "C"});
    markFieldsAsScalar(*pipeline, {"a"sv, "c"sv}, {{"B", {"b"sv}}, {"C", {"c"sv}}});
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 3);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 3);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 2);
    // a 3-node path, which is both a chain and a star.
    ASSERT_FALSE(getJoinOptMetrics().isClique);
    ASSERT_FALSE(getJoinOptMetrics().isCycle);
    ASSERT_TRUE(getJoinOptMetrics().isChain);
    ASSERT_TRUE(getJoinOptMetrics().isStar);
    auto& joinModel = swJoinModel.getValue();
    auto& joinGraph = joinModel.getGraph();

    const auto* baseCollCQ = joinGraph.accessPathAt((NodeId)0);
    ASSERT_EQ(baseCollCQ->nss().coll(), "pipeline_test");
    auto expectedChildren = "{ $and: [ { a: { $eq: 5 } }, { c: { $eq: 10 } } ] }";
    ASSERT_EQ(expectedChildren, baseCollCQ->getPrimaryMatchExpression()->toString());

    const auto* bCollCQ = joinGraph.accessPathAt((NodeId)1);
    ASSERT_EQ(bCollCQ->nss().coll(), "B");
    expectedChildren = "{ b: { $eq: 5 } }";
    ASSERT_EQ(expectedChildren, bCollCQ->getPrimaryMatchExpression()->toString());

    const auto* cCollCQ = joinGraph.accessPathAt((NodeId)2);
    ASSERT_EQ(cCollCQ->nss().coll(), "C");
    expectedChildren =
        "{ $and: [ { $expr: { $eq: [ \"$c\", { $const: 10 } ] } }, { c: { $_internalExprEq: 10 } } "
        "] }";
    ASSERT_EQ(expectedChildren, cCollCQ->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, PropagateExprEqNullAsRegularEquality) {
    const auto* basePredicate = R"([
            {$match: {$expr: {$eq: ["$a", null]}}},
            {$lookup: {from: "B", localField: "a", foreignField: "b", as: "Bdocs"}},
            {$unwind: "$Bdocs"}
        ])";
    const auto* foreignPredicate = R"([
            {$lookup: {from: "B", localField: "a", foreignField: "b", as: "Bdocs", pipeline: [
                {$match: {$expr: {$eq: ["$b", null]}}}
            ]}},
            {$unwind: "$Bdocs"}
        ])";
    for (const auto* query : {basePredicate, foreignPredicate}) {
        auto pipeline = makePipeline(query, {"B"});
        markFieldsAsScalar(*pipeline, {"a"sv}, {{"B", {"b"sv}}});

        auto swJoinModel = AggJoinModel::constructJoinModel(
            *pipeline, defaultBuildParams, getFreshJoinOptMetrics());
        ASSERT_OK(swJoinModel) << query;
        ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 1) << query;

        const auto& joinGraph = swJoinModel.getValue().getGraph();
        const bool onBase = query == basePredicate;
        ASSERT_EQ(onBase ? "{ b: { $eq: null } }" : "{ a: { $eq: null } }",
                  joinGraph.accessPathAt(onBase ? NodeId{1} : NodeId{0})
                      ->getPrimaryMatchExpression()
                      ->toString())
            << query;
    }
}

TEST_F(PipelineAnalyzerTest, PropagateMixedEqAndExprEqOnSameField) {
    // A.a has both a regular $eq and an $expr equality. Both are inferred onto B.b as $eq.
    const auto query = R"([
            {$match: {a: 1, $expr: {$eq: ["$a", 1]}}},
            {$lookup: {from: "B", localField: "a", foreignField: "b", as: "Bdocs"}},
            {$unwind: "$Bdocs"}
        ])";
    auto pipeline = makePipeline(query, {"B"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"B", {"b"sv}}});

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 1);

    const auto& joinGraph = swJoinModel.getValue().getGraph();
    ASSERT_EQ("{ b: { $eq: 1 } }",
              joinGraph.accessPathAt(NodeId{1})->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, PreserveEqExprSemanticsInAJoinCycle) {

    // This query is a four-node cyclic join graph with five join predicates that contain a mix of
    // $eq and $expr semantics.

    // 1. A.x = B.x where A.x = 1  (propagate B.x = 1 to B)
    // 2. A.z = C.z, A.x = C.x (propagate A.z = 5 and C.x = 1)
    // 3. B.y = C.y where C.y = 10 (propagate B.y = 10).
    // 4. D.w = C.w where D.w = 2 (propagate C.w = 2) and D.p = A.x (propagate D.p = 1)
    // $expr predicates are propagated with $eq semantics and stay on their own node.
    const auto query = R"([
        { $match: { x: 1 } },
        { $lookup: { from: "B", localField: "x", foreignField: "x", as: "bDocs" } },
        { $unwind: "$bDocs" },
        {
        $lookup: {
            from: "C",
            let: { b_y: "$bDocs.y", a_z: "$z", a_x: "$x" },
            pipeline: [
            { $match: { $expr: {
                $and: [
                    { $eq: ["$y", "$$b_y"] },
                    { $eq: ["$z", "$$a_z"] },
                    { $eq: ["$x", "$$a_x"] }, 
                    { $eq: ["$y", 10] },
                    { $eq: ["$z", 5] }
                ]
            } } }
            ],
            as: "cDocs"
        }
        },
        { $unwind: "$cDocs" },
        {
        $lookup: {
            from: "D",
            let: { c_w: "$cDocs.w", a_x: "$x" },
            pipeline: [
            { $match: { $expr: {
                $and: [
                    { $eq: ["$w", "$$c_w"] },
                    { $eq: ["$p", "$$a_x"] },
                    { $eq: ["$w", 2] }
                ]
            } } }
            ],
            as: "dDocs"
        }
        },
        { $unwind: "$dDocs" }
        ])";
    auto pipeline = makePipeline(query, {"B", "C", "D"});
    markFieldsAsScalar(
        *pipeline,
        {"x"sv, "z"sv},
        {{"B", {"x"sv, "y"sv}}, {"C", {"y"sv, "z"sv, "x"sv, "w"sv}}, {"D", {"w"sv, "p"sv}}});
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 4);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 4);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 5);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 5);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 9);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 6);
    // every pair of nodes is joined, i.e. a clique.
    ASSERT_TRUE(getJoinOptMetrics().isClique);
    ASSERT_TRUE(getJoinOptMetrics().isCycle);
    ASSERT_FALSE(getJoinOptMetrics().isChain);
    ASSERT_FALSE(getJoinOptMetrics().isStar);
    auto& joinModel = swJoinModel.getValue();
    auto& joinGraph = joinModel.getGraph();

    const auto* baseCollCQ = joinGraph.accessPathAt((NodeId)0);
    ASSERT_EQ(baseCollCQ->nss().coll(), "pipeline_test");
    auto expectedChildren = "{ $and: [ { x: { $eq: 1 } }, { z: { $eq: 5 } } ] }";
    ASSERT_EQ(expectedChildren, baseCollCQ->getPrimaryMatchExpression()->toString());

    const auto* bCollCQ = joinGraph.accessPathAt((NodeId)1);
    ASSERT_EQ(bCollCQ->nss().coll(), "B");
    expectedChildren = "{ $and: [ { x: { $eq: 1 } }, { y: { $eq: 10 } } ] }";
    ASSERT_EQ(expectedChildren, bCollCQ->getPrimaryMatchExpression()->toString());

    const auto* cCollCQ = joinGraph.accessPathAt((NodeId)2);
    ASSERT_EQ(cCollCQ->nss().coll(), "C");
    expectedChildren =
        "{ $and: [ { w: { $eq: 2 } }, { x: { $eq: 1 } }, { $expr: { $and: [ { $eq: [ \"$y\", { "
        "$const: 10 } ] }, { $eq: [ \"$z\", { $const: 5 } ] } ] } }, { y: { $_internalExprEq: 10 } "
        "}, { z: { $_internalExprEq: 5 } } ] }";
    ASSERT_EQ(expectedChildren, cCollCQ->getPrimaryMatchExpression()->toString());

    const auto* dCollCQ = joinGraph.accessPathAt((NodeId)3);
    ASSERT_EQ(dCollCQ->nss().coll(), "D");
    expectedChildren =
        "{ $and: [ { p: { $eq: 1 } }, { $expr: { $eq: [ \"$w\", { $const: 2 } ] } }, { w: { "
        "$_internalExprEq: 2 } } ] }";
    ASSERT_EQ(expectedChildren, dCollCQ->getPrimaryMatchExpression()->toString());
}


TEST_F(PipelineAnalyzerTest,
       PipelineEligibleForJoinReorderingNoLocalForeignFieldsSimpleSingleTablePredicate) {
    const auto query = R"([
            {$lookup: {from: "B", as: "fromB", pipeline: [{$match: {a: 1}}]}},
            {$unwind: "$fromB"}
        ])";

    auto pipeline = makePipeline(query, {"A", "B"});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    // TODO SERVER-116034: Support cross-products.
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kGraphDisconnected));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
}

TEST_F(PipelineAnalyzerTest, PipelinePrefixEligibleForJoinReorderingNoLocalForeignFields) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"},
            {$lookup: {from: "B", as: "fromB", pipeline: [{$match: {a: 1}}]}},
            {$unwind: "$fromB"}
        ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    // This pipeline's prefix is eligible for reordering.
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    // TODO SERVER-116034: Support cross-products.
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kGraphDisconnected));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 3);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 3);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
}

TEST_F(PipelineAnalyzerTest, PipelineEligibleForJoinReorderingSingleLookupUnwind) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});
    // This pipeline is eligible for reordering.
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);

    auto& joinModel = swJoinModel.getValue();
    goldenCtx.outStream() << joinModel.toString(true) << std::endl;
}

TEST_F(PipelineAnalyzerTest, LetLocalFieldPrefixedByAsField) {
    // A $expr/let join predicate whose local field ('X.y') is prefixed by the $lookup "as" field
    // ('X'). The local reference is evaluated against the input document before the foreign result
    // overwrites 'X', so 'X.y' must resolve to the base collection -- not to the just-added foreign
    // node. Resolving it to the foreign node would attribute both sides of the predicate to the
    // same node and produce an illegal self-edge.
    const auto query = R"([
            {$lookup: {from: "A", as: "X", let: {l: "$X.y"},
                       pipeline: [{$match: {$expr: {$eq: ["$z", "$$l"]}}}] }
            },
            {$unwind: "$X"}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"X.y"sv}, {{"A", {"z"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);

    const auto& joinModel = swJoinModel.getValue();
    const auto& joinGraph = joinModel.getGraph();
    ASSERT_EQ(joinGraph.numNodes(), 2);
    ASSERT_EQ(joinGraph.numEdges(), 1);

    // The single edge must connect two distinct nodes (the base and the foreign collection),
    // i.e. it must not be a self-edge.
    const auto& edge = joinGraph.getEdge((EdgeId)0);
    ASSERT_NE(edge.left, edge.right);
    ASSERT_EQ(1, edge.predicates.size());
    ASSERT_EQ(JoinPredicate::ExprEq, edge.predicates[0].op);

    // The local side 'X.y' must be attributed to the base collection (node 0), not the foreign
    // node created from the $lookup.
    const auto& resolvedPaths = joinModel.getResolvedPaths();
    bool foundLocalOnBase = false;
    for (const auto& rp : resolvedPaths) {
        if (rp.underlyingFieldPath.fullPath() == "X.y") {
            ASSERT_EQ((NodeId)0, rp.nodeId);
            foundLocalOnBase = true;
        }
    }
    ASSERT_TRUE(foundLocalOnBase);
}

TEST_F(PipelineAnalyzerTest, EmptyPipelineIneligibleForJoinReordering) {
    auto pipeline = makePipeline("[]", {});

    ASSERT_FALSE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
}

TEST_F(PipelineAnalyzerTest, PipelineIneligibleForJoinReordering) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}}
        ])";

    auto pipeline = makePipeline(query, {"A"});

    // We bail after failing to build a join model.
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kLookupNotUnwound));
}

TEST_F(PipelineAnalyzerTest, PipelineIneligibleForJoinReorderingNonAbsorbableUnwind) {
    const auto query = R"([
            {$lookup: {from: "B", localField: "a", foreignField: "b", as: "fromB"}},
            {$unwind: "$hello"}
        ])";

    auto pipeline = makePipeline(query, {"B"});

    // We bail after failing to build a join model.
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kLookupNotUnwound));
}

TEST_F(PipelineAnalyzerTest, TwoLookupUnwinds) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"},
            {$lookup: {from: "B", localField: "a", foreignField: "b", as: "fromB"}},
            {$unwind: "$fromB"}
        ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}, {"B", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    auto& joinModel = swJoinModel.getValue();
    goldenCtx.outStream() << joinModel.toString(true) << std::endl;
}

TEST_F(PipelineAnalyzerTest, MatchOnMainCollection) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);
    const auto query = R"([
            {$match: {c: 1}},
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"},
            {$lookup: {from: "B", localField: "a", foreignField: "b", as: "fromB"}},
            {$unwind: "$fromB"}
        ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}, {"B", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 3);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 3);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 3);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    // a triangle, which for 3 nodes is also a clique.
    ASSERT_TRUE(getJoinOptMetrics().isClique);
    ASSERT_TRUE(getJoinOptMetrics().isCycle);
    ASSERT_FALSE(getJoinOptMetrics().isChain);
    ASSERT_FALSE(getJoinOptMetrics().isStar);
    auto& joinModel = swJoinModel.getValue();
    goldenCtx.outStream() << joinModel.toString(true) << std::endl;
}

TEST_F(PipelineAnalyzerTest, MatchInSubPipeline) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA",
                       pipeline: [{$match: {d: 11}}] }
            },
            {$unwind: "$fromA"},
            {$lookup: {from: "B", localField: "a", foreignField: "b", as: "fromB"}},
            {$unwind: "$fromB"}
        ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}, {"B", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 3);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 3);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 3);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    // a triangle, which for 3 nodes is also a clique.
    ASSERT_TRUE(getJoinOptMetrics().isClique);
    ASSERT_TRUE(getJoinOptMetrics().isCycle);
    ASSERT_FALSE(getJoinOptMetrics().isChain);
    ASSERT_FALSE(getJoinOptMetrics().isStar);

    const auto& joinModel = swJoinModel.getValue();
    const auto& joinGraph = joinModel.getGraph();
    ASSERT_EQ(joinGraph.numNodes(), 3);
    const auto* cq = joinGraph.accessPathAt((NodeId)1);
    ASSERT_EQ(cq->nss().coll(), "A");
    ASSERT_EQ("{ d: { $eq: 11 } }", cq->getPrimaryMatchExpression()->toString());
    goldenCtx.outStream() << joinModel.toString(true) << std::endl;
}

TEST_F(PipelineAnalyzerTest, AbsorbedFilterNonPipelineLookup) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"},
            {$match: {"fromA.d": 11}}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 2);
    const auto* baseCq = joinModel.getGraph().accessPathAt((NodeId)0);
    ASSERT_EQ("{}", baseCq->getPrimaryMatchExpression()->toString());
    const auto* cq = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cq->nss().coll(), "A");
    ASSERT_EQ("{ d: { $eq: 11 } }", cq->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, AbsorbedFilterEmptyPipeline) {
    // pipeline:[] with a trailing $match that gets absorbed. The introspection pipeline is empty,
    // so the foreign CQ filter comes entirely from the absorbed match.
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA",
                       pipeline: [] }
            },
            {$unwind: "$fromA"},
            {$match: {"fromA.d": 11}}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 2);
    const auto* baseCq = joinModel.getGraph().accessPathAt((NodeId)0);
    ASSERT_EQ("{}", baseCq->getPrimaryMatchExpression()->toString());
    const auto* cq = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cq->nss().coll(), "A");
    ASSERT_EQ("{ d: { $eq: 11 } }", cq->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, EmptyPipelineNoFilterEligible) {
    // pipeline: [] without a trailing $match remains eligible — guards against the ineligibility
    // check on absorbed filter over-firing for the no-filter case.
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA",
                       pipeline: [] }
            },
            {$unwind: "$fromA"}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
}

TEST_F(PipelineAnalyzerTest, EmptyPipelineNoJoinPredicateRejected) {
    // $lookup with pipeline:[] and NO localField/foreignField has no source of a join
    // predicate. isLookupEligible() lets this shape through since it is dealing with the general
    // shape. But constructJoinModel would add the foreign node WITHOUT any connecting edge: no
    // localField/foreignField pair, no $expr in the empty sub-pipeline, no downstream
    // cross-collection $match. The resulting graph would be disconnected, which constructJoinModel
    // rejects with InternalErrorNotSupported because cross-products are not currently supported by
    // the join optimizer.
    const auto query = R"([
            {$lookup: {from: "A", as: "fromA", pipeline: [] } },
            {$unwind: "$fromA"}
        ])";

    auto pipeline = makePipeline(query, {"A"});

    // The pipeline passes the surface-level eligibility check (some $lookup is eligible).
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    // But constructJoinModel rejects the would-be-disconnected graph.
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_EQ(swJoinModel.getStatus(), ErrorCodes::InternalErrorNotSupported);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kGraphDisconnected));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
}

TEST_F(PipelineAnalyzerTest, NumericLocalFieldIneligibleJoinPredicate) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a.0", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a.0"sv}, {{"A", {"b"sv}}});
    // Structurally eligible ($lookup + $unwind pair exists) ...
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    // ... but the numeric path component in localField makes the join predicate ineligible.
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kPredicateFieldNumericComponent));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 1);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 1);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
}

TEST_F(PipelineAnalyzerTest, NumericForeignFieldIneligibleJoinPredicate) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b.0", as: "fromA"}},
            {$unwind: "$fromA"}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b.0"sv}}});
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kPredicateFieldNumericComponent));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 1);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 1);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
}

TEST_F(PipelineAnalyzerTest, NumericMidPathComponentIneligibleJoinPredicate) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a.0.b", foreignField: "c", as: "fromA"}},
            {$unwind: "$fromA"}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a.0.b"sv}, {{"A", {"c"sv}}});
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kPredicateFieldNumericComponent));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 1);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 1);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
}

TEST_F(PipelineAnalyzerTest, SubPipelineMatchPlusAbsorbedFilter) {
    // pipeline:[$match] with a trailing $match that gets absorbed. The foreign CQ's filter is the
    // conjunction of the sub-pipeline match and the absorbed match.
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA",
                       pipeline: [{$match: {d: 11}}] }
            },
            {$unwind: "$fromA"},
            {$match: {"fromA.e": 5}}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 2);
    const auto* baseCq = joinModel.getGraph().accessPathAt((NodeId)0);
    ASSERT_EQ("{}", baseCq->getPrimaryMatchExpression()->toString());
    const auto* cq = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cq->nss().coll(), "A");
    ASSERT_EQ("{ $and: [ { d: { $eq: 11 } }, { e: { $eq: 5 } } ] }",
              cq->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, SubPipelineMultiPredicateMatchOrderingNoAbsorbedFilter) {
    // Pipeline-form $lookup with multiple STPs inside the sub-pipeline $match and NO trailing
    // absorbed $match. The STPs are authored in the order "z" then "a"; the final foreign CQ
    // must contain both predicates correctly in the normalized CQ order, i.e. lexicographically
    // ordered field names.
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA",
                       pipeline: [{$match: {z: 99, a: 1}}] }
            },
            {$unwind: "$fromA"}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 2);
    const auto* baseCq = joinModel.getGraph().accessPathAt((NodeId)0);
    ASSERT_EQ("{}", baseCq->getPrimaryMatchExpression()->toString());
    const auto* cq = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cq->nss().coll(), "A");
    // Final CQ children are sorted by MatchExpression type first; for same-type predicates
    // (here both $eq) the field path is the secondary tiebreak, so "a" comes before "z"
    // regardless of the BSON authoring order ("z" first, "a" second) in the sub-pipeline.
    ASSERT_EQ("{ $and: [ { a: { $eq: 1 } }, { z: { $eq: 99 } } ] }",
              cq->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, SubPipelineMatchPlusAbsorbedFilterPreservesPipelineOrder) {
    // Verifies the order of children in the conjunction STP from combining the sub-pipeline
    // $match and the absorbed filter $match. Children are sorted by MatchExpression type,
    // with field path as a secondary tiebreak within the same type — both predicates here
    // are $eq, so the path-based secondary sort puts "a" before "z".
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA",
                       pipeline: [{$match: {z: 99}}] }
            },
            {$unwind: "$fromA"},
            {$match: {"fromA.a": 1}}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 2);
    const auto* baseCq = joinModel.getGraph().accessPathAt((NodeId)0);
    ASSERT_EQ("{}", baseCq->getPrimaryMatchExpression()->toString());
    const auto* cq = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cq->nss().coll(), "A");
    // The CQ-construction sort places "a" (absorbed, later in pipeline) before "z"
    // (sub-pipeline, earlier in pipeline). The AndMatchExpression handed to CQ construction
    // was built in pipeline order (z then a); the type-then-path sort applied during CQ
    // normalization rearranges them, so the observed ordering is a property of the CQ layer,
    // not the AND-assembly in extractPredicatesFromLookup.
    ASSERT_EQ("{ $and: [ { a: { $eq: 1 } }, { z: { $eq: 99 } } ] }",
              cq->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, SubPipelineCorrelatedMatchPlusAbsorbedFilter) {
    // pipeline:[$expr-correlated $match] with a trailing $match that gets absorbed. The
    // correlated predicate becomes a join edge; the absorbed match becomes a single-table filter
    // on the foreign CQ.
    const auto query = R"([
            {$lookup: {from: "A",
                       let: {a: "$a"},
                       pipeline: [{$match: {$expr: {$eq: ["$b", "$$a"]}}}],
                       as: "fromA" }
            },
            {$unwind: "$fromA"},
            {$match: {"fromA.e": 5}}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 2);
    const auto* baseCq = joinModel.getGraph().accessPathAt((NodeId)0);
    ASSERT_EQ("{}", baseCq->getPrimaryMatchExpression()->toString());
    const auto* cq = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cq->nss().coll(), "A");
    ASSERT_EQ("{ e: { $eq: 5 } }", cq->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, SubPipelineMatchPlusAbsorbedFilterMixedBaseAndAsField) {
    // pipeline:[$match] with a trailing $match that has predicates on BOTH the as-field and a
    // base-collection field. The pipeline optimizer splits the trailing match: base part is
    // pushed before the lookup as a prefix $match (handled in the base CQ), as-field part is
    // absorbed into the lookup. The foreign CQ ends up with the conjunction of the sub-pipeline
    // match and the absorbed as-field part.
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA",
                       pipeline: [{$match: {d: 11}}] }
            },
            {$unwind: "$fromA"},
            {$match: {"fromA.e": 5, "z": 7}}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 2);
    const auto* baseCq = joinModel.getGraph().accessPathAt((NodeId)0);
    ASSERT_EQ("{ z: { $eq: 7 } }", baseCq->getPrimaryMatchExpression()->toString());
    const auto* cq = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cq->nss().coll(), "A");
    ASSERT_EQ("{ $and: [ { d: { $eq: 11 } }, { e: { $eq: 5 } } ] }",
              cq->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, SubPipelineMixedCorrelatedAndUncorrelatedPlusAbsorbedFilter) {
    // Sub-pipeline $match has both a correlated $expr (becomes the join edge) AND a non-correlated
    // single-table predicate. The trailing $match is absorbed and combined with the single-table
    // part of the sub-pipeline split.
    const auto query = R"([
            {$lookup: {from: "A",
                       let: {a: "$a"},
                       pipeline: [{$match: {$and: [{$expr: {$eq: ["$b", "$$a"]}}, {d: 11}]}}],
                       as: "fromA" }
            },
            {$unwind: "$fromA"},
            {$match: {"fromA.e": 5}}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 2);
    const auto* baseCq = joinModel.getGraph().accessPathAt((NodeId)0);
    ASSERT_EQ("{}", baseCq->getPrimaryMatchExpression()->toString());
    const auto* cq = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cq->nss().coll(), "A");
    ASSERT_EQ("{ $and: [ { d: { $eq: 11 } }, { e: { $eq: 5 } } ] }",
              cq->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, SubPipelineMultiPredicateMatchPlusAbsorbedFilter) {
    // Sub-pipeline $match has multiple single-table predicates. The trailing $match is absorbed
    // and combined with the multi-predicate sub-pipeline result.
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA",
                       pipeline: [{$match: {d: 11, x: 7}}] }
            },
            {$unwind: "$fromA"},
            {$match: {"fromA.e": 5}}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 2);
    const auto* baseCq = joinModel.getGraph().accessPathAt((NodeId)0);
    ASSERT_EQ("{}", baseCq->getPrimaryMatchExpression()->toString());
    const auto* cq = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cq->nss().coll(), "A");
    // The CanonicalQuery construction flattens nested $and and sorts children by
    // MatchExpression type, with field path as a secondary tiebreak within the same type.
    // All three children here are $eq, so the path-based secondary sort applies (d, e, x).
    ASSERT_EQ("{ $and: [ { d: { $eq: 11 } }, { e: { $eq: 5 } }, { x: { $eq: 7 } } ] }",
              cq->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, SubPipelineNonEqStpPlusNonEqAbsorbedFilter) {
    // Sub-pipeline $match has a non-$eq predicate ($gt); trailing $match also has a non-$eq
    // predicate ($lt). Verifies that non-$eq comparison operators are preserved on both sides
    // when combined into the foreign CQ.
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA",
                       pipeline: [{$match: {d: {$gt: 10}}}] }
            },
            {$unwind: "$fromA"},
            {$match: {"fromA.e": {$lt: 100}}}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 2);
    const auto* baseCq = joinModel.getGraph().accessPathAt((NodeId)0);
    ASSERT_EQ("{}", baseCq->getPrimaryMatchExpression()->toString());
    const auto* cq = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cq->nss().coll(), "A");
    // CQ-level sortMatchExpressionTree orders children by MatchExpression type first, not by
    // field name: $lt sorts before $gt regardless of path. So the trailing-absorbed-$lt comes
    // first, the sub-pipeline-$gt second.
    ASSERT_EQ("{ $and: [ { e: { $lt: 100 } }, { d: { $gt: 10 } } ] }",
              cq->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, SubPipelineNestedOrPlusAbsorbedFilter) {
    // Sub-pipeline $match has a complex shape: a non-rooted $or nested under an implicit
    // top-level $and. (A rooted $or would trigger the SERVER-121502 fallback and disqualify
    // the lookup; nesting it inside an $and avoids that path.) Combined with a plain absorbed
    // $match, the foreign CQ should preserve the $or structure alongside the other predicates.
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA",
                       pipeline: [{$match: {d: 5, $or: [{x: 1}, {x: 2}]}}] }
            },
            {$unwind: "$fromA"},
            {$match: {"fromA.e": 7}}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 2);
    const auto* cq = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cq->nss().coll(), "A");
    // The MatchExpression optimizer collapses $or of equality predicates on the same field
    // into a single $in.
    ASSERT_EQ("{ $and: [ { d: { $eq: 5 } }, { e: { $eq: 7 } }, { x: { $in: [ 1, 2 ] } } ] }",
              cq->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, SubPipelineNonCorrelatedExprStpPlusAbsorbedFilter) {
    // Sub-pipeline $match contains a non-correlated $expr (references "$d" on the foreign
    // collection, not a $$letVar). This is a single-table predicate, not a join predicate,
    // because there's no correlation with the outer collection. The trailing plain $match is
    // absorbed and combined with the $expr STP in the foreign CQ.
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA",
                       pipeline: [{$match: {$expr: {$gt: ["$d", 10]}}}] }
            },
            {$unwind: "$fromA"},
            {$match: {"fromA.e": 5}}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 2);
    const auto* cq = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cq->nss().coll(), "A");
    ASSERT_EQ(
        "{ $and: [ { e: { $eq: 5 } }, "
        "{ $expr: { $gt: [ \"$d\", { $const: 10 } ] } }, "
        "{ d: { $_internalExprGt: 10 } } ] }",
        cq->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, TwoMatchesBothOnAsFieldPipelineForm) {
    // Two consecutive trailing $match stages on the as-field of a pipeline-form $lookup. The
    // pipeline optimizer merges the two trailing matches before absorption; the merged result is
    // combined with the sub-pipeline match in the foreign CQ.
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA",
                       pipeline: [{$match: {d: 11}}] }
            },
            {$unwind: "$fromA"},
            {$match: {"fromA.e": 5}},
            {$match: {"fromA.f": 7}}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 2);
    const auto* baseCq = joinModel.getGraph().accessPathAt((NodeId)0);
    ASSERT_EQ("{}", baseCq->getPrimaryMatchExpression()->toString());
    const auto* cq = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cq->nss().coll(), "A");
    ASSERT_EQ("{ $and: [ { d: { $eq: 11 } }, { e: { $eq: 5 } }, { f: { $eq: 7 } } ] }",
              cq->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, SubPipelineNonEquijoinExprPlusAbsorbedFilter) {
    // Sub-pipeline $match contains a non-equijoin correlated $expr predicate (e.g., $gt). This
    // is not supported by the splitter, which returns nullopt. extractPredicatesFromLookup
    // surfaces this as a QueryFeatureNotAllowed error. The classic engine handles such queries
    // via the non-optimized path.
    const auto query = R"([
            {$lookup: {from: "A",
                       let: {a: "$a"},
                       pipeline: [{$match: {$expr: {$gt: ["$b", "$$a"]}}}],
                       as: "fromA" }
            },
            {$unwind: "$fromA"},
            {$match: {"fromA.e": 5}}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kNonEquijoinCorrelatedPredicate));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 1);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 1);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    ASSERT_EQ(swJoinModel.getStatus().code(), ErrorCodes::QueryFeatureNotAllowed);
}

TEST_F(PipelineAnalyzerTest, TwoMatchesBothOnAsField) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"},
            {$match: {"fromA.c": 5}},
            {$match: {"fromA.d": 11}}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 2);
    const auto* cq = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cq->nss().coll(), "A");
    ASSERT_EQ("{ $and: [ { c: { $eq: 5 } }, { d: { $eq: 11 } } ] }",
              cq->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, TwoMatchesFirstOnAsFieldSecondOnBaseField) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"},
            {$match: {"fromA.d": 11}},
            {$match: {"e": 5}}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 2);
    const auto* baseCq = joinModel.getGraph().accessPathAt((NodeId)0);
    ASSERT_EQ("{ e: { $eq: 5 } }", baseCq->getPrimaryMatchExpression()->toString());
    const auto* cq = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cq->nss().coll(), "A");
    ASSERT_EQ("{ d: { $eq: 11 } }", cq->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, TwoMatchesFirstOnBaseFieldSecondOnAsField) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"},
            {$match: {"e": 5}},
            {$match: {"fromA.d": 11}}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 2);
    const auto* baseCq = joinModel.getGraph().accessPathAt((NodeId)0);
    ASSERT_EQ("{ e: { $eq: 5 } }", baseCq->getPrimaryMatchExpression()->toString());
    const auto* cq = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cq->nss().coll(), "A");
    ASSERT_EQ("{ d: { $eq: 11 } }", cq->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, TwoMatchesSameFieldBothOnAsField) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"},
            {$match: {"fromA.d": {$gt: 5}}},
            {$match: {"fromA.d": {$lt: 10}}}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 2);
    const auto* cq = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cq->nss().coll(), "A");
    ASSERT_EQ("{ $and: [ { d: { $lt: 10 } }, { d: { $gt: 5 } } ] }",
              cq->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, TwoMatchesEachOnDifferentCollection) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"},
            {$lookup: {from: "B", localField: "a", foreignField: "c", as: "fromB"}},
            {$unwind: "$fromB"},
            {$match: {"fromA.d": 11}},
            {$match: {"fromB.e": 7}}
        ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}, {"B", {"c"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 3);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 3);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 3);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    // a triangle, which for 3 nodes is also a clique.
    ASSERT_TRUE(getJoinOptMetrics().isClique);
    ASSERT_TRUE(getJoinOptMetrics().isCycle);
    ASSERT_FALSE(getJoinOptMetrics().isChain);
    ASSERT_FALSE(getJoinOptMetrics().isStar);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 3);
    const auto* baseCq = joinModel.getGraph().accessPathAt((NodeId)0);
    ASSERT_EQ("{}", baseCq->getPrimaryMatchExpression()->toString());
    const auto* cqA = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cqA->nss().coll(), "A");
    ASSERT_EQ("{ d: { $eq: 11 } }", cqA->getPrimaryMatchExpression()->toString());
    const auto* cqB = joinModel.getGraph().accessPathAt((NodeId)2);
    ASSERT_EQ(cqB->nss().coll(), "B");
    ASSERT_EQ("{ e: { $eq: 7 } }", cqB->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, MatchBetweenTwoLookupUnwinds) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"},
            {$match: {"fromA.d": 11}},
            {$lookup: {from: "B", localField: "a", foreignField: "c", as: "fromB"}},
            {$unwind: "$fromB"}
        ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}, {"B", {"c"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 3);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 3);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 3);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    // a triangle, which for 3 nodes is also a clique.
    ASSERT_TRUE(getJoinOptMetrics().isClique);
    ASSERT_TRUE(getJoinOptMetrics().isCycle);
    ASSERT_FALSE(getJoinOptMetrics().isChain);
    ASSERT_FALSE(getJoinOptMetrics().isStar);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 3);
    const auto* cqA = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cqA->nss().coll(), "A");
    ASSERT_EQ("{ d: { $eq: 11 } }", cqA->getPrimaryMatchExpression()->toString());
    const auto* cqB = joinModel.getGraph().accessPathAt((NodeId)2);
    ASSERT_EQ(cqB->nss().coll(), "B");
    ASSERT_EQ("{}", cqB->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, SingleMatchOnBothBaseAndAsField) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"},
            {$match: {"fromA.d": 11, "e": 5}}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 2);
    const auto* baseCq = joinModel.getGraph().accessPathAt((NodeId)0);
    ASSERT_EQ("{ e: { $eq: 5 } }", baseCq->getPrimaryMatchExpression()->toString());
    const auto* cq = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cq->nss().coll(), "A");
    ASSERT_EQ("{ d: { $eq: 11 } }", cq->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, SingleMatchOnTwoDifferentAsFields) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"},
            {$lookup: {from: "B", localField: "a", foreignField: "c", as: "fromB"}},
            {$unwind: "$fromB"},
            {$match: {"fromA.d": 11, "fromB.e": 7}}
        ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}, {"B", {"c"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 3);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 3);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 3);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    // a triangle, which for 3 nodes is also a clique.
    ASSERT_TRUE(getJoinOptMetrics().isClique);
    ASSERT_TRUE(getJoinOptMetrics().isCycle);
    ASSERT_FALSE(getJoinOptMetrics().isChain);
    ASSERT_FALSE(getJoinOptMetrics().isStar);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 3);
    const auto* baseCq = joinModel.getGraph().accessPathAt((NodeId)0);
    ASSERT_EQ("{}", baseCq->getPrimaryMatchExpression()->toString());
    const auto* cqA = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cqA->nss().coll(), "A");
    ASSERT_EQ("{ d: { $eq: 11 } }", cqA->getPrimaryMatchExpression()->toString());
    const auto* cqB = joinModel.getGraph().accessPathAt((NodeId)2);
    ASSERT_EQ(cqB->nss().coll(), "B");
    ASSERT_EQ("{ e: { $eq: 7 } }", cqB->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, AbsorbedFilterOnChainedLookup) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"},
            {$lookup: {from: "B", localField: "fromA.c", foreignField: "d", as: "fromB"}},
            {$unwind: "$fromB"},
            {$match: {"fromB.e": 7}}
        ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv, "c"sv}}, {"B", {"d"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 3);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 3);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    // a 3-node path, which is both a chain and a star.
    ASSERT_FALSE(getJoinOptMetrics().isClique);
    ASSERT_FALSE(getJoinOptMetrics().isCycle);
    ASSERT_TRUE(getJoinOptMetrics().isChain);
    ASSERT_TRUE(getJoinOptMetrics().isStar);

    const auto& joinModel = swJoinModel.getValue();
    ASSERT_EQ(joinModel.getGraph().numNodes(), 3);
    const auto* baseCq = joinModel.getGraph().accessPathAt((NodeId)0);
    ASSERT_EQ("{}", baseCq->getPrimaryMatchExpression()->toString());
    const auto* cqA = joinModel.getGraph().accessPathAt((NodeId)1);
    ASSERT_EQ(cqA->nss().coll(), "A");
    ASSERT_EQ("{}", cqA->getPrimaryMatchExpression()->toString());
    const auto* cqB = joinModel.getGraph().accessPathAt((NodeId)2);
    ASSERT_EQ(cqB->nss().coll(), "B");
    ASSERT_EQ("{ e: { $eq: 7 } }", cqB->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, GroupOnMainCollection) {
    const auto query = R"([
            {$group: {_id: "$key", a: {$avg: "$c"}}},
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"},
            {$lookup: {from: "B", localField: "a", foreignField: "b", as: "fromB"}},
            {$unwind: "$fromB"}
        ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}, {"B", {"b"sv}}});

    // We bail after failing to build a join model.
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kIneligiblePrefixStage));
}

TEST_F(PipelineAnalyzerTest, ConflictingLocalFields) {
    // Conflicting prefix in the local field

    auto query = R"([
        {$lookup: {from: "B", as: "a.b", localField: "x", foreignField: "y"}},
        {$unwind: "$a.b"},
        {$lookup: {from: "C", as: "c", localField: "a", foreignField: "z"}},
        {$unwind: "$c"}
    ])";

    auto pipeline = makePipeline(query, {"B", "C"});
    markFieldsAsScalar(*pipeline, {"x"sv, "a"sv}, {{"B", {"y"sv}}, {"C", {"z"sv}}});
    // We don't detect ineligibility of local path fields here.
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    // But we do here, and shorten the prefix.
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kUnresolvableJoinPath));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 1);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    ASSERT_EQ(swJoinModel.getValue().getGraph().numNodes(), 2);
    ASSERT_EQ(swJoinModel.getValue().getGraph().numEdges(), 1);
}

TEST_F(PipelineAnalyzerTest, LocalFieldExactlyMatchesPriorAsField) {
    // The second $lookup's localField "a" is *exactly* the first $lookup's "as" field (as opposed
    // to an ancestor of it, as in ConflictingLocalFields). Resolving it reaches a different branch
    // in PathResolver::resolve(): the embed path is a prefix of the field path (equal paths count
    // as a prefix), so the early conflict bail is skipped and the path is stripped. This must not
    // crash - the path refers to the bare embedded field, which is not traceable to a base
    // collection, so the second $lookup can't be incorporated. We bail gracefully by ending the
    // prefix there, leaving a valid 2-node join graph (base + B).
    auto query = R"([
        {$lookup: {from: "B", as: "a", localField: "x", foreignField: "y"}},
        {$unwind: "$a"},
        {$lookup: {from: "C", as: "c", localField: "a", foreignField: "z"}},
        {$unwind: "$c"}
    ])";

    auto pipeline = makePipeline(query, {"B", "C"});
    markFieldsAsScalar(*pipeline, {"x"sv, "a"sv}, {{"B", {"y"sv}}, {"C", {"z"sv}}});
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kUnresolvableJoinPath));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 1);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    ASSERT_EQ(swJoinModel.getValue().getGraph().numNodes(), 2);
    ASSERT_EQ(swJoinModel.getValue().getGraph().numEdges(), 1);
}

TEST_F(PipelineAnalyzerTest, ConflictingLocalFieldExprSyntax) {
    const auto query = R"([
    {$lookup: {from: "B", as: "foo.b", localField: "x", foreignField: "y"}},
    {$unwind: "$foo.b"},
    {
        $lookup: {
            from: "A",
            let: {foo: "$foo", bar: "$bar"},
            pipeline: [
                {
                    $match: {
                        $expr: {
                            $and: [
                                {$eq: ["$foo", "$$foo"]},
                                {$eq: ["$bar", "$$bar"]}
                            ]
                        }
                    }
                }
            ],
            as: "a"
        }
    },
    {$unwind: "$a"}
    ])";

    auto pipeline = makePipeline(query, {"B", "A"});
    markFieldsAsScalar(
        *pipeline, {"x"sv, "foo"sv, "bar"sv}, {{"B", {"y"sv}}, {"A", {"foo"sv, "bar"sv}}});
    // We don't detect ineligibility of local path fields here.
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    // But we do here, and shorten the prefix.
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kUnresolvableJoinPath));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 1);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    ASSERT_EQ(swJoinModel.getValue().getGraph().numNodes(), 2);
    ASSERT_EQ(swJoinModel.getValue().getGraph().numEdges(), 1);
}

TEST_F(PipelineAnalyzerTest, CompatibleAsFields) {
    auto query = R"([
            {$lookup: {from: "B", as: "x.y", localField: "x.c", foreignField: "c"}},
            {$unwind: "$x.y"},
            {$lookup: {from: "C", as: "x.z", localField: "x.y.d", foreignField: "d"}},
            {$unwind: "$x.z"}
        ])";
    auto pipeline = makePipeline(query, {"B", "C"});
    markFieldsAsScalar(*pipeline, {"x.c"sv}, {{"B", {"c"sv, "d"sv}}, {"C", {"d"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 3);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 3);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    // a 3-node path, which is both a chain and a star.
    ASSERT_FALSE(getJoinOptMetrics().isClique);
    ASSERT_FALSE(getJoinOptMetrics().isCycle);
    ASSERT_TRUE(getJoinOptMetrics().isChain);
    ASSERT_TRUE(getJoinOptMetrics().isStar);
}

TEST_F(PipelineAnalyzerTest, GroupInMiddleIneligible) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"},
            {$group: {_id: "$key", a: {$avg: "$c"}}},
            {$lookup: {from: "B", localField: "a", foreignField: "b", as: "fromB"}},
            {$unwind: "$fromB"}
        ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    // We don't detect ineligibility here.
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    // This should show that our suffix starts at the $group.
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kUnsupportedStage));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 1);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    auto& joinModel = swJoinModel.getValue();
    goldenCtx.outStream() << joinModel.toString(true) << std::endl;
}

TEST_F(PipelineAnalyzerTest, SuffixGroupKeepsNonArrayIdFields) {
    auto pipeline = makePipeline(R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"},
            {$group: {_id: "$key"}}
        ])",
                                 {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});
    checked_cast<DocumentSourceGroup&>(*pipeline->getSources().back()).setNonArrayIdFields({"_id"});

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    const auto& suffix = *swJoinModel.getValue().getSuffix();
    ASSERT_EQ(
        checked_cast<DocumentSourceGroup&>(*suffix.getSources().front()).getNonArrayIdFields(),
        OrderedPathSet({"_id"}));
}

TEST_F(PipelineAnalyzerTest, GroupInSubPipeline) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA",
                       pipeline: [{$group: {_id: "$key", a: {$avg: "$c"}}}] }
            },
            {$unwind: "$fromA"},
            {$lookup: {from: "B", localField: "a", foreignField: "b", as: "fromB"}},
            {$unwind: "$fromB"}
        ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"a"}, {{"A", {"b"}}, {"B", {"b"}}});

    // We bail after failing to build a join model.
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kIneligibleSubPipelineStage));
}

TEST_F(PipelineAnalyzerTest, IneligibleSubPipelineStage) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA",
                       pipeline: [{$lookup: {from: "B", localField: "b", foreignField: "b", as:
                       "innerB"}}]}
            },
            {$unwind: "$fromA"},
            {$lookup: {from: "B", localField: "a", foreignField: "b", as: "fromB"}},
            {$unwind: "$fromB"}
        ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}, {"B", {"b"sv}}});

    // We bail after failing to build a join model.
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kIneligibleSubPipelineStage));
}

TEST_F(PipelineAnalyzerTest, LongPrefix) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);
    const auto query = R"([
            {$match: {c: 1}},
            {$project: {a: 1, c: 1}},
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"},
            {$lookup: {from: "B", localField: "a", foreignField: "b", as: "fromB"}},
            {$unwind: "$fromB"}
        ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}, {"B", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 3);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 3);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 3);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    // a triangle, which for 3 nodes is also a clique.
    ASSERT_TRUE(getJoinOptMetrics().isClique);
    ASSERT_TRUE(getJoinOptMetrics().isCycle);
    ASSERT_FALSE(getJoinOptMetrics().isChain);
    ASSERT_FALSE(getJoinOptMetrics().isStar);
    auto& joinModel = swJoinModel.getValue();
    goldenCtx.outStream() << joinModel.toString(true) << std::endl;
}

TEST_F(PipelineAnalyzerTest, PipelineIneligibleForSortStage) {
    const auto sortPrefixQuery = R"([
            {$match: {c: 1}},
            {$sort: {e: 1}},
            {$project: {k: 0}},
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"},
            {$lookup: {from: "B", localField: "a", foreignField: "b", as: "fromB"}},
            {$unwind: "$fromB"}
        ])";

    auto pipeline = makePipeline(sortPrefixQuery, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"a"}, {{"A", {"b"}}, {"B", {"b"}}});

    // We bail after failing to build a join model.
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kIneligiblePrefixStage));
}

TEST_F(PipelineAnalyzerTest, LocalFieldOverride) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "a"}},
            {$unwind: "$a"},
            {$lookup: {from: "B", localField: "b", foreignField: "b", as: "b"}},
            {$unwind: "$b"}
        ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"a"sv, "b"sv}, {{"A", {"b"sv}}, {"B", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 3);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 3);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    // a 3-node path, which is both a chain and a star.
    ASSERT_FALSE(getJoinOptMetrics().isClique);
    ASSERT_FALSE(getJoinOptMetrics().isCycle);
    ASSERT_TRUE(getJoinOptMetrics().isChain);
    ASSERT_TRUE(getJoinOptMetrics().isStar);
    auto& joinModel = swJoinModel.getValue();
    goldenCtx.outStream() << joinModel.toString(true) << std::endl;
}

TEST_F(PipelineAnalyzerTest, PipelineWithProjectsJoinPredicatesUnmodifiedOk) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);
    const auto query = R"([
            {$project: {a: 1, b: 1}},
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "x", pipeline: [
                {$project: {_id: 0}}
            ]}},
            {$unwind: "$x"}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a", "b"}, {{"A", {"b"}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    auto& joinModel = swJoinModel.getValue();
    goldenCtx.outStream() << joinModel.toString(true) << std::endl;
}

TEST_F(PipelineAnalyzerTest, PipelineWithProjectsJoinPredicateModifiedForJoinBails) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "x", pipeline: [
                {$project: {b: "$c.d.e.f"}}
            ]}},
            {$unwind: "$x"}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a", "b"}, {{"A", {"b"}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    // We can't support a query where a join predicate field is modified in the subpipeline.
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kUnresolvableJoinPath));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 1);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 1);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
}

TEST_F(PipelineAnalyzerTest, PipelineWithProjectsExprJoinPredicateModifiedForJoinBails) {
    const auto query = R"([
            {$lookup: {from: "A", as: "a", let: {aa: "$a"}, pipeline: [
                {$match: {$expr: {$eq: ["$$aa", "$b"]}}},
                {$project: {b: "$c.d.e.f"}}
            ]}},
            {$unwind: "$a"}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a", "b"}, {{"A", {"b"}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    // We can't support a query where a join predicate field is modified in the subpipeline.
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kUnresolvableJoinPath));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 1);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 1);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
}

TEST_F(PipelineAnalyzerTest, PrefixTooComplexForCQPushdownBails) {
    const auto query = R"([
            {$project: {a: 1}},
            {$addFields: {bar: "$a"}},
            {$match: {bar: {$gt: 0}}},
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "a"}},
            {$unwind: "$a"}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a", "b"}, {{"A", {"b"}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kUnsupportedStage));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 1);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 1);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
}

TEST_F(PipelineAnalyzerTest, InferredPredicateDoesntDiscardProjections) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);
    const auto query = R"([
            {$project: {a: 1, b: 1}},
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "x", pipeline: [
                {$match: {b: {$eq: 3}}},
                {$project: {_id: 0}}
            ]}},
            {$unwind: "$x"}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a", "b"}, {{"A", {"b"}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 1);
    auto& joinModel = swJoinModel.getValue();
    goldenCtx.outStream() << joinModel.toString(true) << std::endl;
}

// A rooted $or in a $lookup's sub-pipeline produces a CanonicalQuery eligible for subplanning,
// which join optimization does not support. We must bail out and report the reason.
TEST_F(PipelineAnalyzerTest, SubPipelineRootedOrBailsOut) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "a", pipeline: [
                {$match: {$or: [{c: 1}, {d: 2}]}}
            ]}},
            {$unwind: "$a"}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kRootedOrSubplanning));
}

TEST_F(PipelineAnalyzerTest, PrefixSbeIncompatibleMatchBailsOut) {
    for (const auto* match :
         {R"({$match: {"c.0": 1}})", R"({$match: {$expr: {$eq: [{$getField: "c"}, 1]}}})"}) {
        const auto query = std::string{"["} + match + R"(,
                {$lookup: {from: "A", localField: "a", foreignField: "b", as: "a"}},
                {$unwind: "$a"}
            ])";

        auto pipeline = makePipeline(query, {"A"});
        markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

        auto swJoinModel = AggJoinModel::constructJoinModel(
            *pipeline, defaultBuildParams, getFreshJoinOptMetrics());
        ASSERT_NOT_OK(swJoinModel) << match;
        ASSERT_FALSE(getJoinOptMetrics().joinOptimizable) << match;
        ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value()) << match;
        ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
                  toStringData(JoinFallbackReason::kSbeIncompatibleExpression))
            << match;
    }
}

TEST_F(PipelineAnalyzerTest, SubPipelineSbeIncompatibleMatchBailsOut) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "a", pipeline: [
                {$match: {"c.0": 1}}
            ]}},
            {$unwind: "$a"}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kSbeIncompatibleExpression));
}

TEST_F(PipelineAnalyzerTest, TrailingSbeIncompatibleMatchBailsOut) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"},
            {$match: {"fromA.c.0": 1}}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kSbeIncompatibleExpression));
}

TEST_F(PipelineAnalyzerTest, SortKeyMetadataDependencyBailsOut) {
    // $rank depends on the sort key metadata, which SBE cannot produce for the base node.
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"},
            {$setWindowFields: {sortBy: {_id: 1}, output: {r: {$rank: {}}}}}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kSbeIncompatibleExpression));
}

TEST_F(PipelineAnalyzerTest, SbeIncompatibleNodePredicateIsNotInferred) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
            {$unwind: "$fromA"},
            {$lookup: {from: "B", localField: "a", foreignField: "c", as: "fromB", pipeline: [
                {$match: {c: 1, "d.0": 1}}
            ]}},
            {$unwind: "$fromB"}
        ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}, {"B", {"c"sv}}});

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kSbeIncompatibleExpression));
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);

    const auto& joinGraph = swJoinModel.getValue().getGraph();
    ASSERT_EQ("{}", joinGraph.accessPathAt((NodeId)0)->getPrimaryMatchExpression()->toString());
    ASSERT_EQ("{}", joinGraph.accessPathAt((NodeId)1)->getPrimaryMatchExpression()->toString());
}

TEST_F(PipelineAnalyzerTest, SubPipelineTooComplexForCQPushdownBails) {
    const auto query = R"([
            {$lookup: {from: "A", localField: "a", foreignField: "b", as: "a", pipeline: [
                {$project: {_id: 0}},
                {$addFields: {bar: "$a"}},
                {$match: {bar: {$gt: 0}}}
            ]}},
            {$unwind: "$a"}
        ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a", "b"}, {{"A", {"b"}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kUnsupportedStage));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 1);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 1);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
}

// Tests that a $project stage as the only stage in a subpipeline (no $match) that excludes
// non-join-predicate fields is correctly handled: the model is built successfully and the
// projection is preserved in the foreign node's access path.
TEST_F(PipelineAnalyzerTest, SubpipelineProjectOnlyExcludesNonJoinFieldOk) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);
    const auto query = R"([
        {$lookup: {from: "A", localField: "a", foreignField: "b", as: "x", pipeline: [
            {$project: {_id: 0, c: 0}}
        ]}},
        {$unwind: "$x"}
    ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a", "b"}, {{"A", {"b", "c"}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    auto& joinModel = swJoinModel.getValue();
    goldenCtx.outStream() << joinModel.toString(true) << std::endl;
}

// Tests that a $project stage in a subpipeline for an $expr-join that does not modify or
// rename the join predicate field succeeds. The projection on non-join fields must be
// preserved in the foreign node's access path.
TEST_F(PipelineAnalyzerTest, SubpipelineExprJoinProjectNotModifyingJoinFieldOk) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);
    const auto query = R"([
        {$lookup: {from: "A", as: "x", let: {aa: "$a"}, pipeline: [
            {$match: {$expr: {$eq: ["$$aa", "$b"]}}},
            {$project: {_id: 0, c: 0}}
        ]}},
        {$unwind: "$x"}
    ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a", "b"}, {{"A", {"b", "c"}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    auto& joinModel = swJoinModel.getValue();
    goldenCtx.outStream() << joinModel.toString(true) << std::endl;
}

// Tests that an inclusion $project in the pipeline prefix that excludes the join predicate
// field (localField) causes model construction to bail.
TEST_F(PipelineAnalyzerTest, PrefixProjectInclusionExcludesJoinFieldBails) {
    const auto query = R"([
        {$project: {_id: 0, c: 1}},
        {$lookup: {from: "A", localField: "a", foreignField: "b", as: "x"}},
        {$unwind: "$x"}
    ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a", "b", "c"}, {{"A", {"b"}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    // We bail because the inclusion $project drops field "a" (the localField).
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kUnresolvableJoinPath));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 1);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 1);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
}

// Tests that an exclusion $project on the base collection makes the pipeline ineligible for join
// reordering. TODO SERVER-131452: Enable this case.
TEST_F(PipelineAnalyzerTest, PrefixExclusionProjectIsIneligible) {
    const auto query = R"([
        {$project: {c: 0}},
        {$lookup: {from: "A", localField: "a", foreignField: "b", as: "x"}},
        {$unwind: "$x"}
    ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a", "b", "c"}, {{"A", {"b"}}});

    // We bail after failing to build a join model.
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kIneligiblePrefixStage));
}

// An exclusion $project on a subpath of the base collection is ineligible as well.
TEST_F(PipelineAnalyzerTest, PrefixExclusionProjectOnSubPathIsIneligible) {
    const auto query = R"([
        {$match: {a: {$gt: 0}}},
        {$project: {"c.d": 0}},
        {$lookup: {from: "A", localField: "a", foreignField: "b", as: "x"}},
        {$unwind: "$x"}
    ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a", "b", "c.d"}, {{"A", {"b"}}});

    // We bail after failing to build a join model.
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kIneligiblePrefixStage));
}

// Exclusion projections are still supported in a $lookup subpipeline- only the base collection is
// restricted.
TEST_F(PipelineAnalyzerTest, SubPipelineExclusionProjectIsEligible) {
    const auto query = R"([
        {$lookup: {from: "A", localField: "a", foreignField: "b", as: "x", pipeline: [
            {$project: {c: 0}}
        ]}},
        {$unwind: "$x"}
    ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"}, {{"A", {"b", "c"}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
}

// Tests that two joins each having a $project in their subpipeline are correctly handled.
// The first join has a $match + $project, and the second has a $project-only subpipeline.
// Both projections must be preserved in their respective nodes' access paths.
TEST_F(PipelineAnalyzerTest, TwoJoinsEachWithSubpipelineProjectOk) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);
    const auto query = R"([
        {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA", pipeline: [
            {$match: {c: {$gt: 0}}},
            {$project: {_id: 0}}
        ]}},
        {$unwind: "$fromA"},
        {$lookup: {from: "B", localField: "a", foreignField: "b", as: "fromB", pipeline: [
            {$project: {_id: 0, d: 0}}
        ]}},
        {$unwind: "$fromB"}
    ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"a"}, {{"A", {"b"}}, {"B", {"b"}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 3);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 3);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 3);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    // a triangle, which for 3 nodes is also a clique.
    ASSERT_TRUE(getJoinOptMetrics().isClique);
    ASSERT_TRUE(getJoinOptMetrics().isCycle);
    ASSERT_FALSE(getJoinOptMetrics().isChain);
    ASSERT_FALSE(getJoinOptMetrics().isStar);
    auto& joinModel = swJoinModel.getValue();
    goldenCtx.outStream() << joinModel.toString(true) << std::endl;
}

TEST_F(PipelineAnalyzerTest, InvalidPipelinePrefixDetected) {
    const auto query = R"([
        {$match: {a: {$gt: 0}}},
        {$sort: {b: 1}},
        {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA"}},
        {$unwind: "$fromA"},
        {$lookup: {from: "B", localField: "a", foreignField: "b", as: "fromB"}},
        {$unwind: "$fromB"}
    ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"a"}, {{"A", {"b"}}, {"B", {"b"}}});

    // We bail after failing to build a join model.
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kIneligiblePrefixStage));
}

TEST_F(PipelineAnalyzerTest, InvalidSubPipelineDetected) {
    const auto query = R"([
        {$lookup: {from: "A", localField: "a", foreignField: "b", as: "fromA", pipeline: [
            {$match: {a: {$gt: 0}}},
            {$sort: {b: 1}}
        ]}},
        {$unwind: "$fromA"},
        {$lookup: {from: "B", localField: "a", foreignField: "b", as: "fromB"}},
        {$unwind: "$fromB"}
    ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"a"}, {{"A", {"b"}}, {"B", {"b"}}});

    // We bail after failing to build a join model.
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kIneligibleSubPipelineStage));
}

TEST_F(PipelineAnalyzerTest, tooManyNodes) {
    static constexpr size_t numJoins = 5;
    auto pipeline = makePipelineOfSize(numJoins);
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});
    // Configure the buildParams that one $lookup/$unwind pair is forced to the suffix because the
    // maximum number of nodes is hit.
    AggModelBuildParams buildParams{
        .joinGraphBuildParams =
            JoinGraphBuildParams(/*maxNodes=*/numJoins, /*maxEdges=*/kHardMaxEdgesInJoin),
        .maxNumberNodesConsideredForImplicitEdges = kMaxNumberNodesConsideredForImplicitEdges};
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, buildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kTooManyNodes));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 1);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 5);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 4);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 4);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 3);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 6);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    // 5 nodes and 7 edges: the inferred edges create cycles, but not a clique.
    ASSERT_FALSE(getJoinOptMetrics().isClique);
    ASSERT_TRUE(getJoinOptMetrics().isCycle);
    ASSERT_FALSE(getJoinOptMetrics().isChain);
    ASSERT_FALSE(getJoinOptMetrics().isStar);
    // One $lookup with absorbed $unwind was left unoptimized.
    ASSERT_EQ(swJoinModel.getValue().getSuffix()->getSources().size(), 1);
}

TEST_F(PipelineAnalyzerTest, tooManyEdges) {
    static constexpr size_t numJoins = 5;
    auto pipeline = makePipelineOfSize(numJoins);
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b"sv}}});
    // Configure the buildParams that one $lookup/$unwind pair is forced to the suffix because the
    // maximum number of edges is hit.
    AggModelBuildParams buildParams{
        .joinGraphBuildParams =
            JoinGraphBuildParams(/*maxNodes=*/kHardMaxNodesInJoin, /*maxEdges=*/numJoins - 1),
        .maxNumberNodesConsideredForImplicitEdges = kMaxNumberNodesConsideredForImplicitEdges};
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, buildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kTooManyEdgesOrPredicates));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 1);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 5);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 4);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 4);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 3);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    // every $lookup joins on the same base field, so this is a 5-node star. The edge cap blocked
    // the inference that would have made it a clique.
    ASSERT_FALSE(getJoinOptMetrics().isClique);
    ASSERT_FALSE(getJoinOptMetrics().isCycle);
    ASSERT_FALSE(getJoinOptMetrics().isChain);
    ASSERT_TRUE(getJoinOptMetrics().isStar);
    // One $lookup with absorbed $unwind was left unoptimized.
    ASSERT_EQ(swJoinModel.getValue().getSuffix()->getSources().size(), 1);
}

TEST_F(PipelineAnalyzerTest, SingleJoinCompoundPredicate) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);
    const auto query = R"([
    {
        $lookup: {
            from: "A",
            let: {foo: "$foo", bar: "$bar"},
            pipeline: [
                {
                    $match: {
                        $expr: {
                            $and: [
                                {$eq: ["$foo", "$$foo"]},
                                {$eq: ["$$bar", "$bar"]}
                            ]
                        }
                    }
                }
            ],
            as: "a"
        }
    },
    {$unwind: "$a"}
    ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"foo"sv, "bar"sv}, {{"A", {"foo"sv, "bar"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    auto& joinModel = swJoinModel.getValue();
    goldenCtx.outStream() << joinModel.toString(true) << std::endl;
}

TEST_F(PipelineAnalyzerTest, CompoundJoinKeyWithLocalForeignSyntax) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);
    // We expect this graph to add an implicit edge with both foo and bar predicates
    const auto query = R"([
    {
        $lookup: {
            from: "A",
            localField: "foo",
            foreignField: "foo",
            let: {bar: "$bar"},
            pipeline: [
                {
                    $match: {
                        $expr: {
                            $and: [
                                {$eq: ["$bar", "$$bar"]},
                                {$eq: ["$baz", 5]}
                            ]
                        }
                    }
                }
            ],
            as: "a"
        }
    },
    {$unwind: "$a"},
    {
        $lookup: {
            from: "B",
            localField: "foo",
            foreignField: "foo",
            let: {bar: "$bar"},
            pipeline: [
                {
                    $match: {
                        $expr: {
                            $and: [
                                {$eq: ["$bar", "$$bar"]},
                                {$eq: ["$baz", 6]}
                            ]
                        }
                    }
                }
            ],
            as: "b"
        }
    },
    {$unwind: "$b"}
    ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(
        *pipeline, {"foo"sv, "bar"sv}, {{"A", {"foo"sv, "bar"sv}}, {"B", {"foo"sv, "bar"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 3);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 3);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 6);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    // a triangle, which for 3 nodes is also a clique.
    ASSERT_TRUE(getJoinOptMetrics().isClique);
    ASSERT_TRUE(getJoinOptMetrics().isCycle);
    ASSERT_FALSE(getJoinOptMetrics().isChain);
    ASSERT_FALSE(getJoinOptMetrics().isStar);
    auto& joinModel = swJoinModel.getValue();
    goldenCtx.outStream() << joinModel.toString(true) << std::endl;
}

TEST_F(PipelineAnalyzerTest, DuplicateExprEqAndEqEdges) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);
    // This test joins on the "bar" field in several different ways, ensuring that we don't keep
    // both an expr and a regular eq predicate on the same edge, while at the same time adding
    // implicit edges as eqs in all cases where we can.
    const auto query = R"([
    {
        $lookup: {
            from: "A",
            localField: "bar",
            foreignField: "bar",
            as: "localForeign"
        }
    },
    {$unwind: "$localForeign"},
    {
        $lookup: {
            from: "B",
            let: {bar: "$bar"},
            pipeline: [
                {
                    $match: {
                        $expr: {$eq: ["$bar", "$$bar"]}
                    }
                }
            ],
            as: "correlatedSubpipeline"
        }
    },
    {$unwind: "$correlatedSubpipeline"},
    {
        $lookup: {
            from: "C",
            localField: "bar",
            foreignField: "bar",
            let: {bar: "$bar"},
            pipeline: [
                {
                    $match: {
                        $expr: {$eq: ["$bar", "$$bar"]}
                    }
                }
            ],
            as: "both"
        }
    },
    {$unwind: "$both"}
    ])";

    auto pipeline = makePipeline(query, {"A", "B", "C"});
    markFieldsAsScalar(
        *pipeline, {"bar"sv}, {{"A", {"bar"sv}}, {"B", {"bar"sv}}, {"C", {"bar"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 4);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 4);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 3);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 3);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 6);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    // every pair of nodes is joined, i.e. a clique.
    ASSERT_TRUE(getJoinOptMetrics().isClique);
    ASSERT_TRUE(getJoinOptMetrics().isCycle);
    ASSERT_FALSE(getJoinOptMetrics().isChain);
    ASSERT_FALSE(getJoinOptMetrics().isStar);
    auto& joinModel = swJoinModel.getValue();
    goldenCtx.outStream() << joinModel.toString(true) << std::endl;
}

TEST_F(PipelineAnalyzerTest, ExprOnlyImplicitEdges) {
    unittest::GoldenTestContext goldenCtx(&goldenTestConfig);
    const auto query = R"([
    {
        $lookup: {
            from: "A",
            let: {bar: "$bar"},
            pipeline: [
                {
                    $match: {
                        $expr: {$eq: ["$bar", "$$bar"]}
                    }
                }
            ],
            as: "a"
        }
    },
    {$unwind: "$a"},
    {
        $lookup: {
            from: "B",
            let: {bar: "$bar"},
            pipeline: [
                {
                    $match: {
                        $expr: {$eq: ["$bar", "$$bar"]}
                    }
                }
            ],
            as: "b"
        }
    },
    {$unwind: "$b"}
    ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"bar"sv}, {{"A", {"bar"sv}}, {"B", {"bar"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 3);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 3);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 3);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    // a triangle, which for 3 nodes is also a clique.
    ASSERT_TRUE(getJoinOptMetrics().isClique);
    ASSERT_TRUE(getJoinOptMetrics().isCycle);
    ASSERT_FALSE(getJoinOptMetrics().isChain);
    ASSERT_FALSE(getJoinOptMetrics().isStar);
    auto& joinModel = swJoinModel.getValue();
    goldenCtx.outStream() << joinModel.toString(true) << std::endl;
}

TEST_F(PipelineAnalyzerTest, PipelineIneligibleWithCorrelatedNonJoinPredicate) {
    const auto query = R"([
    {
        $lookup: {
            from: "A",
            localField: "foo",
            foreignField: "foo",
            let: {bar: "$bar"},
            pipeline: [
                {
                    $match: {
                        $expr: {$gt: ["$bar", "$$bar"]}
                    }
                }
            ],
            as: "a"
        }
    },
    {$unwind: "$a"}
    ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"foo"sv}, {{"A", {"foo"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kNonEquijoinCorrelatedPredicate));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 1);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 1);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
}

TEST_F(PipelineAnalyzerTest, PipelineIneligibleWithNonFieldPathVariable) {
    const auto query = R"([
    {
        $lookup: {
            from: "A",
            localField: "foo",
            foreignField: "foo",
            let: {bar: {$concat: ['$bar', '-suffix']}},
            pipeline: [
                {
                    $match: {
                        $expr: {$eq: ["$bar", "$$bar"]}
                    }
                }
            ],
            as: "a"
        }
    },
    {$unwind: "$a"}
    ])";

    auto pipeline = makePipeline(query, {"A", "B"});
    markFieldsAsScalar(*pipeline, {"foo"sv}, {{"A", {"foo"sv}}});

    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));

    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kNonEquijoinCorrelatedPredicate));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 1);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 1);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
}

TEST_F(PipelineAnalyzerTest, NumericLocalFieldExprIneligibleJoinPredicate) {
    // Numeric component in the let-bound local field path.
    const auto query = R"([
    {
        $lookup: {
            from: "A",
            let: {x: "$a.0"},
            pipeline: [{$match: {$expr: {$eq: ["$b", "$$x"]}}}],
            as: "fromA"
        }
    },
    {$unwind: "$fromA"}
    ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a.0"sv}, {{"A", {"b"sv}}});
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kPredicateFieldNumericComponent));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 1);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 1);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
}

TEST_F(PipelineAnalyzerTest, NumericForeignFieldExprIneligibleJoinPredicate) {
    // Numeric component in the foreign field path inside $expr.
    const auto query = R"([
    {
        $lookup: {
            from: "A",
            let: {x: "$a"},
            pipeline: [{$match: {$expr: {$eq: ["$b.0", "$$x"]}}}],
            as: "fromA"
        }
    },
    {$unwind: "$fromA"}
    ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a"sv}, {{"A", {"b.0"sv}}});
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kPredicateFieldNumericComponent));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 1);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 1);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
}

TEST_F(PipelineAnalyzerTest, NumericMidPathExprIneligibleJoinPredicate) {
    // Numeric component in the middle of a dotted path in the let binding.
    const auto query = R"([
    {
        $lookup: {
            from: "A",
            let: {x: "$a.0.b"},
            pipeline: [{$match: {$expr: {$eq: ["$c", "$$x"]}}}],
            as: "fromA"
        }
    },
    {$unwind: "$fromA"}
    ])";

    auto pipeline = makePipeline(query, {"A"});
    markFieldsAsScalar(*pipeline, {"a.0.b"sv}, {{"A", {"c"sv}}});
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kPredicateFieldNumericComponent));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 1);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 1);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
}

TEST_F(PipelineAnalyzerTest, ImplicitEdgeInferenceSelfEdgeSkipped) {
    // Regression test: when both localField ("key") and a let-bound path ("cor.key.foo") from the
    // local collection join to the same foreign field, implicit edge inference transitively infers
    // local.key == local.cor.key.foo. This is a same-node equality, not a join edge, and must be
    // silently skipped rather than trigger a tassert in addEdge().
    const auto query = R"([
    {
        $lookup: {
            from: "base_other",
            localField: "key",
            foreignField: "key",
            let: {f: "$cor.key.foo"},
            pipeline: [{$match: {$expr: {$eq: ["$key", "$$f"]}}}],
            as: "lf"
        }
    },
    { $unwind: "$lf" }
    ])";

    auto pipeline = makePipeline(query, {"base_other"});
    markFieldsAsScalar(*pipeline, {"key"sv, "cor.key.foo"sv}, {{"base_other", {"key"sv}}});
    ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_OK(swJoinModel);
    ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
    ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 2);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 2);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 1);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 2);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
    const auto& joinGraph = swJoinModel.getValue().getGraph();
    ASSERT_EQ(joinGraph.numNodes(), 2);
    ASSERT_EQ(joinGraph.numEdges(), 1);
}

TEST_F(PipelineAnalyzerTest, LeadingMatchAfterLimitPushdownBailsOut) {
    // Regression test: a $limit before a $match prevents the $match from being folded into the
    // base collection's CanonicalQuery (the $match runs *after* the limit, so it can't become a
    // find-layer filter). The limit is still pushed down, leaving the $match as the first stage
    // surfacing in the join-building loop -- before any $lookup has been absorbed. That $match
    // can't encode a join predicate (there is no foreign node yet), so we must bail out
    // gracefully rather than trip tassert 11116400.
    const auto query = R"([
        { $limit: 1 },
        { $match: { x: 1 } },
        {
            $lookup: {
                from: "B",
                localField: "x",
                foreignField: "y",
                as: "joined"
            }
        },
        { $unwind: "$joined" }
    ])";

    auto pipeline = makePipeline(query, {"B"});
    markFieldsAsScalar(*pipeline, {"x"sv}, {{"B", {"y"sv}}});
    auto swJoinModel =
        AggJoinModel::constructJoinModel(*pipeline, defaultBuildParams, getFreshJoinOptMetrics());
    ASSERT_NOT_OK(swJoinModel);
    ASSERT_FALSE(getJoinOptMetrics().joinOptimizable);
    ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
    ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
              toStringData(JoinFallbackReason::kIneligiblePrefixStage));
    ASSERT_EQ(getJoinOptMetrics().numNamespaces, 1);
    ASSERT_EQ(getJoinOptMetrics().numLookupsInSuffix, 0);
    ASSERT_EQ(getJoinOptMetrics().numJoinGraphNodes, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numSyntacticExprJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEdges, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredEqJoinPredicates, 0);
    ASSERT_EQ(getJoinOptMetrics().numInferredSingleTablePredicates, 0);
}

TEST_F(PipelineAnalyzerTest, EmbedPathShadowsResolvedPredicatePath) {
    // The first $lookup uses "a.x" as its localField, attributing that path to the base node.
    // A second $lookup whose "as" field is a prefix of, equal to, or a child of "a.x" must be
    // excluded from the join graph: reordering it past the first lookup would overwrite "a.x" in
    // the document and corrupt the first join predicate. The eligible prefix stops at 2 nodes.
    auto getNodeCount = [&](std::string_view secondAs) -> size_t {
        std::string q = std::string(R"([
            {$lookup: {from: "B", localField: "a.x", foreignField: "k", as: "matched"}},
            {$unwind: "$matched"},
            {$lookup: {from: "C", localField: "q", foreignField: "r", as: ")") +
            std::string(secondAs) + R"("}},
            {$unwind: "$)" +
            std::string(secondAs) + R"("}
        ])";
        auto pipeline = makePipeline(q, {"B", "C"});
        markFieldsAsScalar(*pipeline, {"a.x", "q"}, {{"B", {"k"}}, {"C", {"r"}}});
        ASSERT_TRUE(AggJoinModel::pipelineEligibleForJoinReordering(*pipeline));
        auto sw = AggJoinModel::constructJoinModel(
            *pipeline, defaultBuildParams, getFreshJoinOptMetrics());
        ASSERT_OK(sw);
        ASSERT_TRUE(getJoinOptMetrics().joinOptimizable);
        return sw.getValue().getGraph().numNodes();
    };

    // The metrics from the most recent 'getNodeCount()' call remain on the OpDebug, so the
    // fallback reason can be checked after each case. An excluded second $lookup ends the prefix
    // and must record why.
    auto assertShadowed = [&](std::string_view secondAs) {
        ASSERT_EQ(2u, getNodeCount(secondAs));
        ASSERT_TRUE(getJoinOptMetrics().fallbackReason.has_value());
        ASSERT_EQ(toStringData(*getJoinOptMetrics().fallbackReason),
                  toStringData(JoinFallbackReason::kInvalidEmbedPath));
    };
    auto assertIncluded = [&](std::string_view secondAs) {
        ASSERT_EQ(3u, getNodeCount(secondAs));
        ASSERT_FALSE(getJoinOptMetrics().fallbackReason.has_value());
    };

    // "a" is a prefix of the resolved "a.x" → shadow conflict → second lookup excluded (2 nodes).
    assertShadowed("a");
    // "a.x" exactly matches the resolved path → also excluded (2 nodes).
    assertShadowed("a.x");
    // "a.x.y" extends the resolved path → also excluded (2 nodes).
    assertShadowed("a.x.y");
    // "a.y" is a sibling with no overlap → second lookup included (3 nodes).
    assertIncluded("a.y");
    // "b" is unrelated → second lookup included (3 nodes).
    assertIncluded("b");
}

}  // namespace
}  // namespace mongo::join_ordering
