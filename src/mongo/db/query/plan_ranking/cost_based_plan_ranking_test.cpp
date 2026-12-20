// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#include "mongo/db/query/plan_ranking/cost_based_plan_ranking.h"

#include "mongo/bson/json.h"
#include "mongo/db/curop.h"
#include "mongo/db/query/compiler/ce/sampling/sampling_estimator_impl.h"
#include "mongo/db/query/compiler/stats/collection_statistics_impl.h"
#include "mongo/db/query/plan_ranking/cbr_plan_ranking.h"
#include "mongo/db/query/plan_ranking/plan_ranker.h"
#include "mongo/db/query/plan_ranking/plan_ranker_reason.h"
#include "mongo/db/query/plan_ranking/plan_ranking_test_fixture.h"
#include "mongo/db/query/plan_ranking/plan_selection_strategy.h"
#include "mongo/db/query/query_planner.h"
#include "mongo/db/query/query_planner_params.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"

#include <boost/optional/optional.hpp>

namespace mongo {
namespace {

const NamespaceString kNss = NamespaceString::createNamespaceString_forTest("test.collection");

class CostBasedPlanRankingTest : public plan_ranking::PlanRankingTestFixture {
public:
    CostBasedPlanRankingTest() : PlanRankingTestFixture(kNss) {}

