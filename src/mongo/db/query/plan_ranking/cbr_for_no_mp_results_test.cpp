// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0
#include "mongo/db/query/plan_ranking/cbr_for_no_mp_results.h"

#include "mongo/db/query/compiler/ce/sampling/sampling_estimator_impl.h"
#include "mongo/db/query/compiler/stats/collection_statistics_impl.h"
#include "mongo/db/query/plan_ranking/plan_ranker.h"
#include "mongo/db/query/plan_ranking/plan_ranker_reason.h"
#include "mongo/db/query/plan_ranking/plan_ranking_test_fixture.h"
#include "mongo/db/query/plan_ranking/plan_selection_strategy.h"
#include "mongo/db/query/query_planner.h"
#include "mongo/db/query/query_planner_params.h"
#include "mongo/unittest/framework.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"

#include <boost/optional/optional.hpp>

namespace mongo {
namespace {

const NamespaceString kNss = NamespaceString::createNamespaceString_forTest("test.collection");

class CBRForNoMPResultsStrategySpy : public plan_ranking::CBRForNoMPResultsStrategy {
public:
    boost::optional<classic_runtime_planner::MultiPlanner>& getMultiPlanner() {
        return _multiPlanner;
    }
};

class CBRForNoMPResultsTest : public plan_ranking::PlanRankingTestFixture {
public:
    CBRForNoMPResultsTest() : PlanRankingTestFixture(kNss) {}

    struct ParamsHelper {
        std::vector<IndexEntry> indices = {};
        std::unique_ptr<stats::CollectionStatistics> collStats = nullptr;
        size_t options = 0;
        bool enumerateCBROnlyPlans = false;
    };

    auto makePlannerParams(ParamsHelper params) {
        auto res = std::make_shared<QueryPlannerParams>(QueryPlannerParams::ArgsForTest{});
        res->mainCollectionInfo.indexes = params.indices;
        res->mainCollectionInfo.collStats = std::move(params.collStats);
        res->mainCollectionInfo.options = params.options;
        res->enumerateCBROnlyPlans = params.enumerateCBROnlyPlans;
        return res;
    }
};

StatusWith<PlanRankingResult> planAndRank(plan_ranking::PlanRankingStrategy& strategy,
                                          PlannerData& plannerData) {
    auto& query = *plannerData.cq;
    const auto& plannerParams = *plannerData.plannerParams;

    auto topLevelSampleFieldNames =
        ce::extractTopLevelFieldsFromMatchExpression(query.getPrimaryMatchExpression());
    bool hasRelevantMultikeyIndex = false;
    auto statusWithMultiPlanSolns =
        QueryPlanner::plan(query,
                           plannerParams,
                           &topLevelSampleFieldNames,
                           boost::optional<bool&>(hasRelevantMultikeyIndex));
    if (!statusWithMultiPlanSolns.isOK()) {
        return statusWithMultiPlanSolns.getStatus().withContext(
            str::stream() << "error processing query: " << query.toStringForErrorMsg()
                          << " planner returned error");
    }
    auto solutions = std::move(statusWithMultiPlanSolns.getValue());

    plan_ranking::RankingContext rctx{.solutions = std::move(solutions),
                                      .topLevelSampleFieldNames =
                                          std::move(topLevelSampleFieldNames),
                                      .hasRelevantMultikeyIndex = hasRelevantMultikeyIndex};
    return strategy.rankPlans(plannerData, rctx);
}

TEST_F(CBRForNoMPResultsTest, SingleSolutionDoesNotUseMultiPlanner) {
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << 42 << "b" << 7));

    plannerData.plannerParams = makePlannerParams({.indices = indices});
    CBRForNoMPResultsStrategySpy strategy;
    auto status = planAndRank(strategy, plannerData);
    ASSERT_OK(status.getStatus());
    ASSERT_EQ(status.getValue().solutions.size(), 1);
    ASSERT_FALSE(status.getValue().maybeExplainData.has_value());
    ASSERT_FALSE(strategy.getMultiPlanner());
    ASSERT_EQ(status.getValue().needsWorksMeasuredForPlanCache, false);

    ASSERT_FALSE(status.getValue().execState);
}

