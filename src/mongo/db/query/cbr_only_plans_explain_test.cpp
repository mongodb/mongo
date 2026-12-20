// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

/**
 * Explain output for a formerly single-plan query: one index plan plus a CBR-only collection scan
 * (QuerySolution::cbrOnly). The tests build a real executor with the CBR-only enumeration enabled
 * and check the serialized explain in the legacy (V1) and the V3 format, under the strict
 * cost-based ranker and both mixed strategies:
 *
 *   outcome                  | chosenRanker    | reason                         | winner   | trial
 *   -------------------------+-----------------+--------------------------------+----------+------
 *   CBR picks the collscan   | costBasedRanker | config reason / onlyCbrCanRank | COLLSCAN | no
 *   CBR picks the index plan | costBasedRanker | config reason / onlyCbrCanRank | FETCH    | yes
 *   index plan inestimable   | singlePlan      | cbrInestimableNode             | FETCH    | no
 *
 * The "config reason" is queryPlanRankerKnob under internalQueryPlanRanker=costBased; the mixed
 * strategies are bypassed and report onlyCbrCanRank. "trial" says whether the winner ran the
 * one-candidate trial that measures its works for the plan cache: a CBR-only collection scan and a
 * plan that runs without a ranking decision are never cached. There is no "collscan inestimable"
 * row: the only collection scan CBR cannot estimate is one of a clustered collection, and no
 * CBR-only collection scan is enumerated there.
 *
 * TODO SERVER-140546: Turn tests into jstests once we have the query knob.
 */

#include "mongo/bson/json.h"
#include "mongo/db/commands.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/query/canonical_query.h"
#include "mongo/db/query/explain.h"
#include "mongo/db/query/get_executor_deferred_engine_choice.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/db/query/plan_ranking/plan_ranker_reason.h"
#include "mongo/db/query/plan_ranking/plan_selection_strategy.h"
#include "mongo/db/query/plan_yield_policy.h"
#include "mongo/db/query/query_knobs/query_knob_configuration_test_util.h"
#include "mongo/db/query/query_planner_params.h"
#include "mongo/db/query/query_tester/mock_version_info.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/db/storage/sorted_data_interface.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"

namespace mongo {
namespace {

const NamespaceString kNss = NamespaceString::createNamespaceString_forTest("test.cbr_only_plans");

// The ranker configurations the explain contract has to hold under. The mixed strategies are
// bypassed for a lone multi-planner eligible plan, so their trial knobs are irrelevant here.
struct RankerConfig {
    std::string planRanker;
    boost::optional<std::string> mixedStrategy;
    // The reason reported when CBR decides.
    PlanRankerReason cbrDecidedReason;
    std::string label() const {
        return mixedStrategy ? planRanker + "/" + *mixedStrategy : planRanker;
    }
};

const std::vector<RankerConfig> kRankerConfigs = {
    {.planRanker = "costBased",
     .mixedStrategy = boost::none,
     .cbrDecidedReason = PlanRankerReason::kQueryPlanRankerKnob},
    {.planRanker = "mixed",
     .mixedStrategy = std::string{"NoMultiplanningResults"},
     .cbrDecidedReason = PlanRankerReason::kOnlyCbrCanRank},
    {.planRanker = "mixed",
     .mixedStrategy = std::string{"EstimateRankingEffort"},
     .cbrDecidedReason = PlanRankerReason::kOnlyCbrCanRank},
};

class CBROnlyPlansExplainTest : public CatalogTestFixture {
protected:
    void setUp() final {
        CatalogTestFixture::setUp();
        // Explain::explainStages appends 'serverInfo', which fasserts unless version info is
        // configured. Unit test binaries do not link the real implementation.
        VersionInfoInterface::enable(&_mockVersionInfo);

        ASSERT_OK(
            storageInterface()->createCollection(operationContext(), kNss, CollectionOptions()));
        createIndexOnEmptyCollection(kNss, BSON("a" << 1), "a_1");
        insertDocuments(kNss, 200);
    }

    void tearDown() final {
        VersionInfoInterface::enable(nullptr);
        CatalogTestFixture::tearDown();
    }

    void insertDocuments(const NamespaceString& nss, int count) {
        std::vector<InsertStatement> docs;
        for (int i = 0; i < count; ++i) {
            docs.emplace_back(BSON("_id" << i << "a" << i % 100));
        }
        ASSERT_OK(storageInterface()->insertDocuments(operationContext(), nss, docs));
    }

