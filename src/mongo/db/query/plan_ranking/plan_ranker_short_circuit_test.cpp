// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/query/compiler/stats/collection_statistics_impl.h"
#include "mongo/db/query/plan_ranking/plan_ranker.h"
#include "mongo/db/query/plan_ranking/plan_ranker_reason.h"
#include "mongo/db/query/plan_ranking/plan_ranking_test_fixture.h"
#include "mongo/db/query/plan_ranking/plan_selection_strategy.h"
#include "mongo/db/query/query_planner_params.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"

#include <boost/optional/optional.hpp>

namespace mongo {
namespace {

const NamespaceString kNss = NamespaceString::createNamespaceString_forTest("test.plan_ranker");

long long readRankerCallCount() {
    BSONObjBuilder bob;
    globalMetricTreeSet()[ClusterRole::None].appendTo(bob);
    // Keep the root document alive: the elements below point into its buffer, so reading from a
    // temporary here would be a use-after-free.
    const BSONObj root = bob.obj();
    return root["metrics"]["query"]["planRanker"]["count"].numberLong();
}

// Exercises 'PlanRanker::rankPlans' directly, covering both the unified single-solution short
// circuit that decides whether a ranking strategy runs at all, and the PlanSelectionStrategy that
// the result reports. The short circuit lives entirely in 'PlanRanker::rankPlans' (see
// plan_ranker.cpp): a single solution skips ranking when CBR is unavailable, when the solution is a
// count scan, or when the query is not an explain. Otherwise the solution is ranked so that costing
// information can be displayed.
class PlanRankerTest : public plan_ranking::PlanRankingTestFixture {
public:
    PlanRankerTest() : PlanRankingTestFixture(kNss) {}

    std::shared_ptr<QueryPlannerParams> makePlannerParams(bool cbrEnabled) {
        return makePlannerParams(cbrEnabled ? QueryPlanRankerEnum::kCostBased
                                            : QueryPlanRankerEnum::kMultiPlanner);
    }

    std::shared_ptr<QueryPlannerParams> makePlannerParams(QueryPlanRankerEnum planRanker) {
        auto res = std::make_shared<QueryPlannerParams>(QueryPlannerParams::ArgsForTest{});
        res->mainCollectionInfo.indexes = indices;
        res->planRanker = planRanker;
        return res;
    }

    // Params for a CBR ranker with the CBR-only candidate plans enumerated.
    std::shared_ptr<QueryPlannerParams> makeCBROnlyParams(QueryPlanRankerEnum planRanker,
                                                          double numRecords) {
        auto res = makePlannerParams(planRanker);
        res->enumerateCBROnlyPlans = true;
        res->mainCollectionInfo.collStats =
            std::make_unique<stats::CollectionStatisticsImpl>(numRecords, kNss);
        return res;
    }

    StatusWith<PlanRankingResult> rankPlans(CanonicalQuery& cq,
                                            PlannerData plannerData,
                                            bool isClassic) {
        // Capture references before moving 'plannerData'; the QueryPlannerParams stays alive via
        // the shared_ptr and 'collections' references the externally owned accessor.
        auto* opCtx = plannerData.opCtx;
        auto& plannerParams = *plannerData.plannerParams;
        const auto& collections = plannerData.collections;
        auto yieldPolicy = plannerData.yieldPolicy;

        plan_ranking::PlanRanker planRanker;
        return planRanker.rankPlans(
            opCtx, cq, plannerParams, yieldPolicy, collections, std::move(plannerData), isClassic);
    }

    // A short circuited solution is returned untouched: no strategy ran, so there is no exec state
    // and no explain data, and the default plan strategy kSinglePlan stands.
    void assertNotRanked(const PlanRankingResult& result) {
        ASSERT_EQ(result.solutions.size(), 1);
        ASSERT_FALSE(result.execState);
        ASSERT_FALSE(result.maybeExplainData.has_value());
        ASSERT_EQ(result.planSelectionStrategy, PlanSelectionStrategy::kSinglePlan);
    }
};

// Multiple candidate solutions are never short circuited; the strategy must run. With CBR disabled
// the multiplanning strategy does not rank, it hands every solution downstream for later runtime
// multiplanning, and reports itself as the strategy that will pick the winner.
TEST_F(PlanRankerTest, MultipleSolutionsAreRanked) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << 4 << "b" << 4));
    plannerData.plannerParams = makePlannerParams(/* cbrEnabled */ false);

    auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ true);
    ASSERT_OK(status.getStatus());
    ASSERT_EQ(status.getValue().solutions.size(), 2);
    ASSERT_FALSE(status.getValue().execState);
    ASSERT_EQ(status.getValue().planSelectionStrategy, PlanSelectionStrategy::kMultiPlanner);
}

