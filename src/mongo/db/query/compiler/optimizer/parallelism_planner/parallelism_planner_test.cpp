// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/optimizer/parallelism_planner/parallelism_planner.h"

#include "mongo/db/matcher/expression_always_boolean.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/query/canonical_query.h"
#include "mongo/db/query/compiler/logical_model/projection/projection_parser.h"
#include "mongo/db/query/compiler/logical_model/projection/projection_policies.h"
#include "mongo/db/query/compiler/optimizer/parallelism_planner/parallel_planner_test_utils.h"
#include "mongo/db/query/compiler/optimizer/parallelism_planner/required_distribution.h"
#include "mongo/db/query/compiler/physical_model/query_solution/query_solution.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/query/multiple_collection_accessor.h"
#include "mongo/db/query/query_knobs/query_knob_configuration_test_util.h"
#include "mongo/db/repl/read_concern_args.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/unittest/unittest.h"

#include <functional>
#include <memory>
#include <vector>

namespace mongo::parallelism_planner {
namespace {

const NamespaceString kNss = NamespaceString::createNamespaceString_forTest("test.parallel");
const NamespaceString kMissingNss = NamespaceString::createNamespaceString_forTest("test.missing");
const NamespaceString kCappedNss = NamespaceString::createNamespaceString_forTest("test.capped");

class ParallelPlannerTest : public CatalogTestFixture {
protected:
    void setUp() override {
        CatalogTestFixture::setUp();
        ASSERT_OK(
            storageInterface()->createCollection(operationContext(), kNss, CollectionOptions()));
        CollectionOptions cappedOptions;
        cappedOptions.capped = true;
        cappedOptions.cappedSize = 1024 * 1024;
        ASSERT_OK(
            storageInterface()->createCollection(operationContext(), kCappedNss, cappedOptions));
    }

    struct DefaultPQConfig {
        explicit DefaultPQConfig(OperationContext* opCtx)
            : enable(opCtx, "internalQueryEnableParallelQuery", true),
              maxDoP(opCtx, "internalQueryMaxDegreeOfParallelism", kMaxDoPForTests),
              minSize(opCtx, "internalQueryParallelQueryMinCollectionSizeBytes", 0) {}

        QueryKnobGuardForTest enable;
        QueryKnobGuardForTest maxDoP;
        QueryKnobGuardForTest minSize;
    };

    DefaultPQConfig defaultPQConfig() {
        return DefaultPQConfig(operationContext());
    }

    static std::unique_ptr<QuerySolution> collScanSolution(
        std::function<void(CollectionScanNode&)> mutate = nullptr) {
        auto node = std::make_unique<CollectionScanNode>();
        if (mutate) {
            mutate(*node);
        }
        auto solution = std::make_unique<QuerySolution>();
        solution->setRoot(std::move(node));
        return solution;
    }


    // The stage types from 'root' down to the leaf of a plan that is a single chain of nodes.
    static std::vector<StageType> stagesFromRoot(const QuerySolutionNode& root) {
        std::vector<StageType> stages;
        for (const QuerySolutionNode* node = &root; node;
             node = node->children.empty() ? nullptr : node->children[0].get()) {
            ASSERT_LTE(node->children.size(), 1U) << nodeStageTypeToString(node);
            stages.push_back(node->getType());
        }
        return stages;
    }

    static void assertEveryEdgeSatisfiesItsRequirement(const QuerySolutionNode& node) {
        const auto reqs = childRequirements(node);
        ASSERT_EQ(reqs.size(), node.children.size());
        for (size_t i = 0; i < reqs.size(); ++i) {
            ASSERT_TRUE(satisfies(node.children[i]->distribution(), reqs[i]))
                << nodeStageTypeToString(&node) << " child " << i;
            assertEveryEdgeSatisfiesItsRequirement(*node.children[i]);
        }
    }

    std::unique_ptr<QuerySolutionNode> projectionOver(std::unique_ptr<QuerySolutionNode> child,
                                                      const BSONObj& projObj) {
        auto expCtx = make_intrusive<ExpressionContextForTest>(operationContext(), kNss);
        auto proj = projection_ast::parseAndAnalyze(
            expCtx, projObj, ProjectionPolicies::findProjectionPolicies());
        return std::make_unique<ProjectionNodeSimple>(
            std::move(child), /*fullExpression=*/nullptr, std::move(proj));
    }