TEST_F(CBRForNoMPResultsTest, QueryPlannerFailsReturnsError) {
    auto colls = getCollsAccessor();
    // Create a query that won't have any index plans since we haven't created any indexes.
    auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << 42));

    // Set options to forbid table scan. Since there are no available indexes, planning will fail.
    plannerData.plannerParams =
        makePlannerParams({.indices = indices, .options = QueryPlannerParams::NO_TABLE_SCAN});

    CBRForNoMPResultsStrategySpy strategy;
    auto status = planAndRank(strategy, plannerData);

    ASSERT_NOT_OK(status.getStatus());
    ASSERT_EQ(status.getStatus().code(), ErrorCodes::NoQueryExecutionPlans);
}

TEST_F(CBRForNoMPResultsTest, EOFMultiPlannerMakesADecisionWithoutCBR) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << 4 << "b" << 4));

    plannerData.plannerParams = makePlannerParams({.indices = indices});
    CBRForNoMPResultsStrategySpy strategy;
    auto status = planAndRank(strategy, plannerData);
    ASSERT_OK(status.getStatus());
    ASSERT_EQ(status.getValue().solutions.size(), 1);
    ASSERT_TRUE(status.getValue().maybeExplainData.has_value());
    auto& explainData = status.getValue().maybeExplainData.value();
    ASSERT_EQ(explainData.rejectedPlansWithStages.size(), 1);
    ASSERT_EQ(explainData.estimates.size(), 0);
    ASSERT_FALSE(explainData.rejectedPlansWithStages[0].solution == nullptr);
    auto rejectedPlanStats = explainData.rejectedPlansWithStages[0].planStage->getStats();
    ASSERT_EQ(rejectedPlanStats->common.works, 2);
    ASSERT_EQ(rejectedPlanStats->common.advanced, 1);
    ASSERT_TRUE(strategy.getMultiPlanner().has_value());
    auto stats = strategy.getMultiPlanner()->getSpecificStats();
    ASSERT_TRUE(stats->earlyExit);
    ASSERT_EQ(stats->numResultsFound, 2);  // One result per plan
    ASSERT_EQ(stats->numCandidatePlans, 2);
    ASSERT_EQ(stats->totalWorks, 4);  // 2 works per plan (seek + advance)
    ASSERT_EQ(status.getValue().needsWorksMeasuredForPlanCache, false);

    ASSERT_TRUE(status.getValue().execState);
    // Assert that we recorded that the multi-planner picked the winner.
    ASSERT_EQ(status.getValue().planSelectionStrategy, PlanSelectionStrategy::kMultiPlanner);
}

TEST_F(CBRForNoMPResultsTest, BatchFilledMultiPlannerMakesADecisionWithoutCBR) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(200);
    auto colls = getCollsAccessor();

    auto [cq, plannerData] =
        createCQAndPlannerData(colls, BSON("a" << GT << 1 << "b" << LT << 200));

    plannerData.plannerParams = makePlannerParams({.indices = indices});
    CBRForNoMPResultsStrategySpy strategy;
    auto status = planAndRank(strategy, plannerData);
    ASSERT_OK(status.getStatus());
    ASSERT_EQ(status.getValue().solutions.size(), 1);
    auto& explainData = status.getValue().maybeExplainData.value();
    ASSERT_EQ(explainData.rejectedPlansWithStages.size(), 1);
    ASSERT_EQ(explainData.estimates.size(), 0);
    ASSERT_EQ(explainData.rejectedPlansWithStages.size(), 1);
    ASSERT_FALSE(explainData.rejectedPlansWithStages[0].solution == nullptr);
    auto rejectedPlanStats = explainData.rejectedPlansWithStages[0].planStage->getStats();
    ASSERT_EQ(rejectedPlanStats->common.works, 101);
    ASSERT_EQ(rejectedPlanStats->common.advanced, 99);
    ASSERT_TRUE(strategy.getMultiPlanner().has_value());
    auto stats = strategy.getMultiPlanner()->getSpecificStats();
    ASSERT_TRUE(stats->earlyExit);
    ASSERT_EQ(stats->numResultsFound, 200);  // Batch filled during trials
    ASSERT_EQ(stats->numCandidatePlans, 2);
    ASSERT_EQ(stats->totalWorks, 202);  // 2 * 101 works in each plan
    ASSERT_EQ(status.getValue().needsWorksMeasuredForPlanCache, false);

    ASSERT_TRUE(status.getValue().execState);
    // Assert that we recorded that the multi-planner picked the winner.
    ASSERT_EQ(status.getValue().planSelectionStrategy, PlanSelectionStrategy::kMultiPlanner);
}