    std::shared_ptr<QueryPlannerParams> makePlannerParams(std::vector<IndexEntry> idx,
                                                          double numRecords) {
        auto res = std::make_shared<QueryPlannerParams>(QueryPlannerParams::ArgsForTest{});
        res->mainCollectionInfo.indexes = std::move(idx);
        res->mainCollectionInfo.collStats =
            std::make_unique<stats::CollectionStatisticsImpl>(numRecords, kNss);
        return res;
    }
};

StatusWith<PlanRankingResult> planAndRank(plan_ranking::PlanRankingStrategy& strategy,
                                          PlannerData& plannerData) {
    auto& query = *plannerData.cq;
    auto topLevelSampleFieldNames =
        ce::extractTopLevelFieldsFromMatchExpression(query.getPrimaryMatchExpression());
    bool hasRelevantMultikeyIndex = false;
    auto statusWithMultiPlanSolns =
        QueryPlanner::plan(query,
                           *plannerData.plannerParams,
                           &topLevelSampleFieldNames,
                           boost::optional<bool&>(hasRelevantMultikeyIndex));
    if (!statusWithMultiPlanSolns.isOK()) {
        return statusWithMultiPlanSolns.getStatus();
    }

    plan_ranking::RankingContext rctx{.solutions = std::move(statusWithMultiPlanSolns.getValue()),
                                      .topLevelSampleFieldNames =
                                          std::move(topLevelSampleFieldNames),
                                      .hasRelevantMultikeyIndex = hasRelevantMultikeyIndex};
    return strategy.rankPlans(plannerData, rctx);
}

// Regression test for SERVER-130766. internalQueryPlanEvaluationMaxResults == 1 is the smallest
// value the validator now allows. For a no-result, multi-plan query the estimation trial runs to
// completion (no plan advances, and the collection is large enough that the capped trial does not
// reach EOF), so the strategy reaches tassert 11306805 and passes it because numResultsMP (1) >
// bestPlanNumResults (0). The very low productivity then makes it choose CBR.
TEST_F(CostBasedPlanRankingTest, MaxResultsOfOneDoesNotTripFullBatchAssertion) {
    unittest::ServerParameterGuard maxResults("internalQueryPlanEvaluationMaxResults", 1);

    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(5001);  // {_id:i, a:i, b:i, c:i}
    auto colls = getCollsAccessor();

    // The 'c' predicate matches the last 1000 documents, so it is estimated as non-zero (a zero
    // estimate would make CBR fall back to multi-planning), but the candidate index scans start
    // at the low end of 'a'/'b' and so advance no result within the works budget of the
    // estimation trial.
    auto [cq, plannerData] =
        createCQAndPlannerData(colls, BSON("a" << GT << 0 << "b" << GT << 0 << "c" << GT << 4000));
    plannerData.plannerParams = makePlannerParams(indices, 5001);

    plan_ranking::CostBasedPlanRankingStrategy strategy;
    auto status = planAndRank(strategy, plannerData);
    ASSERT_OK(status.getStatus());
    ASSERT_EQ(status.getValue().solutions.size(), 1);
    // CBR picked the winner; the strategy is recorded on the result and carried by the runtime
    // planner onto the PlanExecutor's PlanExplainer, which is what surfaces it in diagnostics.
    ASSERT_EQ(status.getValue().planSelectionStrategy, PlanSelectionStrategy::kCostBasedRanker);
}

// When the strategy chooses CBR, CBR also ranks CBR-only plans, which the estimation trial never
// ran. A CBR-only winner is returned without the multi-planner's state and is never multiplanned to
// measure its works: it is not written to the plan cache.
TEST_F(CostBasedPlanRankingTest, ChoosesCBROnlyCollscanWithoutMultiplanningIt) {
    unittest::ServerParameterGuard maxResults("internalQueryPlanEvaluationMaxResults", 1);

    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(5001);  // {_id:i, a:i, b:i, c:i}
    auto colls = getCollsAccessor();

    // Same query as above: the strategy chooses CBR. Both index scans are unselective, so the
    // collection scan is the cheapest plan.
    auto [cq, plannerData] =
        createCQAndPlannerData(colls, BSON("a" << GT << 0 << "b" << GT << 0 << "c" << GT << 4000));
    plannerData.plannerParams = makePlannerParams(indices, 5001);
    plannerData.plannerParams->enumerateCBROnlyPlans = true;

    plan_ranking::CostBasedPlanRankingStrategy strategy;
    auto status = planAndRank(strategy, plannerData);
    ASSERT_OK(status.getStatus());
    auto& result = status.getValue();
    ASSERT_EQ(result.solutions.size(), 1);
    ASSERT_EQ(result.planSelectionStrategy, PlanSelectionStrategy::kCostBasedRanker);
    ASSERT_EQ(result.solutions[0]->root()->getType(), STAGE_COLLSCAN);
    ASSERT_TRUE(result.solutions[0]->cbrOnly);
    ASSERT_FALSE(result.needsWorksMeasuredForPlanCache);
    ASSERT_FALSE(result.execState);
    ASSERT_TRUE(result.maybeExplainData.has_value());
    ASSERT_EQ(result.maybeExplainData->planRankerReason, PlanRankerReason::kCbrCheaperThanMp);
}

// Same setup, but one index is selective enough for its plan to beat the collection scan. CBR
// picks the index plan, which keeps the usual CBR-chosen path: its works are measured by the caller
// and it is cached.
TEST_F(CostBasedPlanRankingTest, ChoosesIndexPlanOverCBROnlyCollscan) {
    unittest::ServerParameterGuard maxResults("internalQueryPlanEvaluationMaxResults", 1);
    // Keep the trials short so that the selective b_1 scan does not reach EOF (an early exit would
    // let the multi-planner decide without CBR), and sample the whole (small) collection so that
    // the estimates are exact.
    unittest::ServerParameterGuard evaluationWorks("internalQueryPlanEvaluationWorks", 10);
    unittest::ServerParameterGuard evaluationCollFraction("internalQueryPlanEvaluationCollFraction",
                                                          0.0);
    unittest::ServerParameterGuard sequentialSampling("internalQuerySamplingBySequentialScan",
                                                      true);

    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(300);  // {_id:i, a:i, b:i, c:i}
    auto colls = getCollsAccessor();

    // No document matches 'c', so neither index scan advances a result within the estimation trial
    // and the strategy chooses CBR. The b_1 plan reads under a tenth of the index, far less than a
    // collection scan.
    auto [cq, plannerData] =
        createCQAndPlannerData(colls, BSON("a" << GT << 0 << "b" << GT << 275 << "c" << -1));
    plannerData.plannerParams = makePlannerParams(indices, 300);
    plannerData.plannerParams->enumerateCBROnlyPlans = true;

    plan_ranking::CostBasedPlanRankingStrategy strategy;
    auto status = planAndRank(strategy, plannerData);
    ASSERT_OK(status.getStatus());
    auto& result = status.getValue();
    ASSERT_EQ(result.solutions.size(), 1);
    ASSERT_EQ(result.planSelectionStrategy, PlanSelectionStrategy::kCostBasedRanker);
    ASSERT_TRUE(result.solutions[0]->hasNode(STAGE_IXSCAN));
    ASSERT_FALSE(result.solutions[0]->cbrOnly);
    ASSERT_TRUE(result.needsWorksMeasuredForPlanCache);
    ASSERT_FALSE(result.execState);
    ASSERT_TRUE(result.maybeExplainData.has_value());
    ASSERT_EQ(result.maybeExplainData->planRankerReason, PlanRankerReason::kCbrCheaperThanMp);
    // CBR rejected the other index plan and the collection scan.
    const auto& rejected = result.maybeExplainData->rejectedPlansWithStages;
    ASSERT_EQ(rejected.size(), 2);
    size_t numCollscans = 0;
    for (const auto& rejectedPlan : rejected) {
        if (rejectedPlan.solution->root()->getType() == STAGE_COLLSCAN) {
            ++numCollscans;
            ASSERT_TRUE(rejectedPlan.solution->cbrOnly);
        } else {
            ASSERT_FALSE(rejectedPlan.solution->cbrOnly);
        }
    }
    ASSERT_EQ(numCollscans, 1);
}

TEST_F(CostBasedPlanRankingTest, MaxResultsOfOneEarlyExitsWhenBatchFilled) {
    unittest::ServerParameterGuard maxResults("internalQueryPlanEvaluationMaxResults", 1);

    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(5001);  // {_id:i, a:i, b:i, c:i}
    auto colls = getCollsAccessor();

    // Matches i in [1, 5000], so a candidate plan advances to 1 result (== maxResults), filling a
    // full batch and triggering early-exit.
    auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << GT << 0 << "b" << GT << 0));
    plannerData.plannerParams = makePlannerParams(indices, 5001);