    // Whether query settings index hints were applied. Tests set this before planning.
    bool querySettingsApplied = false;

    std::unique_ptr<QuerySolution> addParallelPlan(
        std::unique_ptr<QuerySolution> solution,
        std::function<void(FindCommandRequest&)> mutateFind = nullptr,
        const NamespaceString& nss = kNss) {
        auto expCtx = make_intrusive<ExpressionContextForTest>(operationContext(), nss);
        auto findCommand = std::make_unique<FindCommandRequest>(nss);
        if (mutateFind) {
            mutateFind(*findCommand);
        }
        CanonicalQuery cq(CanonicalQueryParams{
            .expCtx = expCtx,
            .parsedFind = ParsedFindCommandParams{.findCommand = std::move(findCommand)}});

        auto coll = acquireCollection(
            operationContext(),
            CollectionAcquisitionRequest::fromOpCtx(
                operationContext(), nss, AcquisitionPrerequisites::OperationType::kRead),
            MODE_IS);
        MultipleCollectionAccessor collections(
            std::move(coll), {}, /*isAnySecondaryNamespaceAViewOrNotFullyLocal=*/false);
        return parallelism_planner::addParallelPlan(
            cq, collections, querySettingsApplied, std::move(solution));
    }

    using Reason = ParallelPlanReason;

    static void assertSerialPlan(const QuerySolution& solution, Reason reason) {
        ASSERT_FALSE(solution.hasParallelRoot());
        ASSERT_TRUE(solution.parallelPlanExplain().has_value());
        ASSERT(solution.parallelPlanExplain()->decision == ParallelPlanDecision::kSerial);
        ASSERT(solution.parallelPlanExplain()->reason == reason);
    }

    // Plans 'solution' and asserts that all of it runs on the workers, below a gather at the root.
    void assertFullyParallelized(std::unique_ptr<QuerySolution> solution,
                                 std::function<void(FindCommandRequest&)> mutateFind = nullptr,
                                 const NamespaceString& nss = kNss) {
        solution = addParallelPlan(std::move(solution), std::move(mutateFind), nss);
        ASSERT_TRUE(solution->hasParallelRoot());
        ASSERT_EQ(solution->parallelRoot()->getType(), STAGE_EXCHANGE);
    }