    void createIndexOnEmptyCollection(const NamespaceString& nss,
                                      BSONObj index,
                                      std::string indexName) {
        auto indexSpec =
            BSON("v" << IndexConfig::kLatestIndexVersion << "key" << index << "name" << indexName);
        ASSERT_OK(storageInterface()->createIndexesOnEmptyCollection(
            operationContext(), nss, {indexSpec}));
    }

    /**
     * Builds an executor for 'filter' on 'nss' with the CBR-only enumeration enabled, and returns
     * the serialized explain at 'verbosity'.
     */
    BSONObj explainFind(const NamespaceString& nss,
                        BSONObj filter,
                        ExplainOptions::Verbosity verbosity) {
        // A fresh expression context per query: it snapshots the query knobs (the ranker
        // configuration under test) on first use.
        auto expCtx = make_intrusive<ExpressionContextForTest>(operationContext(), nss);
        expCtx->setExplain(verbosity);
        auto coll = acquireCollection(
            operationContext(),
            CollectionAcquisitionRequest::fromOpCtx(
                operationContext(), nss, AcquisitionPrerequisites::OperationType::kRead),
            MODE_IS);
        MultipleCollectionAccessor colls{coll};

        auto findCommand = std::make_unique<FindCommandRequest>(nss);
        findCommand->setFilter(filter);
        auto cq = std::make_unique<CanonicalQuery>(CanonicalQueryParams{
            .expCtx = expCtx,
            .parsedFind = ParsedFindCommandParams{.findCommand = std::move(findCommand)}});

        // The explain printer checks the CurOp's Command to see if it is allowed to print it.
        Command* cmd = CommandHelpers::findCommand(operationContext(), "find");
        {
            std::lock_guard<Client> clientLock(*operationContext()->getClient());
            CurOp::get(operationContext())
                ->setGenericOpRequestDetails(clientLock, nss, cmd, BSONObj(), NetworkOp::dbQuery);
        }

        // Same factory as getExecutorFind(), plus the CBR-only enumeration switch that nothing
        // sets in production yet (TODO SERVER-140546: replace with the collection scan knob).
        MakePlannerParamsFn makeQueryPlannerParams =
            [this, &colls](const CanonicalQuery& cq,
                           size_t options,
                           boost::optional<QueryPlannerParams::ReplanningData> replanningData) {
                auto params = std::make_unique<QueryPlannerParams>(
                    QueryPlannerParams::ArgsForSingleCollectionQuery{
                        .opCtx = operationContext(),
                        .canonicalQuery = cq,
                        .collections = colls,
                        .plannerOptions = options,
                        .planRanker = cq.getExpCtx()->getQueryKnobConfiguration().getPlanRanker(),
                    });
                params->replanningData = std::move(replanningData);
                params->enumerateCBROnlyPlans = true;
                return params;
            };
        auto initialParams = makeQueryPlannerParams(*cq, QueryPlannerParams::DEFAULT, boost::none);

        auto swExec = exec_deferred_engine_choice::getExecutorFindDeferredEngineChoice(
            operationContext(),
            colls,
            std::move(cq),
            PlanYieldPolicy::YieldPolicy::INTERRUPT_ONLY,
            std::move(initialParams),
            makeQueryPlannerParams);
        ASSERT_OK(swExec);

        // The entry point the explain command uses: it executes the plan when the verbosity asks
        // for execution statistics and collects the winner's trial statistics itself.
        BSONObjBuilder bob;
        Explain::explainStages(swExec.getValue().get(),
                               colls,
                               verbosity,
                               BSONObj(),
                               SerializationContext::stateCommandReply(),
                               BSONObj(),
                               &bob);
        return bob.obj();
    }

    // The expected explain for one row of the contract.
    struct Expected {
        PlanSelectionStrategy chosenRanker;
        PlanRankerReason reason;
        // Root stage of the winning plan and of the single rejected plan.
        std::string winnerStage;
        std::string rejectedStage;
        // Whether each plan carries CBR estimates.
        bool winnerCosted;
        bool rejectedCosted;
        // Whether the winner ran the one-candidate multi-planning trial that measures its works
        // for the plan cache. The rejected plan never runs a trial.
        bool winnerTrialed;
    };