// A single solution skips ranking when CBR is disabled: no costing or multiplanning is required, so
// the lone solution is returned untouched.
TEST_F(PlanRankerTest, SingleSolutionWithCbrDisabledIsNotRanked) {
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << 42 << "b" << 7));
    plannerData.plannerParams = makePlannerParams(/* cbrEnabled */ false);

    auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ true);
    ASSERT_OK(status.getStatus());
    assertNotRanked(status.getValue());
}

// canUseCBR also requires the classic engine. A single solution destined for SBE skips ranking even
// when cbrEnabled is set, because CBR fallback strategies only run with classic.
TEST_F(PlanRankerTest, SingleSolutionForSbeIsNotRanked) {
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << 42 << "b" << 7));
    plannerData.plannerParams = makePlannerParams(/* cbrEnabled */ true);

    auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ false);
    ASSERT_OK(status.getStatus());
    assertNotRanked(status.getValue());
}

// With CBR available but the query not being an explain, a single solution skips ranking: there is
// nothing to rank against and the costing information would never be displayed.
TEST_F(PlanRankerTest, SingleSolutionWithoutExplainIsNotRanked) {
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << 42 << "b" << 7));
    cq->getExpCtx()->setExplain(boost::none);
    plannerData.plannerParams = makePlannerParams(/* cbrEnabled */ true);

    auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ true);
    ASSERT_OK(status.getStatus());
    assertNotRanked(status.getValue());
}

// With CBR available and the query being an explain, a single non-count solution is ranked so that
// the explain output can carry costing information. Under a costing strategy (here heuristic CE),
// the lone solution is costed and the resulting estimates are surfaced in the explain data.
TEST_F(PlanRankerTest, SingleSolutionWithExplainIsCosted) {
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    unittest::ServerParameterGuard planRankerGuard{"internalQueryPlanRanker", "costBased"};
    unittest::ServerParameterGuard ceModeGuard{"internalQueryCBRCEMode", "heuristicCE"};

    // The fixture sets explain to kQueryPlanner by default.
    auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << 42 << "b" << 7));
    plannerData.plannerParams = makePlannerParams(/* cbrEnabled */ true);
    plannerData.plannerParams->mainCollectionInfo.collStats =
        std::make_unique<stats::CollectionStatisticsImpl>(static_cast<double>(10), kNss);

    auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ true);
    ASSERT_OK(status.getStatus());
    ASSERT_EQ(status.getValue().solutions.size(), 1);
    // The strategy ran rather than being short circuited, so it produced costing estimates.
    ASSERT_TRUE(status.getValue().maybeExplainData.has_value());
    ASSERT_FALSE(status.getValue().maybeExplainData->estimates.empty());
    // A sole candidate must report kSinglePlan even when CBR costed it for the explain.
    ASSERT_EQ(status.getValue().planSelectionStrategy, PlanSelectionStrategy::kSinglePlan);
}