TEST_F(CBRForNoMPResultsTest, LittleResultsMultiPlannerMakesADecisionWithoutCBR) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(10001);
    auto colls = getCollsAccessor();

    auto [cq, plannerData] =
        createCQAndPlannerData(colls, BSON("a" << GT << 0 << "b" << GT << 0 << "c" << 10));

    plannerData.plannerParams = makePlannerParams({.indices = indices});
    CBRForNoMPResultsStrategySpy strategy;
    auto status = planAndRank(strategy, plannerData);
    ASSERT_OK(status.getStatus());
    ASSERT_EQ(status.getValue().solutions.size(), 1);
    auto& explainData = status.getValue().maybeExplainData.value();
    ASSERT_EQ(explainData.estimates.size(), 0);
    ASSERT_EQ(explainData.rejectedPlansWithStages.size(), 1);
    ASSERT_FALSE(explainData.rejectedPlansWithStages[0].solution == nullptr);
    auto rejectedPlanStats = explainData.rejectedPlansWithStages[0].planStage->getStats();
    ASSERT_EQ(rejectedPlanStats->common.works, 10000);
    ASSERT_EQ(rejectedPlanStats->common.advanced, 1);
    ASSERT_TRUE(strategy.getMultiPlanner().has_value());
    auto stats = strategy.getMultiPlanner()->getSpecificStats();
    ASSERT_FALSE(stats->earlyExit);
    ASSERT_EQ(stats->numResultsFound, 2);  // One per plan
    ASSERT_EQ(stats->numCandidatePlans, 2);
    ASSERT_EQ(stats->totalWorks, 20000);  // Each plan exhausted all credits (10k)
    ASSERT_EQ(status.getValue().needsWorksMeasuredForPlanCache, false);

    ASSERT_TRUE(status.getValue().execState);
}

TEST_F(CBRForNoMPResultsTest, NoResultsMultiPlannerUsesCBR) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(5001);
    auto colls = getCollsAccessor();

    auto [cq, plannerData] =
        createCQAndPlannerData(colls, BSON("a" << GT << 0 << "b" << GT << 0 << "c" << -1));
    cq->getExpCtx()->setExplain(ExplainOptions::Verbosity::kExecAllPlans);

    plannerData.plannerParams =
        makePlannerParams({.indices = indices,
                           .collStats = std::make_unique<stats::CollectionStatisticsImpl>(
                               static_cast<double>(5001), kNss)});

    CBRForNoMPResultsStrategySpy strategy;
    auto status = planAndRank(strategy, plannerData);
    ASSERT_OK(status.getStatus());
    ASSERT_EQ(status.getValue().solutions.size(), 1);
    auto& explainData = status.getValue().maybeExplainData.value();
    // The plan rejected from CBR is in rejectedPlansWithStages
    ASSERT_EQ(explainData.rejectedPlansWithStages.size(), 1);
    // Original CBR estimates (2 plans x 2 nodes) plus remapped MP entries for the winning plan.
    ASSERT_EQ(explainData.estimates.size(), 6);
    for (const auto& rejectedPlan : explainData.rejectedPlansWithStages) {
        ASSERT_FALSE(rejectedPlan.solution == nullptr);
        ASSERT_EQ(rejectedPlan.planStage, nullptr);  // Not rejected by the multi-planner
    }
    ASSERT_TRUE(strategy.getMultiPlanner());
    auto stats = strategy.getMultiPlanner()->getSpecificStats();
    ASSERT_TRUE(stats->earlyExit);
    ASSERT_EQ(stats->numResultsFound, 0);
    ASSERT_EQ(stats->numCandidatePlans, 2);
    ASSERT_EQ(stats->totalWorks, 10001);
    ASSERT_EQ(status.getValue().needsWorksMeasuredForPlanCache, true);

    ASSERT_TRUE(status.getValue().execState);
    auto mp = dynamic_cast<MultiPlanStage*>(
        status.getValue().execState->peekExecState<ClassicExecState>()->root.get());
    ASSERT_TRUE(mp);
    ASSERT_EQ(mp->getStats()->children.size(), 2);  // One winning and one rejected plan
}

