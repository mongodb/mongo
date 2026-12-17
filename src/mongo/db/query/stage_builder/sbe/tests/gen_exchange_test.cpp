// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/db/exec/sbe/values/bson.h"
#include "mongo/db/exec/sbe/values/value.h"
#include "mongo/db/pipeline/accumulation_statement.h"
#include "mongo/db/pipeline/expression.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/query/compiler/logical_model/projection/projection_parser.h"
#include "mongo/db/query/compiler/physical_model/query_solution/query_solution.h"
#include "mongo/db/query/plan_explainer_sbe.h"
#include "mongo/db/query/query_knobs/query_knob_configuration_test_util.h"
#include "mongo/db/query/stage_builder/sbe/tests/sbe_builder_test_fixture.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/processinfo.h"

#include <algorithm>
#include <memory>
#include <vector>

namespace mongo {
namespace {

constexpr int kNumDocs = 500;

template <typename T, typename... Args>
std::unique_ptr<T> makeProjNode(boost::intrusive_ptr<ExpressionContext> expCtx,
                                std::unique_ptr<QuerySolutionNode> child,
                                BSONObj projection,
                                Args... args) {
    auto emptyMatchExpression =
        unittest::assertGet(MatchExpressionParser::parse(BSONObj{}, expCtx));
    auto projectionAst = projection_ast::parseAndAnalyze(expCtx, projection, ProjectionPolicies{});

    return std::make_unique<T>(
        std::move(child), emptyMatchExpression.get(), projectionAst, args...);
}

class SbeExchangeTest : public SbeStageBuilderTestFixture {
protected:
    void setUp() override {
        SbeStageBuilderTestFixture::setUp();
        // Enough documents for the scan to be split in many more chunks than there are threads.
        std::vector<BSONObj> docs;
        for (int i = 0; i < kNumDocs; ++i) {
            docs.push_back(BSON("_id" << i << "a" << i));
        }
        ASSERT_OK(storageInterface()->createCollection(operationContext(), _nss, {}));
        insertDocuments(_nss, docs);
    }

    bool hasEnoughCores() const {
        return ProcessInfo::getNumAvailableCores() >= 2;
    }

    std::unique_ptr<QuerySolutionNode> makeGatherOverScan(int direction) {
        auto scan = std::make_unique<CollectionScanNode>(_nss);
        scan->direction = direction;
        return std::make_unique<ExchangeNode>(std::move(scan),
                                              ExchangeRouting::gather(/*sortPreserving=*/false));
    }

    /**
     * Navigates the stats tree rooted at 'stats' looking for the node exposing 'actualDop', and
     * returns its value, or boost::none if no node has it.
     */
    static boost::optional<long long> findActualDop(const sbe::PlanStageStats& stats) {
        if (auto elem = stats.debugInfo["actualDop"]; elem.isNumber()) {
            return elem.numberLong();
        }
        for (const auto& child : stats.children) {
            if (auto dop = findActualDop(*child)) {
                return dop;
            }
        }
        return boost::none;
    }

    /**
     * Builds the plan for 'root' and returns every BSON object produced by its result slot. The
     * plan is drained directly rather than through getAllResults(), which yields between calls:
     * ExchangeGather does not support yielding over a collection scan yet.
     */
    std::vector<BSONObj> run(std::unique_ptr<QuerySolutionNode> root) {
        auto colls = acquireCollections(_nss, {});
        attachCollectionAcquisition(colls);
        // Recreate the policy with the acquisitions held, or the construction-time override
        // downgrades it to INTERRUPT_ONLY and the exchange falls back to single-threaded.
        resetYieldPolicy();
        auto [resultSlots, stage, data, expCtx] = buildPlanStage(makeQuerySolution(std::move(root)),
                                                                 colls,
                                                                 /*hasRecordId=*/false,
                                                                 BuildPlanStageParam{});
        auto accessor = prepareTree(&data.env.ctx, stage.get(), resultSlots[0]);

        std::vector<BSONObj> results;
        while (stage->getNext() == sbe::PlanState::ADVANCED) {
            auto [tag, val] = accessor->getViewOfValue();
            if (tag == sbe::value::TypeTags::bsonObject) {
                results.push_back(BSONObj(sbe::value::bitcastTo<const char*>(val)).getOwned());
            } else {
                ASSERT_EQ(tag, sbe::value::TypeTags::Object);
                BSONObjBuilder builder;
                sbe::bson::convertToBsonObj(builder, sbe::value::getObjectView(val));
                results.push_back(builder.obj());
            }
        }

        // The gather must really have run in parallel, or it would have been single threaded.
        auto rootStats = stage->getStats(/*includeDebugInfo=*/true);
        auto actualDop = findActualDop(*rootStats);
        ASSERT_TRUE(actualDop.has_value());
        ASSERT_GT(*actualDop, 1);

        stage->close();
        return results;
    }