    void assertV3(const BSONObj& explain, const Expected& expected, const std::string& context) {
        ASSERT_EQ(explain["explainVersion"].String(), "3") << context << explain;
        auto queryPlanner = explain["queryPlanner"].Obj();

        auto rankerChoice = queryPlanner["rankerChoice"];
        ASSERT(rankerChoice.isABSONObj()) << context << explain;
        ASSERT_EQ(rankerChoice["chosenRanker"].String(),
                  getPlanSelectionStrategyName(expected.chosenRanker))
            << context << explain;
        ASSERT_EQ(rankerChoice["reason"].String(), getPlanRankerReasonName(expected.reason))
            << context << explain;

        auto plans = queryPlanner["plans"].Array();
        ASSERT_EQ(plans.size(), 2u) << context << explain;
        auto winner = plans[0]["planStages"].Obj();
        auto rejected = plans[1]["planStages"].Obj();
        ASSERT_EQ(winner["stage"].String(), expected.winnerStage) << context << explain;
        ASSERT_EQ(rejected["stage"].String(), expected.rejectedStage) << context << explain;
        ASSERT_EQ(hasV3CostBasedGroup(winner), expected.winnerCosted) << context << explain;
        ASSERT_EQ(hasV3CostBasedGroup(rejected), expected.rejectedCosted) << context << explain;
        // Nothing ran a capped (estimate) trial: the mixed strategies were bypassed. Only a
        // winner that is measured for the plan cache ran the finishing-up trial.
        for (auto&& plan : plans) {
            ASSERT_FALSE(plan.Obj().hasField("multiPlanEstimateStats")) << context << explain;
        }
        ASSERT_EQ(plans[0].Obj().hasField("multiPlanFinalizeStats"), expected.winnerTrialed)
            << context << explain;
        ASSERT_EQ(hasV3MultiPlanGroup(winner), expected.winnerTrialed) << context << explain;
        ASSERT_FALSE(plans[1].Obj().hasField("multiPlanFinalizeStats")) << context << explain;
        ASSERT_FALSE(hasV3MultiPlanGroup(rejected)) << context << explain;
    }

    void assertLegacy(const BSONObj& explain,
                      const Expected& expected,
                      const std::string& context) {
        ASSERT_EQ(explain["explainVersion"].String(), "1") << context << explain;
        auto queryPlanner = explain["queryPlanner"].Obj();
        ASSERT_FALSE(queryPlanner.hasField("rankerChoice")) << context << explain;

        auto winner = queryPlanner["winningPlan"].Obj();
        ASSERT_EQ(winner["stage"].String(), expected.winnerStage) << context << explain;
        ASSERT_EQ(winner.hasField("costEstimate"), expected.winnerCosted) << context << explain;

        auto rejectedPlans = queryPlanner["rejectedPlans"].Array();
        ASSERT_EQ(rejectedPlans.size(), 1u) << context << explain;
        auto rejected = rejectedPlans[0].Obj();
        ASSERT_EQ(rejected["stage"].String(), expected.rejectedStage) << context << explain;
        ASSERT_EQ(rejected.hasField("costEstimate"), expected.rejectedCosted) << context << explain;

        if (explain.hasField("executionStats")) {
            // allPlansExecution lists the winner's trial statistics (its own execution statistics
            // when it ran no trial) followed by the rejected plan.
            auto allPlans = explain["executionStats"]["allPlansExecution"].Array();
            ASSERT_EQ(allPlans.size(), 2u) << context << explain;
        }
    }