TEST_F(CBRForNoMPResultsTest, NoResultsMultiPlannerUsesCBRWithoutExplain) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(5001);
    auto colls = getCollsAccessor();

    auto [cq, plannerData] =
        createCQAndPlannerData(colls, BSON("a" << GT << 0 << "b" << GT << 0 << "c" << -1));
    cq->getExpCtx()->setExplain(boost::none);
    // Verify that remapping and explain data collection are skipped for non-explain queries.

    plannerData.plannerParams =
        makePlannerParams({.indices = indices,
                           .collStats = std::make_unique<stats::CollectionStatisticsImpl>(
                               static_cast<double>(5001), kNss)});

    CBRForNoMPResultsStrategySpy strategy;
    auto status = planAndRank(strategy, plannerData);
    ASSERT_OK(status.getStatus());
    ASSERT_EQ(status.getValue().solutions.size(), 1);
    // CBR always populates estimates, but without explain the remapping and
    // planStageQsnMap are skipped.
    ASSERT_TRUE(status.getValue().maybeExplainData.has_value());
    auto& explainData = status.getValue().maybeExplainData.value();
    // Only the accepted plan's nodes (ixscan + fetch) remain. Without explain the rejected
    // solutions are destroyed as soon as ranking returns, so their entries are dropped while
    // every node is still alive rather than left behind as dangling keys.
    ASSERT_EQ(explainData.estimates.size(), 2);
    ASSERT_TRUE(explainData.planStageQsnMap.empty());

    ASSERT_TRUE(status.getValue().execState);
    auto mp = dynamic_cast<MultiPlanStage*>(
        status.getValue().execState->peekExecState<ClassicExecState>()->root.get());
    ASSERT_TRUE(mp);
}

// When the multi-planner finds no results and CBR picks the CBR-only collection scan, there is no
// trial to reuse (the scan was not a multi-planner candidate) and the winner skips the
// one-candidate works trial that would create its plan cache entry: a CBR-chosen collection scan is
// not cached (see QueryPlanner::planWithCostBasedRanking).
TEST_F(CBRForNoMPResultsTest, NoResultsMultiPlannerUsesCBRChoosingCBROnlyCollscan) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(5001);
    auto colls = getCollsAccessor();

    // Both index scans are unselective, so the collection scan is the cheapest plan.
    auto [cq, plannerData] =
        createCQAndPlannerData(colls, BSON("a" << GT << 0 << "b" << GT << 0 << "c" << -1));
    cq->getExpCtx()->setExplain(ExplainOptions::Verbosity::kExecAllPlans);

    plannerData.plannerParams =
        makePlannerParams({.indices = indices,
                           .collStats = std::make_unique<stats::CollectionStatisticsImpl>(
                               static_cast<double>(5001), kNss),
                           .enumerateCBROnlyPlans = true});

    CBRForNoMPResultsStrategySpy strategy;
    auto status = planAndRank(strategy, plannerData);
    ASSERT_OK(status.getStatus());

    // The multi-planner only ran the two index scans.
    ASSERT_TRUE(strategy.getMultiPlanner());
    auto stats = strategy.getMultiPlanner()->getSpecificStats();
    ASSERT_EQ(stats->numResultsFound, 0);
    ASSERT_EQ(stats->numCandidatePlans, 2);

    // CBR chose the collection scan, which is not cached.
    auto& result = status.getValue();
    ASSERT_EQ(result.solutions.size(), 1);
    ASSERT_TRUE(result.solutions[0]);
    ASSERT_EQ(result.solutions[0]->root()->getType(), STAGE_COLLSCAN);
    ASSERT_TRUE(result.solutions[0]->cbrOnly);
    ASSERT_FALSE(result.needsWorksMeasuredForPlanCache);
    ASSERT_FALSE(result.execState);
    ASSERT_EQ(result.planSelectionStrategy, PlanSelectionStrategy::kCostBasedRanker);
    ASSERT_TRUE(result.maybeExplainData.has_value());
    ASSERT_EQ(result.maybeExplainData->planRankerReason, PlanRankerReason::kNoMultiplanningResults);
    // The rejected index scans were rejected by CBR, not by the multi-planner.
    ASSERT_EQ(result.maybeExplainData->rejectedPlansWithStages.size(), 2);
    for (const auto& rejectedPlan : result.maybeExplainData->rejectedPlansWithStages) {
        ASSERT_EQ(rejectedPlan.planStage, nullptr);
        ASSERT_FALSE(rejectedPlan.solution->cbrOnly);
    }
}