    QueryKnobGuardForTest makeDopGuard(int dop) {
        return QueryKnobGuardForTest{
            operationContext(), "internalQueryMaxDegreeOfParallelism", dop};
    }
};

void assertAllDocsReturnedOnce(std::vector<BSONObj> results) {
    ASSERT_EQ(results.size(), static_cast<size_t>(kNumDocs));
    std::vector<int> ids;
    for (const auto& doc : results) {
        ids.push_back(doc["_id"].numberInt());
    }
    std::sort(ids.begin(), ids.end());
    for (int i = 0; i < kNumDocs; ++i) {
        ASSERT_EQ(ids[i], i);
    }
}

TEST_F(SbeExchangeTest, GatherOverCollScan) {
    if (!hasEnoughCores()) {
        return;
    }
    auto dop = makeDopGuard(4);
    assertAllDocsReturnedOnce(run(makeGatherOverScan(/*direction=*/1)));
}

TEST_F(SbeExchangeTest, GatherOverBackwardCollScan) {
    if (!hasEnoughCores()) {
        return;
    }
    auto dop = makeDopGuard(4);
    assertAllDocsReturnedOnce(run(makeGatherOverScan(/*direction=*/-1)));
}

TEST_F(SbeExchangeTest, CountOverGather) {
    if (!hasEnoughCores()) {
        return;
    }
    auto dop = makeDopGuard(4);

    // GROUP(count) -> EXCHANGE(gather) -> COLLSCAN: the single-threaded parent must see every
    // document produced by the parallel scan.
    boost::intrusive_ptr<ExpressionContext> expCtx = new ExpressionContextForTest();
    auto bson = fromjson("{count: {$count: {}}}");
    VariablesParseState vps = expCtx->variablesParseState;
    auto groupByExpression = ExpressionConstant::create(expCtx.get(), Value(BSONNULL));
    auto groupNode = std::make_unique<GroupNode>(
        makeGatherOverScan(/*direction=*/1),
        groupByExpression,
        std::vector<AccumulationStatement>{
            AccumulationStatement::parseAccumulationStatement(expCtx.get(), bson["count"], vps)},
        /*doingMerge=*/false,
        /*willBeMerged=*/false,
        /*shouldProduceBson=*/true);
    auto projectNode = makeProjNode<ProjectionNodeDefault>(
        expCtx.get(), std::move(groupNode), BSON("count" << 1 << "_id" << 0));

    auto results = run(std::move(projectNode));
    ASSERT_EQ(results.size(), 1u);
    ASSERT_EQ(results[0]["count"].numberLong(), kNumDocs);
}

TEST_F(SbeExchangeTest, DegreeOfParallelismBelowTwoIsRejected) {
    auto dop = makeDopGuard(1);
    auto colls = acquireCollections(_nss, {});
    ASSERT_THROWS_CODE(buildPlanStage(makeQuerySolution(makeGatherOverScan(/*direction=*/1)),
                                      colls,
                                      /*hasRecordId=*/false,
                                      BuildPlanStageParam{}),
                       DBException,
                       ErrorCodes::UnsupportedParallelPlan);
}

TEST_F(SbeExchangeTest, NonGatherRoutingIsRejected) {
    if (!hasEnoughCores()) {
        return;
    }
    auto dop = makeDopGuard(4);
    auto colls = acquireCollections(_nss, {});
    auto root = std::make_unique<ExchangeNode>(std::make_unique<CollectionScanNode>(_nss),
                                               ExchangeRouting::broadcast());
    ASSERT_THROWS_CODE(buildPlanStage(makeQuerySolution(std::move(root)),
                                      colls,
                                      /*hasRecordId=*/false,
                                      BuildPlanStageParam{}),
                       DBException,
                       ErrorCodes::UnsupportedParallelPlan);
}

}  // namespace
}  // namespace mongo