    // Plans 'solution' and asserts that no part of it is parallelized.
    void assertNotParallelized(std::unique_ptr<QuerySolution> solution,
                               std::function<void(FindCommandRequest&)> mutateFind = nullptr,
                               const NamespaceString& nss = kNss) {
        solution = addParallelPlan(std::move(solution), std::move(mutateFind), nss);
        ASSERT_FALSE(solution->hasParallelRoot());
    }
};

TEST_F(ParallelPlannerTest, CollectionScanIsGatheredAtTheRoot) {
    auto enabled = defaultPQConfig();
    const auto solution = addParallelPlan(collScanSolution());

    ASSERT_TRUE(solution->hasParallelRoot());
    const auto* root = solution->parallelRoot();
    ASSERT_EQ(root->getType(), STAGE_EXCHANGE);
    const auto& gather = static_cast<const ExchangeNode&>(*root);
    ASSERT_TRUE(gather.isGather());
    ASSERT_FALSE(std::get<ExchangeRouting::Gather>(gather.routing.mode).sortPreserving);
    ASSERT_EQ(gather.distribution().type, DistributionType::Unpartitioned);

    const auto* collScan = gather.children[0].get();
    ASSERT_EQ(collScan->getType(), STAGE_COLLSCAN);
    ASSERT_EQ(collScan->distribution().type, DistributionType::RoundRobin);
}

TEST_F(ParallelPlannerTest, PassThroughNodesStayInsideTheParallelSection) {
    auto enabled = defaultPQConfig();
    const auto solution = addParallelPlan(solutionWithRoot(matchOver(scan())));

    // GATHER -> MATCH -> COLLSCAN: the filter runs below the gather.
    const auto* root = solution->parallelRoot();
    ASSERT_EQ(root->getType(), STAGE_EXCHANGE);
    const auto* filter = root->children[0].get();
    ASSERT_EQ(filter->getType(), STAGE_MATCH);
    ASSERT_EQ(filter->distribution().type, DistributionType::RoundRobin);
    ASSERT_EQ(filter->children[0]->getType(), STAGE_COLLSCAN);
}

TEST_F(ParallelPlannerTest, EveryEdgeSatisfiesItsRequirementAfterPlanning) {
    auto enabled = defaultPQConfig();
    std::vector<std::unique_ptr<QuerySolution>> solutions;
    solutions.push_back(collScanSolution());
    solutions.push_back(solutionWithRoot(matchOver(scan())));
    solutions.push_back(solutionWithRoot(matchOver(matchOver(scan()))));
    for (auto& serial : solutions) {
        const auto solution = addParallelPlan(std::move(serial));
        ASSERT_TRUE(solution->hasParallelRoot());
        assertEveryEdgeSatisfiesItsRequirement(*solution->parallelRoot());
    }
}

TEST_F(ParallelPlannerTest, ProjectionStaysInsideTheParallelSection) {
    auto enabled = defaultPQConfig();
    const auto solution =
        addParallelPlan(solutionWithRoot(projectionOver(matchOver(scan()), BSON("a" << 1))));

    // GATHER -> PROJECTION -> MATCH -> COLLSCAN: the projection runs on the workers.
    ASSERT_TRUE(solution->hasParallelRoot());
    const auto* root = solution->parallelRoot();
    ASSERT_EQ(root->getType(), STAGE_EXCHANGE);
    const auto* projection = root->children[0].get();
    ASSERT_EQ(projection->getType(), STAGE_PROJECTION_SIMPLE);
    ASSERT_EQ(projection->distribution(), DistributionDesc::roundRobin());
    ASSERT_EQ(projection->children[0]->getType(), STAGE_MATCH);
    assertEveryEdgeSatisfiesItsRequirement(*root);

    // The serial plan is left untouched.
    ASSERT_EQ(solution->root()->getType(), STAGE_PROJECTION_SIMPLE);
}

TEST_F(ParallelPlannerTest, ProjectionOverADisallowedNodeStaysSerial) {
    auto enabled = defaultPQConfig();
    auto disallowed = std::make_unique<LimitNode>(scan(), 10, LimitSkipParameterization::Disabled);
    assertNotParallelized(solutionWithRoot(projectionOver(std::move(disallowed), BSON("a" << 1))));
}

TEST_F(ParallelPlannerTest, PlainCollectionScanPassesEveryGate) {
    auto enabled = defaultPQConfig();
    assertFullyParallelized(collScanSolution());
}

TEST_F(ParallelPlannerTest, DisabledByDefault) {
    assertNotParallelized(collScanSolution());
}

TEST_F(ParallelPlannerTest, RequiresEnableParallelQuery) {
    auto enabled = defaultPQConfig();
    QueryKnobGuardForTest enableOff{operationContext(), "internalQueryEnableParallelQuery", false};
    assertNotParallelized(collScanSolution());
}

TEST_F(ParallelPlannerTest, RequiresMaxDegreeOfParallelismAboveOne) {
    auto enabled = defaultPQConfig();
    QueryKnobGuardForTest serial{operationContext(), "internalQueryMaxDegreeOfParallelism", 1};
    assertNotParallelized(collScanSolution());
}

TEST_F(ParallelPlannerTest, AllowsPassThroughNodesAboveTheScan) {
    auto enabled = defaultPQConfig();
    assertFullyParallelized(solutionWithRoot(matchOver(scan())));
    assertFullyParallelized(solutionWithRoot(matchOver(matchOver(scan()))));
}

TEST_F(ParallelPlannerTest, SerialOnlyNodesRunAboveTheParallelPrefix) {
    auto enabled = defaultPQConfig();

    // The serial-only node, a projection here, stays on top of the gather: SERIAL_ONLY -> GATHER ->
    // COLLSCAN.
    auto solution = addParallelPlan(solutionWithRoot(serialOnlyOver(scan())));
    ASSERT_TRUE(solution->hasParallelRoot());
    ASSERT_EQ(stagesFromRoot(*solution->parallelRoot()),
              (std::vector<StageType>{STAGE_PROJECTION_SIMPLE, STAGE_EXCHANGE, STAGE_COLLSCAN}));
    // The gather produces a single stream. The serial suffix above it is not annotated.
    const auto* gather = solution->parallelRoot()->children[0].get();
    ASSERT_TRUE(gather->getType() == STAGE_EXCHANGE);
    ASSERT_EQ(gather->distribution().type, DistributionType::Unpartitioned);
    ASSERT_FALSE(solution->parallelRoot()->physicalProps.has_value());

    // A parallelizable node above a serial-only one is part of the suffix too, and there is still
    // a single gather: MATCH -> SERIAL_ONLY -> GATHER -> COLLSCAN.
    solution = addParallelPlan(solutionWithRoot(matchOver(serialOnlyOver(scan()))));
    ASSERT_EQ(stagesFromRoot(*solution->parallelRoot()),
              (std::vector<StageType>{
                  STAGE_MATCH, STAGE_PROJECTION_SIMPLE, STAGE_EXCHANGE, STAGE_COLLSCAN}));
}

TEST_F(ParallelPlannerTest, ParallelizesEligiblePrefix) {
    auto enabled = defaultPQConfig();
    // SORT -> MATCH -> COLLSCAN: a sort does not care what order its input arrives in, so the
    // gather goes right below it.
    auto solution = addParallelPlan(
        solutionWithRoot(std::make_unique<SortNodeDefault>(matchOver(scan()),
                                                           BSON("a" << 1),
                                                           /*limit=*/0,
                                                           LimitSkipParameterization::Disabled,
                                                           /*maxMemoryUsageBytes=*/1024 * 1024)));
    ASSERT_EQ(
        stagesFromRoot(*solution->parallelRoot()),
        (std::vector<StageType>{STAGE_SORT_DEFAULT, STAGE_EXCHANGE, STAGE_MATCH, STAGE_COLLSCAN}));

    // The serial plan is untouched.
    ASSERT_EQ(stagesFromRoot(*solution->root()),
              (std::vector<StageType>{STAGE_SORT_DEFAULT, STAGE_MATCH, STAGE_COLLSCAN}));
}

TEST_F(ParallelPlannerTest, DeclinesSolutionsWithoutARoot) {
    auto enabled = defaultPQConfig();
    assertNotParallelized(std::make_unique<QuerySolution>());
}

TEST_F(ParallelPlannerTest, DeclinesQueriesWithALimitOrSkip) {
    auto enabled = defaultPQConfig();
    assertNotParallelized(solutionWithRoot(
        std::make_unique<LimitNode>(scan(), 10, LimitSkipParameterization::Disabled)));
    assertNotParallelized(solutionWithRoot(
        std::make_unique<SkipNode>(scan(), 5, LimitSkipParameterization::Disabled)));
    assertNotParallelized(
        solutionWithRoot(std::make_unique<SortNodeDefault>(scan(),
                                                           BSON("a" << 1),
                                                           /*limit=*/10,
                                                           LimitSkipParameterization::Disabled,
                                                           /*maxMemoryUsageBytes=*/1024 * 1024)));
}

TEST_F(ParallelPlannerTest, DeclinesNaturalHint) {
    auto enabled = defaultPQConfig();
    assertNotParallelized(collScanSolution(),
                          [](auto& find) { find.setHint(BSON("$natural" << 1)); });
    assertNotParallelized(collScanSolution(),
                          [](auto& find) { find.setHint(BSON("$natural" << -1)); });
}

TEST_F(ParallelPlannerTest, DeclinesNaturalSort) {
    auto enabled = defaultPQConfig();
    assertNotParallelized(collScanSolution(),
                          [](auto& find) { find.setSort(BSON("$natural" << 1)); });
}

TEST_F(ParallelPlannerTest, DeclinesWhenQuerySettingsAreApplied) {
    auto enabled = defaultPQConfig();
    querySettingsApplied = true;
    assertNotParallelized(collScanSolution());

    querySettingsApplied = false;
    assertFullyParallelized(collScanSolution());
}

TEST_F(ParallelPlannerTest, ParallelizesTheScanBelowASimpleSort) {
    auto enabled = defaultPQConfig();
    // SORT_SIMPLE -> GATHER -> COLLSCAN, like the default sort in ParallelizesEligiblePrefix.
    auto sortSimple = addParallelPlan(
        solutionWithRoot(std::make_unique<SortNodeSimple>(scan(),
                                                          BSON("a" << 1),
                                                          /*limit=*/0,
                                                          LimitSkipParameterization::Disabled,
                                                          /*maxMemoryUsageBytes=*/1024 * 1024)));
    ASSERT_EQ(stagesFromRoot(*sortSimple->parallelRoot()),
              (std::vector<StageType>{STAGE_SORT_SIMPLE, STAGE_EXCHANGE, STAGE_COLLSCAN}));
}

TEST_F(ParallelPlannerTest, DeclinesPlansThatAreNotPlainCollectionScans) {
    auto enabled = defaultPQConfig();
    assertNotParallelized(
        collScanSolution([](auto& scan) { scan.clusteredIndex = ClusteredIndexSpec{}; }));
    assertNotParallelized(collScanSolution([](auto& scan) { scan.direction = -1; }));
    assertNotParallelized(collScanSolution([](auto& scan) { scan.tailable = true; }));
}

TEST_F(ParallelPlannerTest, DeclinesPlansWithAMultiChildNode) {
    auto enabled = defaultPQConfig();
    // Only single chains of nodes are planned, even when every node is parallelizable.
    assertNotParallelized(solutionWithRoot(std::make_unique<MockUnionNode>(scan(), scan())));
}

TEST_F(ParallelPlannerTest, DeclinesCollectionsBelowTheMinimumSize) {
    auto enabled = defaultPQConfig();
    QueryKnobGuardForTest minSize{
        operationContext(), "internalQueryParallelQueryMinCollectionSizeBytes", 1};
    assertNotParallelized(collScanSolution());
}

TEST_F(ParallelPlannerTest, AcceptsCollectionsAtOrAboveTheMinimumSize) {
    auto enabled = defaultPQConfig();
    ASSERT_OK(storageInterface()->insertDocument(operationContext(),
                                                 kNss,
                                                 {BSON("_id" << 1 << "x" << 1)},
                                                 repl::OpTime::kUninitializedTerm));
    QueryKnobGuardForTest minSize{
        operationContext(), "internalQueryParallelQueryMinCollectionSizeBytes", 1};
    assertFullyParallelized(collScanSolution());
}

TEST_F(ParallelPlannerTest, BypassParallelGatesSkipsTheMinimumSize) {
    auto enabled = defaultPQConfig();
    // The collection is empty, so it is below any non-zero minimum size.
    QueryKnobGuardForTest minSize{
        operationContext(), "internalQueryParallelQueryMinCollectionSizeBytes", 1};
    assertNotParallelized(collScanSolution());

    QueryKnobGuardForTest bypass{operationContext(), "internalQueryBypassParallelGates", true};
    assertFullyParallelized(collScanSolution());
}

TEST_F(ParallelPlannerTest, BypassParallelGatesKeepsOtherGate) {
    auto enabled = defaultPQConfig();
    QueryKnobGuardForTest bypass{operationContext(), "internalQueryBypassParallelGates", true};

    assertNotParallelized(solutionWithRoot(
        std::make_unique<LimitNode>(scan(), 10, LimitSkipParameterization::Disabled)));
    assertNotParallelized(collScanSolution(),
                          [](auto& find) { find.setHint(BSON("$natural" << 1)); });
    assertNotParallelized(collScanSolution(), nullptr, kMissingNss);
    {
        QueryKnobGuardForTest serial{operationContext(), "internalQueryMaxDegreeOfParallelism", 1};
        assertNotParallelized(collScanSolution());
    }
    {
        QueryKnobGuardForTest enableOff{
            operationContext(), "internalQueryEnableParallelQuery", false};
        assertNotParallelized(collScanSolution());
    }
}

TEST_F(ParallelPlannerTest, DeclinesMissingCollections) {
    auto enabled = defaultPQConfig();
    assertNotParallelized(collScanSolution(), nullptr, kMissingNss);
}

TEST_F(ParallelPlannerTest, AttachesAParallelPlanAndKeepsTheSerialRoot) {
    auto enabled = defaultPQConfig();
    auto serial = collScanSolution();
    const auto serialRoot = serial->root();
    const auto serialHash = serial->hash();

    auto solution = addParallelPlan(std::move(serial));

    ASSERT_TRUE(solution->hasParallelRoot());
    ASSERT_EQ(solution->parallelRoot()->getType(), STAGE_EXCHANGE);
    ASSERT_EQ(solution->parallelRoot()->children[0]->getType(), STAGE_COLLSCAN);
    ASSERT_EQ(solution->root(), serialRoot);
    ASSERT_EQ(solution->root()->getType(), STAGE_COLLSCAN);
    ASSERT_EQ(solution->hash(), serialHash);
}

TEST_F(ParallelPlannerTest, OnlyTheParallelPlanIsAnnotatedWithPhysicalProperties) {
    auto enabled = defaultPQConfig();
    auto solution = addParallelPlan(solutionWithRoot(matchOver(scan())));
    ASSERT_TRUE(solution->hasParallelRoot());

    // The serial plan is untouched.
    ASSERT_FALSE(solution->root()->physicalProps.has_value());
    ASSERT_FALSE(solution->root()->children[0]->physicalProps.has_value());

    // Every node of the parallel plan has a distribution.
    for (const QuerySolutionNode* node = solution->parallelRoot(); node;
         node = node->children.empty() ? nullptr : node->children[0].get()) {
        ASSERT_TRUE(node->physicalProps.has_value()) << nodeStageTypeToString(node);
    }
}

TEST_F(ParallelPlannerTest, DeclinedQueriesComeBackUnchanged) {
    auto serial = collScanSolution();
    const auto serialRoot = serial->root();

    auto solution = addParallelPlan(std::move(serial));

    ASSERT_FALSE(solution->hasParallelRoot());
    ASSERT_EQ(solution->root(), serialRoot);
}

TEST_F(ParallelPlannerTest, DeclinesSolutionsExtendedWithAPipeline) {
    auto enabled = defaultPQConfig();
    auto solution = collScanSolution();
    solution->extendWith(std::make_unique<MatchNode>(
        std::make_unique<SentinelNode>(), std::make_unique<AlwaysTrueMatchExpression>()));
    ASSERT_TRUE(solution->hasExtension());
    assertNotParallelized(std::move(solution));
}

TEST_F(ParallelPlannerTest, ParallelCollScanIsTheDecisionAfterPassingTheHeuristicGates) {
    auto enabled = defaultPQConfig();
    auto solution = addParallelPlan(collScanSolution());
    ASSERT_TRUE(solution->hasParallelRoot());
    ASSERT_TRUE(solution->parallelPlanExplain().has_value());
    ASSERT(solution->parallelPlanExplain()->decision == ParallelPlanDecision::kParallel);
    ASSERT(solution->parallelPlanExplain()->reason == ParallelPlanReason::kPassedHeuristicGates);
}

TEST_F(ParallelPlannerTest, RecordsWhenParallelQueryIsDisabled) {
    assertSerialPlan(*addParallelPlan(collScanSolution()), Reason::kQueryKnob);
}

TEST_F(ParallelPlannerTest, RecordsWhenMaxDegreeOfParallelismIsNotGreaterThanOne) {
    auto enabled = defaultPQConfig();
    unittest::ServerParameterGuard serial{"internalQueryMaxDegreeOfParallelism", 1};
    assertSerialPlan(*addParallelPlan(collScanSolution()), Reason::kQueryKnob);
}

TEST_F(ParallelPlannerTest, RecordsWhenCollectionIsBelowTheMinimumSize) {
    auto enabled = defaultPQConfig();
    unittest::ServerParameterGuard minSize{"internalQueryParallelQueryMinCollectionSizeBytes", 1};
    assertSerialPlan(*addParallelPlan(collScanSolution()), Reason::kCollectionSize);
}

TEST_F(ParallelPlannerTest, RecordsWhenCollectionDoesNotExist) {
    auto enabled = defaultPQConfig();
    assertSerialPlan(*addParallelPlan(collScanSolution(), nullptr, kMissingNss),
                     Reason::kCollectionSize);
}

TEST_F(ParallelPlannerTest, RecordsWhenSolutionHasNoRoot) {
    auto enabled = defaultPQConfig();
    assertSerialPlan(*addParallelPlan(std::make_unique<QuerySolution>()), Reason::kUnsupportedNode);
}

TEST_F(ParallelPlannerTest, RecordsWhenSolutionIsExtendedWithAPipeline) {
    auto enabled = defaultPQConfig();
    auto solution = collScanSolution();
    solution->extendWith(std::make_unique<MatchNode>(
        std::make_unique<SentinelNode>(), std::make_unique<AlwaysTrueMatchExpression>()));
    assertSerialPlan(*addParallelPlan(std::move(solution)), Reason::kUnsupportedNode);
}

TEST_F(ParallelPlannerTest, RecordsWhenAPlanNodeDisallowsParallelism) {
    auto enabled = defaultPQConfig();
    // A limit, or a sort that carries one, bounds how much of the collection is read, so any plan
    // containing one stays serial.
    assertSerialPlan(*addParallelPlan(solutionWithRoot(std::make_unique<LimitNode>(
                         scan(), 10, LimitSkipParameterization::Disabled))),
                     Reason::kUnsupportedNode);
    assertSerialPlan(*addParallelPlan(solutionWithRoot(
                         std::make_unique<SortNodeDefault>(scan(),
                                                           BSON("a" << 1),
                                                           /*limit=*/10,
                                                           LimitSkipParameterization::Disabled,
                                                           /*maxMemoryUsageBytes=*/1024 * 1024))),
                     Reason::kUnsupportedNode);
}

TEST_F(ParallelPlannerTest, RecordsWhenAccessPathIsNotParallelEligible) {
    auto enabled = defaultPQConfig();
    assertSerialPlan(*addParallelPlan(collScanSolution([](auto& scan) { scan.tailable = true; })),
                     Reason::kUnsupportedNode);
    assertSerialPlan(*addParallelPlan(collScanSolution([](auto& scan) { scan.direction = -1; })),
                     Reason::kUnsupportedNode);
}

TEST_F(ParallelPlannerTest, RecordsWhenQuerySettingsAreApplied) {
    auto enabled = defaultPQConfig();
    querySettingsApplied = true;
    assertSerialPlan(*addParallelPlan(collScanSolution()), Reason::kRequiresNaturalOrder);
}

TEST_F(ParallelPlannerTest, RecordsWhenNaturalOrderIsRequested) {
    auto enabled = defaultPQConfig();
    assertSerialPlan(*addParallelPlan(collScanSolution(),
                                      [](auto& find) { find.setHint(BSON("$natural" << 1)); }),
                     Reason::kRequiresNaturalOrder);
    assertSerialPlan(*addParallelPlan(collScanSolution(),
                                      [](auto& find) { find.setSort(BSON("$natural" << 1)); }),
                     Reason::kRequiresNaturalOrder);
}

TEST_F(ParallelPlannerTest, RecordsWhenSingleBatchIsRequested) {
    auto enabled = defaultPQConfig();
    assertSerialPlan(
        *addParallelPlan(collScanSolution(), [](auto& find) { find.setSingleBatch(true); }),
        Reason::kSingleBatch);
}

TEST_F(ParallelPlannerTest, RecordsWhenReadConcernIsLinearizable) {
    auto enabled = defaultPQConfig();
    repl::ReadConcernArgs::get(operationContext()) = repl::ReadConcernArgs::kLinearizable;
    assertSerialPlan(*addParallelPlan(collScanSolution()), Reason::kLinearizableReadConcern);

    repl::ReadConcernArgs::get(operationContext()) = repl::ReadConcernArgs::kMajority;
    assertFullyParallelized(collScanSolution());
}

TEST_F(ParallelPlannerTest, RecordsWhenTheCollectionIsCapped) {
    // A capped collection returns documents in insertion order without a sort, which a parallel
    // plan would not preserve.
    auto enabled = defaultPQConfig();
    assertSerialPlan(*addParallelPlan(collScanSolution(), nullptr, kCappedNss),
                     Reason::kRequiresNaturalOrder);
}

TEST_F(ParallelPlannerTest, ReplacingTheRootClearsTheDeclineReason) {
    auto solution = addParallelPlan(collScanSolution());
    ASSERT_TRUE(solution->parallelPlanExplain().has_value());
    solution->setRoot(std::make_unique<CollectionScanNode>());
    ASSERT_FALSE(solution->parallelPlanExplain().has_value());
}

}  // namespace
}  // namespace mongo::parallelism_planner