// When CBR instead picks an index plan over the CBR-only collection scan, the usual path applies:
// the multi-planner's trial of that plan is resumed and the plan is cached by the multi-planner.
TEST_F(CBRForNoMPResultsTest, NoResultsMultiPlannerUsesCBRChoosingIndexPlanOverCBROnlyCollscan) {
    // Keep the capped trial short so that the selective b_1 scan does not reach EOF (an early exit
    // would let the multi-planner decide without CBR), and sample the whole (small) collection so
    // that the estimates are exact.
    unittest::ServerParameterGuard evaluationWorks("internalQueryPlanEvaluationWorks", 10);
    unittest::ServerParameterGuard evaluationCollFraction("internalQueryPlanEvaluationCollFraction",
                                                          0.0);
    unittest::ServerParameterGuard sequentialSampling("internalQuerySamplingBySequentialScan",
                                                      true);

    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(300);
    auto colls = getCollsAccessor();

    // No document matches 'c', so no plan produces a result. The b_1 plan reads under a tenth of
    // the index, far less than a collection scan.
    auto [cq, plannerData] =
        createCQAndPlannerData(colls, BSON("a" << GT << 0 << "b" << GT << 275 << "c" << -1));
    cq->getExpCtx()->setExplain(ExplainOptions::Verbosity::kExecAllPlans);

    plannerData.plannerParams =
        makePlannerParams({.indices = indices,
                           .collStats = std::make_unique<stats::CollectionStatisticsImpl>(
                               static_cast<double>(300), kNss),
                           .enumerateCBROnlyPlans = true});

    CBRForNoMPResultsStrategySpy strategy;
    auto status = planAndRank(strategy, plannerData);
    ASSERT_OK(status.getStatus());

    ASSERT_TRUE(strategy.getMultiPlanner());
    auto stats = strategy.getMultiPlanner()->getSpecificStats();
    ASSERT_EQ(stats->numResultsFound, 0);
    ASSERT_EQ(stats->numCandidatePlans, 2);

    auto& result = status.getValue();
    ASSERT_EQ(result.solutions.size(), 1);
    ASSERT_TRUE(result.solutions[0]->hasNode(STAGE_IXSCAN));
    ASSERT_FALSE(result.solutions[0]->cbrOnly);
    // The multi-planner's trial was resumed and it cached the plan: the execution state is
    // returned, which takes precedence over the cache flag downstream.
    ASSERT_TRUE(result.needsWorksMeasuredForPlanCache);
    ASSERT_TRUE(result.execState);
    ASSERT_EQ(result.planSelectionStrategy, PlanSelectionStrategy::kCostBasedRanker);
    ASSERT_TRUE(result.maybeExplainData.has_value());
    ASSERT_EQ(result.maybeExplainData->planRankerReason, PlanRankerReason::kNoMultiplanningResults);
    // CBR rejected the other index plan and the collection scan.
    const auto& rejected = result.maybeExplainData->rejectedPlansWithStages;
    ASSERT_EQ(rejected.size(), 2);
    size_t numCollscans = 0;
    for (const auto& rejectedPlan : rejected) {
        if (rejectedPlan.solution->root()->getType() == STAGE_COLLSCAN) {
            ++numCollscans;
            ASSERT_TRUE(rejectedPlan.solution->cbrOnly);
        }
    }
    ASSERT_EQ(numCollscans, 1);
}