    plan_ranking::CostBasedPlanRankingStrategy strategy;
    auto status = planAndRank(strategy, plannerData);
    ASSERT_OK(status.getStatus());
    ASSERT_EQ(status.getValue().solutions.size(), 1);
    // The multi-planner picked the winner, so the strategy must be recorded on the result.
    ASSERT_EQ(status.getValue().planSelectionStrategy, PlanSelectionStrategy::kMultiPlanner);
}

TEST_F(CostBasedPlanRankingTest, SoleCandidateWithZeroIxscanEstimateIsReportedAsSinglePlan) {
    unittest::ServerParameterGuard maxResults("internalQueryPlanEvaluationMaxResults", 1);
    unittest::ServerParameterGuard sequentialSampling("internalQuerySamplingBySequentialScan",
                                                      true);

    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    insertNDocuments(5001);
    auto colls = getCollsAccessor();

    auto [cq, plannerData] =
        createCQAndPlannerData(colls, fromjson("{a: {$gt: 0, $mod: [5001, 5000]}}"));
    plannerData.plannerParams = makePlannerParams(indices, 5001);

    plan_ranking::CostBasedPlanRankingStrategy strategy;
    auto status = planAndRank(strategy, plannerData);
    ASSERT_OK(status.getStatus());
    ASSERT_EQ(status.getValue().solutions.size(), 1);
    ASSERT_EQ(status.getValue().planSelectionStrategy, PlanSelectionStrategy::kSinglePlan);
}

// Exercises a bug where the sampling estimator would only sample fields referenced directly by the
// MatchExpression even though it contains a predicate that needs the whole document (see
// SERVER-134526).
TEST_F(CostBasedPlanRankingTest, WholeDocumentFilterIsEstimatedOnWholeDocuments) {
    insertNDocuments(200);  // {_id:i, a:i, b:i, c:i}
    auto colls = getCollsAccessor();

    auto [cq, plannerData] = createCQAndPlannerData(
        colls, fromjson("{a: {$gte: 0}, $expr: {$eq: [{$size: {$objectToArray: '$$ROOT'}}, 4]}}"));
    plannerData.plannerParams = makePlannerParams(indices, 200);

    plan_ranking::CBRPlanRankingStrategy strategy;
    auto status = planAndRank(strategy, plannerData);
    ASSERT_OK(status.getStatus());
    const auto& result = status.getValue();
    ASSERT_EQ(result.solutions.size(), 1);

    const auto& estimates = result.maybeExplainData->estimates;
    ASSERT_EQ(200.0, estimates.at(result.solutions.front()->root())->outCE.toDouble());
}

}  // namespace
}  // namespace mongo