// When CBR cannot estimate every plan (here because returnKey introduces an inestimable RETURN_KEY
// node in each candidate) it returns all the solutions to be ranked downstream by the
// multi-planner. The plan strategy result must report kMultiPlanner.
TEST_F(PlanRankerTest, InestimableReturnKeyRecordsMultiPlanner) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    unittest::ServerParameterGuard planRankerGuard{"internalQueryPlanRanker", "costBased"};
    unittest::ServerParameterGuard ceModeGuard{"internalQueryCBRCEMode", "heuristicCE"};

    // 'a > 0' and 'b > 0' give two competing index scans, each wrapped in a RETURN_KEY node.
    auto [cq, plannerData] =
        createCQAndPlannerData(colls, BSON("a" << GT << 0 << "b" << GT << 0), [](auto& findCmd) {
            findCmd.setReturnKey(true);
        });
    plannerData.plannerParams = makePlannerParams(/* cbrEnabled */ true);
    plannerData.plannerParams->mainCollectionInfo.collStats =
        std::make_unique<stats::CollectionStatisticsImpl>(static_cast<double>(10), kNss);

    auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ true);
    ASSERT_OK(status.getStatus());
    // CBR could not choose a single winner, so both solutions are handed off to the multi-planner.
    ASSERT_EQ(status.getValue().solutions.size(), 2);
    ASSERT_FALSE(status.getValue().needsWorksMeasuredForPlanCache);
    ASSERT_EQ(status.getValue().planSelectionStrategy, PlanSelectionStrategy::kMultiPlanner);
    // The inestimable-node fallback is recorded on the explain data for rankerChoice.reason.
    ASSERT_TRUE(status.getValue().maybeExplainData.has_value());
    ASSERT_TRUE(status.getValue().maybeExplainData->planRankerReason.has_value());
    ASSERT_EQ(*status.getValue().maybeExplainData->planRankerReason,
              PlanRankerReason::kCBRInestimableNode);
}

// When CBR can estimate all plans and choose a single winner, the result reports itself as
// cost-based ranked - the counterpart to the inestimable fallback above.
TEST_F(PlanRankerTest, EstimablePlansRecordCostBasedRanker) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    unittest::ServerParameterGuard planRankerGuard{"internalQueryPlanRanker", "costBased"};
    unittest::ServerParameterGuard ceModeGuard{"internalQueryCBRCEMode", "heuristicCE"};

    auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << GT << 0 << "b" << GT << 0));
    plannerData.plannerParams = makePlannerParams(/* cbrEnabled */ true);
    plannerData.plannerParams->mainCollectionInfo.collStats =
        std::make_unique<stats::CollectionStatisticsImpl>(static_cast<double>(10), kNss);

    auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ true);
    ASSERT_OK(status.getStatus());
    ASSERT_EQ(status.getValue().solutions.size(), 1);
    ASSERT_TRUE(status.getValue().needsWorksMeasuredForPlanCache);
    ASSERT_EQ(status.getValue().planSelectionStrategy, PlanSelectionStrategy::kCostBasedRanker);
    // Strict CBR (planRanker == kCostBased) is a configuration-fixed choice: the recorded reason
    // is the config provenance, kQueryPlanRankerKnob.
    ASSERT_TRUE(status.getValue().maybeExplainData.has_value());
    ASSERT_TRUE(status.getValue().maybeExplainData->planRankerReason.has_value());
    ASSERT_EQ(*status.getValue().maybeExplainData->planRankerReason,
              PlanRankerReason::kQueryPlanRankerKnob);
}

// A sole candidate reports kSinglePlan even when CBR cannot estimate it.
TEST_F(PlanRankerTest, CostBasedRankingReportsSinglePlanForSoleInestimableCandidate) {
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    unittest::ServerParameterGuard planRankerGuard{"internalQueryPlanRanker", "costBased"};
    unittest::ServerParameterGuard ceModeGuard{"internalQueryCBRCEMode", "heuristicCE"};

    auto [cq, plannerData] = createCQAndPlannerData(
        colls, BSON("a" << GT << 0), [](auto& findCmd) { findCmd.setReturnKey(true); });
    plannerData.plannerParams = makePlannerParams(/* cbrEnabled */ true);
    plannerData.plannerParams->mainCollectionInfo.collStats =
        std::make_unique<stats::CollectionStatisticsImpl>(static_cast<double>(10), kNss);

    auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ true);
    ASSERT_OK(status.getStatus());
    auto& result = status.getValue();
    ASSERT_EQ(result.solutions.size(), 1);
    ASSERT_EQ(result.planSelectionStrategy, PlanSelectionStrategy::kSinglePlan);
    // There was no competitor and no decision to get wrong: the plan is cached through the works
    // trial like any single solution, and explain reports singlePlan, not cbrInestimableNode.
    ASSERT_TRUE(result.needsWorksMeasuredForPlanCache);
    ASSERT_TRUE(result.maybeExplainData.has_value());
    ASSERT_FALSE(result.maybeExplainData->planRankerReason.has_value());
}