TEST_F(CBRForNoMPResultsTest, CBRCannotDecideUsesMultiPlanner) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    createIndexOnEmptyCollection(operationContext(), BSON("c" << 1), "c_1");
    // Mark only the planner entry V1 so CBR cannot cost c_1, while MP can execute the real index.
    indices.back().version = IndexDescriptor::IndexVersion::kV1;

    // Insert documents into the collection
    // Note that this makes b_1 the CBR loser
    {
        std::vector<BSONObj> docs;
        for (int i = 0; i < 1000; i++) {
            BSONObj obj = BSON("_id" << i << "b" << i);
            docs.push_back(obj);
        }
        for (int i = 0; i < 10001; i++) {
            BSONObj obj = BSON("_id" << i + 1000 << "a" << i << "b" << i << "c" << i);
            docs.push_back(obj);
        }
        insertDocuments(docs);
    }


    auto colls = getCollsAccessor();

    // The query matches no documents so none of the plans will advance
    // during the initial MP run, so the strategy will fall back to CBR.
    // It will cost a_1 and b_1, and a_1 will win (because of the sequential sample).
    // a_1 and c_1 will be multiplanned. Both will exit with neither EOF nor documents
    // after 10000 works.
    auto [cq, plannerData] = createCQAndPlannerData(
        colls, BSON("a" << GT << 0 << "b" << GT << 0 << "c" << GT << 0 << "d" << 0));

    plannerData.plannerParams =
        makePlannerParams({.indices = indices,
                           .collStats = std::make_unique<stats::CollectionStatisticsImpl>(
                               static_cast<double>(5001), kNss)});

    CBRForNoMPResultsStrategySpy strategy;
    auto status = planAndRank(strategy, plannerData);
    ASSERT_OK(status.getStatus());
    ASSERT_EQ(status.getValue().solutions.size(), 1);
    auto& explainData = status.getValue().maybeExplainData.value();
    ASSERT_EQ(explainData.rejectedPlansWithStages.size(),
              5);  // 2 from multiplanner + 3 from CBR (we mark all plans considered by CBR as
                   // rejected if it cannot decide)
    // The winning plan must have made it all the way to the end of the collection
    ASSERT_EQ(explainData.multiPlannerWinningPlanTrialStats->common.works, 10000);
    ASSERT_EQ(explainData.multiPlannerWinningPlanTrialStats->common.advanced, 0);
    // There must be two (ixscan + fetch) CBR estimates for the two costable plans.
    ASSERT_EQ(explainData.estimates.size(), 4);

    // CBR winner should make it into the second runTrials
    ASSERT_EQ(explainData.rejectedPlansWithStages[0].planStage->getStats()->common.works, 10000);
    ASSERT_EQ(explainData.rejectedPlansWithStages[0].planStage->getStats()->common.advanced, 0);
    // CBR loser should get abandoned
    ASSERT_EQ(explainData.rejectedPlansWithStages[1].planStage->getStats()->common.works, 3333);
    ASSERT_EQ(explainData.rejectedPlansWithStages[1].planStage->getStats()->common.advanced, 0);
    const std::string cbrLoserPlanString =
        explainData.rejectedPlansWithStages[1].solution->toString();
    // Make sure this candidate actually was the CBR loser
    ASSERT_NE(cbrLoserPlanString.find("b_1"), std::string::npos);
    // The rest should be CBR rejections
    ASSERT(!explainData.rejectedPlansWithStages[2].planStage);
    ASSERT(!explainData.rejectedPlansWithStages[3].planStage);
    ASSERT(!explainData.rejectedPlansWithStages[4].planStage);

    ASSERT_TRUE(strategy.getMultiPlanner());
    auto stats = strategy.getMultiPlanner()->getSpecificStats();
    ASSERT_FALSE(stats->earlyExit);
    ASSERT_EQ(stats->numResultsFound, 0);
    ASSERT_EQ(stats->numCandidatePlans, 3);
    ASSERT_EQ(stats->totalWorks, 23333);  // 10000 + 10000 + 3333

    ASSERT_TRUE(status.getValue().execState);
    // CBR could not decide and the resumed multi-planner picked the winner, confirm that the
    // strategy was recorded.
    ASSERT_EQ(status.getValue().planSelectionStrategy, PlanSelectionStrategy::kMultiPlanner);
}