    /**
     * Runs one row of the contract under every ranker configuration, in both explain formats.
     * When 'cbrDecides' is set, 'expected.reason' is replaced by the configuration's CBR reason.
     */
    void runRow(const NamespaceString& nss,
                BSONObj filter,
                Expected expected,
                bool cbrDecides,
                const std::string& rowName) {
        // Query knobs are snapshotted per operation on first use, so the guards must also reset
        // the operation's cached configuration (QueryKnobGuardForTest does).
        QueryKnobGuardForTest ceMode(operationContext(), "internalQueryCBRCEMode", "samplingCE");
        // Sample the whole (small) collection so the estimates are exact and the test is
        // deterministic.
        unittest::ServerParameterGuard sequentialSampling("internalQuerySamplingBySequentialScan",
                                                          true);
        for (const auto& config : kRankerConfigs) {
            QueryKnobGuardForTest rankerGuard(
                operationContext(), "internalQueryPlanRanker", config.planRanker);
            boost::optional<QueryKnobGuardForTest> mixedGuard;
            if (config.mixedStrategy) {
                mixedGuard.emplace(operationContext(),
                                   "internalQueryMixedPlanRankingStrategy",
                                   *config.mixedStrategy);
            }
            if (cbrDecides) {
                expected.reason = config.cbrDecidedReason;
            }
            const std::string context = rowName + " under " + config.label() + ": ";

            assertV3(explainFind(nss, filter, ExplainOptions::Verbosity::kPlannerStats),
                     expected,
                     context + "plannerStats");
            assertV3(explainFind(nss, filter, ExplainOptions::Verbosity::kPlannerChoice),
                     Expected{.chosenRanker = expected.chosenRanker,
                              .reason = expected.reason,
                              .winnerStage = expected.winnerStage,
                              .rejectedStage = expected.rejectedStage,
                              // plannerChoice withholds every statistic.
                              .winnerCosted = false,
                              .rejectedCosted = false,
                              .winnerTrialed = false},
                     context + "plannerChoice");
            assertLegacy(explainFind(nss, filter, ExplainOptions::Verbosity::kQueryPlanner),
                         expected,
                         context + "queryPlanner");
            assertLegacy(explainFind(nss, filter, ExplainOptions::Verbosity::kExecAllPlans),
                         expected,
                         context + "allPlansExecution");
        }
    }

    static bool hasV3CostBasedGroup(const BSONObj& node) {
        return node.hasField("statistics") && node["statistics"].Obj().hasField("costBased");
    }

    static bool hasV3MultiPlanGroup(const BSONObj& node) {
        if (!node.hasField("statistics")) {
            return false;
        }
        auto statistics = node["statistics"].Obj();
        return statistics.hasField("multiPlanEstimate") || statistics.hasField("multiPlanFinalize");
    }

private:
    query_tester::MockVersionInfo _mockVersionInfo;
};

TEST_F(CBROnlyPlansExplainTest, CBRPicksCollscan) {
    // 'a >= 0' matches every document, so the collection scan is cheaper than the index plan.
    runRow(kNss,
           fromjson("{a: {$gte: 0}}"),
           Expected{.chosenRanker = PlanSelectionStrategy::kCostBasedRanker,
                    .reason = PlanRankerReason::kQueryPlanRankerKnob,
                    .winnerStage = "COLLSCAN",
                    .rejectedStage = "FETCH",
                    .winnerCosted = true,
                    .rejectedCosted = true,
                    // A CBR-only collection scan is never cached, so no works are measured.
                    .winnerTrialed = false},
           /*cbrDecides=*/true,
           "CBR picks collscan");
}

TEST_F(CBROnlyPlansExplainTest, CBRPicksIndexPlan) {
    // 'a = 4' matches two of 200 documents, so the index plan is cheaper than the collection scan.
    runRow(kNss,
           fromjson("{a: 4}"),
           Expected{.chosenRanker = PlanSelectionStrategy::kCostBasedRanker,
                    .reason = PlanRankerReason::kQueryPlanRankerKnob,
                    .winnerStage = "FETCH",
                    .rejectedStage = "COLLSCAN",
                    .winnerCosted = true,
                    .rejectedCosted = true,
                    // A CBR-chosen index plan is cached via the one-candidate works trial.
                    .winnerTrialed = true},
           /*cbrDecides=*/true,
           "CBR picks index plan");
}

TEST_F(CBROnlyPlansExplainTest, IndexPlanInestimable) {
    // No document has a = 500, so sampling estimates the index scan at zero keys, which CBR
    // rejects (SERVER-136193). The index plan runs without a ranking decision; the collection
    // scan, which CBR did estimate, is reported as rejected.
    runRow(kNss,
           fromjson("{a: 500}"),
           Expected{.chosenRanker = PlanSelectionStrategy::kSinglePlan,
                    .reason = PlanRankerReason::kCBRInestimableNode,
                    .winnerStage = "FETCH",
                    .rejectedStage = "COLLSCAN",
                    .winnerCosted = false,
                    .rejectedCosted = true,
                    // No ranking decision, no plan cache entry, no works trial.
                    .winnerTrialed = false},
           /*cbrDecides=*/false,
           "index plan inestimable");
}

}  // namespace
}  // namespace mongo