TEST_F(PlanRankerTest, ShortCircuitedSingleSolutionDoesNotCountRankerCall) {
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    const long long baseCount = readRankerCallCount();

    auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << 42 << "b" << 7));
    cq->getExpCtx()->setExplain(boost::none);
    plannerData.plannerParams = makePlannerParams(/* cbrEnabled */ true);

    auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ true);
    ASSERT_OK(status.getStatus());
    assertNotRanked(status.getValue());
    ASSERT_EQ(readRankerCallCount(), baseCount);
}

// A sole costable solution is still dispatched to the strategy on the explain path so its costing
// can be shown, but no ranking decision is made and the call is not counted.
TEST_F(PlanRankerTest, SingleSolutionExplainDoesNotCountRankerCall) {
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    const long long baseCount = readRankerCallCount();

    unittest::ServerParameterGuard planRankerGuard{"internalQueryPlanRanker", "costBased"};
    unittest::ServerParameterGuard ceModeGuard{"internalQueryCBRCEMode", "heuristicCE"};

    auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << 42 << "b" << 7));
    plannerData.plannerParams = makePlannerParams(/* cbrEnabled */ true);
    plannerData.plannerParams->mainCollectionInfo.collStats =
        std::make_unique<stats::CollectionStatisticsImpl>(static_cast<double>(10), kNss);

    auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ true);
    ASSERT_OK(status.getStatus());
    ASSERT_EQ(status.getValue().solutions.size(), 1);
    ASSERT_EQ(readRankerCallCount(), baseCount);
}

TEST_F(PlanRankerTest, RankerCallCountedOncePerStrategyDispatch) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    const long long baseCount = readRankerCallCount();

    auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << 4 << "b" << 4));
    plannerData.plannerParams = makePlannerParams(/* cbrEnabled */ false);

    auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ true);
    ASSERT_OK(status.getStatus());
    ASSERT_EQ(status.getValue().solutions.size(), 2);
    ASSERT_EQ(readRankerCallCount(), baseCount + 1);
}

TEST_F(PlanRankerTest, RankerCallCountedForNonExplainQuery) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    const long long baseCount = readRankerCallCount();

    auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << 4 << "b" << 4));
    cq->getExpCtx()->setExplain(boost::none);
    plannerData.plannerParams = makePlannerParams(/* cbrEnabled */ false);

    auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ true);
    ASSERT_OK(status.getStatus());
    ASSERT_EQ(status.getValue().solutions.size(), 2);
    ASSERT_EQ(readRankerCallCount(), baseCount + 1);
}

// A lone multi-planner eligible plan plus the CBR-only collection scan is not a single-solution
// query: CBR compares them, since a one-candidate multi-planning trial could not. A selective
// predicate keeps the index plan, which is cached as any CBR-chosen plan.
TEST_F(PlanRankerTest, LoneIndexPlanIsRankedAgainstCBROnlyCollscan) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    unittest::ServerParameterGuard planRankerGuard{"internalQueryPlanRanker", "costBased"};
    // Sample every document, so that the estimates do not depend on a random draw.
    unittest::ServerParameterGuard sequentialSampling{"internalQuerySamplingBySequentialScan",
                                                      true};
    unittest::ServerParameterGuard ceModeGuard{"internalQueryCBRCEMode", "samplingCE"};

    auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << 4));
    cq->getExpCtx()->setExplain(boost::none);
    plannerData.plannerParams = makeCBROnlyParams(QueryPlanRankerEnum::kCostBased, 10);

    auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ true);
    ASSERT_OK(status.getStatus());
    auto& result = status.getValue();
    ASSERT_EQ(result.solutions.size(), 1);
    ASSERT_FALSE(result.solutions[0]->cbrOnly);
    ASSERT_TRUE(result.solutions[0]->hasNode(STAGE_IXSCAN));
    ASSERT_TRUE(result.needsWorksMeasuredForPlanCache);
    ASSERT_EQ(result.planSelectionStrategy, PlanSelectionStrategy::kCostBasedRanker);
    ASSERT_FALSE(result.execState);
}