// When CBR cannot decide, the plans it hands back to the multi-planner must not include CBR-only
// plans: they are not among the multi-planner's candidates, and must never be multiplanned.
TEST_F(CBRForNoMPResultsTest, CBRCannotDecideDoesNotMultiplanCBROnlyCollscan) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    createIndexOnEmptyCollection(operationContext(), BSON("c" << 1), "c_1");
    // Mark only the planner entry V1 so CBR cannot cost c_1, while MP can execute the real index.
    indices.back().version = IndexDescriptor::IndexVersion::kV1;
    {
        std::vector<BSONObj> docs;
        for (int i = 0; i < 1000; i++) {
            docs.push_back(BSON("_id" << i << "b" << i));
        }
        for (int i = 0; i < 10001; i++) {
            docs.push_back(BSON("_id" << i + 1000 << "a" << i << "b" << i << "c" << i));
        }
        insertDocuments(docs);
    }
    auto colls = getCollsAccessor();

    // The c_1 plan is inestimable (V1 index), so CBR cannot decide.
    auto [cq, plannerData] = createCQAndPlannerData(
        colls, BSON("a" << GT << 0 << "b" << GT << 0 << "c" << GT << 0 << "d" << 0));

    plannerData.plannerParams =
        makePlannerParams({.indices = indices,
                           .collStats = std::make_unique<stats::CollectionStatisticsImpl>(
                               static_cast<double>(5001), kNss),
                           .enumerateCBROnlyPlans = true});

    CBRForNoMPResultsStrategySpy strategy;
    auto status = planAndRank(strategy, plannerData);
    ASSERT_OK(status.getStatus());
    ASSERT_TRUE(status.getValue().execState);
    ASSERT_EQ(status.getValue().planSelectionStrategy, PlanSelectionStrategy::kMultiPlanner);

    // The multi-planner only ever had the three index scans.
    ASSERT_TRUE(strategy.getMultiPlanner());
    ASSERT_EQ(strategy.getMultiPlanner()->getSpecificStats()->numCandidatePlans, 3);

    // The collection scan was considered by CBR and rejected by it.
    auto& explainData = status.getValue().maybeExplainData.value();
    size_t numCollscans = 0;
    for (const auto& rejectedPlan : explainData.rejectedPlansWithStages) {
        if (rejectedPlan.solution->root()->getType() == STAGE_COLLSCAN) {
            ++numCollscans;
            ASSERT_TRUE(rejectedPlan.solution->cbrOnly);
            ASSERT_EQ(rejectedPlan.planStage, nullptr);
        }
    }
    ASSERT_EQ(numCollscans, 1);
}

TEST_F(CBRForNoMPResultsTest, MPPicksBlockingSortAndEOFs) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    auto [cq, plannerData] =
        createCQAndPlannerData(colls, BSON("b" << LT << 0), [](FindCommandRequest& findCmd) {
            findCmd.setSort(BSON("a" << 1));
        });

    plannerData.plannerParams =
        makePlannerParams({.indices = indices,
                           .collStats = std::make_unique<stats::CollectionStatisticsImpl>(
                               static_cast<double>(5001), kNss)});
    CBRForNoMPResultsStrategySpy strategy;
    auto status = planAndRank(strategy, plannerData);
    ASSERT_OK(status.getStatus());
    ASSERT_EQ(status.getValue().solutions.size(), 1);
    auto& explainData = status.getValue().maybeExplainData.value();
    // No rejected plans since the winner includes a blocking sort hence the other is backup.
    ASSERT_EQ(explainData.rejectedPlansWithStages.size(), 0);
    ASSERT_TRUE(strategy.getMultiPlanner().has_value());
    auto stats = strategy.getMultiPlanner()->getSpecificStats();
    ASSERT_TRUE(stats->earlyExit);
    ASSERT_EQ(stats->numResultsFound, 0);
    ASSERT_EQ(stats->numCandidatePlans, 2);
    ASSERT_EQ(stats->totalWorks, 4);

    ASSERT_TRUE(status.getValue().execState);
}

TEST_F(CBRForNoMPResultsTest, StrategyDoesNotCollectExplainData) {
    createIndexOnEmptyCollection(operationContext(), BSON("a" << 1), "a_1");
    createIndexOnEmptyCollection(operationContext(), BSON("b" << 1), "b_1");
    insertNDocuments(10);
    auto colls = getCollsAccessor();

    auto [cq, plannerData] = createCQAndPlannerData(colls, BSON("a" << 4 << "b" << 4));
    cq->getExpCtx()->setExplain(boost::none);

    plannerData.plannerParams = makePlannerParams({.indices = indices});
    CBRForNoMPResultsStrategySpy strategy;
    auto status = planAndRank(strategy, plannerData);
    ASSERT_OK(status.getStatus());
    ASSERT_EQ(status.getValue().solutions.size(), 1);
    ASSERT_FALSE(status.getValue().maybeExplainData.has_value());
    ASSERT_EQ(status.getValue().needsWorksMeasuredForPlanCache, false);
    ASSERT_TRUE(status.getValue().execState);
    ASSERT_TRUE(strategy.getMultiPlanner());
}
}  // namespace
}  // namespace mongo