// Explain follows the same path and reports the rejected CBR-only collection scan with estimates
// for both plans, so it shows the plan the query runs.
TEST_F(PlanRankerTest, LoneIndexPlanExplainReportsRejectedCBROnlyCollscan) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    unittest::ServerParameterGuard planRankerGuard{"internalQueryPlanRanker", "costBased"};
    // Sample every document, so that the estimates do not depend on a random draw.
    unittest::ServerParameterGuard sequentialSampling{"internalQuerySamplingBySequentialScan",
                                                      true};
    unittest::ServerParameterGuard ceModeGuard{"internalQueryCBRCEMode", "samplingCE"};

    // The fixture sets explain to kQueryPlanner by default.
    auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << 4));
    plannerData.plannerParams = makeCBROnlyParams(QueryPlanRankerEnum::kCostBased, 10);

    auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ true);
    ASSERT_OK(status.getStatus());
    auto& result = status.getValue();
    ASSERT_EQ(result.solutions.size(), 1);
    ASSERT_FALSE(result.solutions[0]->cbrOnly);
    ASSERT_EQ(result.planSelectionStrategy, PlanSelectionStrategy::kCostBasedRanker);
    ASSERT_TRUE(result.maybeExplainData.has_value());
    const auto& explainData = *result.maybeExplainData;
    ASSERT_EQ(explainData.planRankerReason, PlanRankerReason::kQueryPlanRankerKnob);
    ASSERT_EQ(explainData.rejectedPlansWithStages.size(), 1);
    const auto& rejected = explainData.rejectedPlansWithStages[0];
    ASSERT_TRUE(rejected.solution->cbrOnly);
    ASSERT_EQ(rejected.solution->root()->getType(), STAGE_COLLSCAN);
    ASSERT_EQ(rejected.planStage, nullptr);
    ASSERT_EQ(explainData.estimates.count(result.solutions[0]->root()), 1);
    ASSERT_EQ(explainData.estimates.count(rejected.solution->root()), 1);
}

// An unselective lone index plan loses to the CBR-only collection scan. The collection scan is
// never written to the plan cache (and never multiplanned to measure its works), so the query is
// ranked again on its next execution.
TEST_F(PlanRankerTest, CBROnlyCollscanBeatingLoneIndexPlanIsNotCached) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    insertNDocuments(100);
    auto colls = getCollsAccessor();

    unittest::ServerParameterGuard planRankerGuard{"internalQueryPlanRanker", "costBased"};
    // Sample every document, so that the estimates do not depend on a random draw.
    unittest::ServerParameterGuard sequentialSampling{"internalQuerySamplingBySequentialScan",
                                                      true};
    unittest::ServerParameterGuard ceModeGuard{"internalQueryCBRCEMode", "samplingCE"};

    auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << GT << 0));
    plannerData.plannerParams = makeCBROnlyParams(QueryPlanRankerEnum::kCostBased, 100);

    auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ true);
    ASSERT_OK(status.getStatus());
    auto& result = status.getValue();
    ASSERT_EQ(result.solutions.size(), 1);
    ASSERT_TRUE(result.solutions[0]->cbrOnly);
    ASSERT_EQ(result.solutions[0]->root()->getType(), STAGE_COLLSCAN);
    ASSERT_FALSE(result.needsWorksMeasuredForPlanCache);
    ASSERT_EQ(result.planSelectionStrategy, PlanSelectionStrategy::kCostBasedRanker);
    ASSERT_FALSE(result.execState);
    ASSERT_TRUE(result.maybeExplainData.has_value());
    ASSERT_EQ(result.maybeExplainData->rejectedPlansWithStages.size(), 1);
    ASSERT_FALSE(result.maybeExplainData->rejectedPlansWithStages[0].solution->cbrOnly);
}

// Under the mixed strategies a lone multi-planner eligible plan is also sent straight to CBR: the
// multi-planner never runs (there is no execution state), and the bypassed strategy's reason is
// recorded by the ranker.
TEST_F(PlanRankerTest, LoneIndexPlanBypassesMixedStrategies) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    unittest::ServerParameterGuard planRankerGuard{"internalQueryPlanRanker", "mixed"};
    // Sample every document, so that the estimates do not depend on a random draw.
    unittest::ServerParameterGuard sequentialSampling{"internalQuerySamplingBySequentialScan",
                                                      true};
    unittest::ServerParameterGuard ceModeGuard{"internalQueryCBRCEMode", "samplingCE"};

    for (auto strategyName : {"NoMultiplanningResults", "EstimateRankingEffort"}) {
        unittest::ServerParameterGuard strategyGuard{"internalQueryMixedPlanRankingStrategy",
                                                     strategyName};

        auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << 4));
        plannerData.plannerParams = makeCBROnlyParams(QueryPlanRankerEnum::kMixed, 10);

        auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ true);
        ASSERT_OK(status.getStatus()) << strategyName;
        auto& result = status.getValue();
        ASSERT_EQ(result.solutions.size(), 1) << strategyName;
        ASSERT_FALSE(result.solutions[0]->cbrOnly) << strategyName;
        ASSERT_TRUE(result.needsWorksMeasuredForPlanCache) << strategyName;
        ASSERT_EQ(result.planSelectionStrategy, PlanSelectionStrategy::kCostBasedRanker)
            << strategyName;
        ASSERT_FALSE(result.execState) << strategyName;
        ASSERT_TRUE(result.maybeExplainData.has_value()) << strategyName;
        ASSERT_EQ(result.maybeExplainData->planRankerReason, PlanRankerReason::kOnlyCbrCanRank)
            << strategyName;
        ASSERT_EQ(result.maybeExplainData->rejectedPlansWithStages.size(), 1) << strategyName;
        ASSERT_TRUE(result.maybeExplainData->rejectedPlansWithStages[0].solution->cbrOnly)
            << strategyName;
    }
}

// When CBR cannot estimate the lone multi-planner eligible plan (here: no sampled document matches,
// so the index scan has a zero estimate), that plan runs without a CBR decision: it is not
// multiplanned, reported as a single plan with the inestimable reason, and not cached. The CBR-only
// collection scan is rejected.
TEST_F(PlanRankerTest, InestimableLoneIndexPlanRunsWithoutCBRDecision) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    unittest::ServerParameterGuard ceModeGuard{"internalQueryCBRCEMode", "samplingCE"};

    for (auto [rankerName, planRanker] : {std::pair{"costBased", QueryPlanRankerEnum::kCostBased},
                                          std::pair{"mixed", QueryPlanRankerEnum::kMixed}}) {
        unittest::ServerParameterGuard planRankerGuard{"internalQueryPlanRanker", rankerName};

        auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << 100));
        plannerData.plannerParams = makeCBROnlyParams(planRanker, 10);

        auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ true);
        ASSERT_OK(status.getStatus()) << rankerName;
        auto& result = status.getValue();
        ASSERT_EQ(result.solutions.size(), 1) << rankerName;
        ASSERT_FALSE(result.solutions[0]->cbrOnly) << rankerName;
        ASSERT_TRUE(result.solutions[0]->hasNode(STAGE_IXSCAN)) << rankerName;
        ASSERT_FALSE(result.needsWorksMeasuredForPlanCache) << rankerName;
        ASSERT_EQ(result.planSelectionStrategy, PlanSelectionStrategy::kSinglePlan) << rankerName;
        ASSERT_FALSE(result.execState) << rankerName;
        ASSERT_TRUE(result.maybeExplainData.has_value()) << rankerName;
        ASSERT_EQ(result.maybeExplainData->planRankerReason, PlanRankerReason::kCBRInestimableNode)
            << rankerName;
        ASSERT_EQ(result.maybeExplainData->rejectedPlansWithStages.size(), 1) << rankerName;
        ASSERT_TRUE(result.maybeExplainData->rejectedPlansWithStages[0].solution->cbrOnly)
            << rankerName;
    }
}

// With two or more multi-planner eligible plans, the mixed strategies multiplan exactly those: the
// CBR-only collection scan is removed before the multi-planner runs. Here the trial finds results,
// so the multi-planner decides and the collection scan is never seen.
TEST_F(PlanRankerTest, MixedStrategiesMultiplanOnlyMPEligiblePlans) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    unittest::ServerParameterGuard planRankerGuard{"internalQueryPlanRanker", "mixed"};
    unittest::ServerParameterGuard ceModeGuard{"internalQueryCBRCEMode", "samplingCE"};

    for (auto strategyName : {"NoMultiplanningResults", "EstimateRankingEffort"}) {
        unittest::ServerParameterGuard strategyGuard{"internalQueryMixedPlanRankingStrategy",
                                                     strategyName};

        auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << 4 << "b" << 4));
        plannerData.plannerParams = makeCBROnlyParams(QueryPlanRankerEnum::kMixed, 10);

        auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ true);
        ASSERT_OK(status.getStatus()) << strategyName;
        auto& result = status.getValue();
        // The winner is owned by the multi-planner's execution state.
        ASSERT_EQ(result.solutions.size(), 1) << strategyName;
        ASSERT_EQ(result.planSelectionStrategy, PlanSelectionStrategy::kMultiPlanner)
            << strategyName;
        ASSERT_TRUE(result.execState) << strategyName;
        ASSERT_TRUE(result.maybeExplainData.has_value()) << strategyName;
        // One rejected index plan; had the collection scan reached the multi-planner there would
        // be two.
        ASSERT_EQ(result.maybeExplainData->rejectedPlansWithStages.size(), 1) << strategyName;
        ASSERT_FALSE(result.maybeExplainData->rejectedPlansWithStages[0].solution->cbrOnly)
            << strategyName;
    }
}

// Under the strict cost-based ranker, CBR ranks the CBR-only collection scan together with the
// regular plans.
TEST_F(PlanRankerTest, CostBasedRankerConsidersCBROnlyCollscan) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    unittest::ServerParameterGuard planRankerGuard{"internalQueryPlanRanker", "costBased"};
    unittest::ServerParameterGuard ceModeGuard{"internalQueryCBRCEMode", "heuristicCE"};

    // The fixture sets explain to kQueryPlanner by default, so rejected plans are reported.
    auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << GT << 0 << "b" << GT << 0));
    plannerData.plannerParams = makePlannerParams(/* cbrEnabled */ true);
    plannerData.plannerParams->enumerateCBROnlyPlans = true;
    plannerData.plannerParams->mainCollectionInfo.collStats =
        std::make_unique<stats::CollectionStatisticsImpl>(static_cast<double>(10), kNss);

    auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ true);
    ASSERT_OK(status.getStatus());
    auto& result = status.getValue();
    ASSERT_EQ(result.solutions.size(), 1);
    // Only an index plan winner is cached; a CBR-only collection scan never is.
    ASSERT_EQ(result.needsWorksMeasuredForPlanCache, !result.solutions[0]->cbrOnly);
    ASSERT_EQ(result.planSelectionStrategy, PlanSelectionStrategy::kCostBasedRanker);

    // All three plans were costed: the winner plus two rejected plans, one of them being the
    // collection scan unless the collection scan won.
    ASSERT_TRUE(result.maybeExplainData.has_value());
    const auto& rejected = result.maybeExplainData->rejectedPlansWithStages;
    ASSERT_EQ(rejected.size(), 2);
    size_t numCollscans = result.solutions[0]->root()->getType() == STAGE_COLLSCAN ? 1 : 0;
    for (const auto& rejectedPlan : rejected) {
        if (rejectedPlan.solution->root()->getType() == STAGE_COLLSCAN) {
            ++numCollscans;
            ASSERT_TRUE(rejectedPlan.solution->cbrOnly);
        }
    }
    ASSERT_EQ(numCollscans, 1);
}

// When CBR cannot estimate every plan, the plans handed to the multi-planner exclude the CBR-only
// collection scan.
TEST_F(PlanRankerTest, InestimableFallbackExcludesCBROnlyCollscan) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    unittest::ServerParameterGuard planRankerGuard{"internalQueryPlanRanker", "costBased"};
    unittest::ServerParameterGuard ceModeGuard{"internalQueryCBRCEMode", "heuristicCE"};

    // returnKey makes every candidate inestimable.
    auto [cq, plannerData] =
        createCQAndPlannerData(colls, BSON("a" << GT << 0 << "b" << GT << 0), [](auto& findCmd) {
            findCmd.setReturnKey(true);
        });
    plannerData.plannerParams = makePlannerParams(/* cbrEnabled */ true);
    plannerData.plannerParams->enumerateCBROnlyPlans = true;
    plannerData.plannerParams->mainCollectionInfo.collStats =
        std::make_unique<stats::CollectionStatisticsImpl>(static_cast<double>(10), kNss);

    auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ true);
    ASSERT_OK(status.getStatus());
    auto& result = status.getValue();
    ASSERT_EQ(result.planSelectionStrategy, PlanSelectionStrategy::kMultiPlanner);
    ASSERT_EQ(result.solutions.size(), 2);
    for (const auto& soln : result.solutions) {
        ASSERT_FALSE(soln->cbrOnly);
    }
    ASSERT_TRUE(result.maybeExplainData.has_value());
    const auto& rejected = result.maybeExplainData->rejectedPlansWithStages;
    ASSERT_EQ(rejected.size(), 1);
    ASSERT_TRUE(rejected[0].solution->cbrOnly);
}

// When sampling estimates that an index scan reads zero keys (ZeroCEEstimate), CBR hands that plan
// and its best estimated plan to the multi-planner. If the best estimated plan is the CBR-only
// collection scan, it is rejected and the best multi-planner eligible plan is handed over instead.
TEST_F(PlanRankerTest, ZeroCEFallbackReplacesCheapestCBROnlyCollscan) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    unittest::ServerParameterGuard planRankerGuard{"internalQueryPlanRanker", "costBased"};
    unittest::ServerParameterGuard ceModeGuard{"internalQueryCBRCEMode", "samplingCE"};

    auto makeParams = [&] {
        auto params = makePlannerParams(/* cbrEnabled */ true);
        params->enumerateCBROnlyPlans = true;
        params->mainCollectionInfo.collStats =
            std::make_unique<stats::CollectionStatisticsImpl>(static_cast<double>(10), kNss);
        return params;
    };

    // Control: with no zero estimate, the CBR-only collection scan is the cheapest plan, because
    // both predicates match every document.
    {
        auto [cq, plannerData] =
            createCQAndPlannerData(colls, BSON("a" << GTE << 0 << "b" << GTE << 0));
        plannerData.plannerParams = makeParams();
        auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ true);
        ASSERT_OK(status.getStatus());
        ASSERT_EQ(status.getValue().planSelectionStrategy, PlanSelectionStrategy::kCostBasedRanker);
        ASSERT_EQ(status.getValue().solutions.size(), 1);
        ASSERT_TRUE(status.getValue().solutions[0]->cbrOnly);
    }

    // No sampled document has 'a' equal to 100, so the a_1 plan is inestimable (zero CE).
    auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << 100 << "b" << GTE << 0));
    plannerData.plannerParams = makeParams();
    auto status = rankPlans(*cq, std::move(plannerData), /* isClassic */ true);
    ASSERT_OK(status.getStatus());
    auto& result = status.getValue();
    ASSERT_EQ(result.planSelectionStrategy, PlanSelectionStrategy::kMultiPlanner);

    // The multi-planner gets the b_1 plan (best eligible, first) and the zero-CE a_1 plan.
    ASSERT_EQ(result.solutions.size(), 2);
    for (const auto& soln : result.solutions) {
        ASSERT_FALSE(soln->cbrOnly);
    }
    ASSERT_TRUE(result.solutions[0]->hasNode(STAGE_IXSCAN));
    ASSERT_FALSE(result.solutions[0]->hasNode(STAGE_COLLSCAN));

    ASSERT_TRUE(result.maybeExplainData.has_value());
    const auto& rejected = result.maybeExplainData->rejectedPlansWithStages;
    ASSERT_EQ(rejected.size(), 1);
    ASSERT_TRUE(rejected[0].solution->cbrOnly);
}

}  // namespace
}  // namespace mongo
