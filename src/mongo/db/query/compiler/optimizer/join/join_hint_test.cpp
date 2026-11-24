// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/db/query/compiler/optimizer/join/hint.h"
#include "mongo/db/query/compiler/optimizer/join/join_graph.h"
#include "mongo/db/query/compiler/optimizer/join/join_plan.h"
#include "mongo/db/query/compiler/optimizer/join/plan_enumerator.h"
#include "mongo/db/query/compiler/optimizer/join/unit_test_helpers.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/golden_test.h"
#include "mongo/unittest/unittest.h"

namespace mongo::join_ordering {

DEATH_TEST(PerSubsetLevelEnumerationModeDeathTest, NoModes, "11391600") {
    PerSubsetLevelEnumerationMode(std::vector<SubsetLevelMode>{});
}
DEATH_TEST(PerSubsetLevelEnumerationModeDeathTest, FirstModeLevelNotZero, "11391600") {
    PerSubsetLevelEnumerationMode({{1, PlanEnumerationMode::ALL}});
}
DEATH_TEST(PerSubsetLevelEnumerationModeDeathTest, SameModeConsecutively, "11391600") {
    PerSubsetLevelEnumerationMode({{0, PlanEnumerationMode::ALL}, {1, PlanEnumerationMode::ALL}});
}
DEATH_TEST(PerSubsetLevelEnumerationModeDeathTest, SameModeConsecutively2, "11391600") {
    PerSubsetLevelEnumerationMode({{0, PlanEnumerationMode::ALL},
                                   {3, PlanEnumerationMode::CHEAPEST},
                                   {6, PlanEnumerationMode::CHEAPEST}});
}
DEATH_TEST(PerSubsetLevelEnumerationModeDeathTest, NonAscendingMode, "11391600") {
    PerSubsetLevelEnumerationMode({{0, PlanEnumerationMode::ALL},
                                   {1, PlanEnumerationMode::CHEAPEST},
                                   {1, PlanEnumerationMode::ALL}});
}
DEATH_TEST(PerSubsetLevelEnumerationModeDeathTest, NonAscendingMode2, "11391600") {
    PerSubsetLevelEnumerationMode({{0, PlanEnumerationMode::ALL},
                                   {5, PlanEnumerationMode::CHEAPEST},
                                   {4, PlanEnumerationMode::ALL}});
}
DEATH_TEST(PerSubsetLevelEnumerationModeDeathTest, NonAscendingMode3, "11391600") {
    PerSubsetLevelEnumerationMode({
        {0, PlanEnumerationMode::ALL},
        {2, PlanEnumerationMode::CHEAPEST},
        {4, PlanEnumerationMode::ALL},
        {3, PlanEnumerationMode::CHEAPEST},
    });
}
DEATH_TEST(PerSubsetLevelEnumerationModeDeathTest, HintedWithRepeatedNode, "11391600") {
    PerSubsetLevelEnumerationMode({
        {0, PlanEnumerationMode::CHEAPEST},
        {3,
         PlanEnumerationMode::CHEAPEST,
         JoinHint{.node = 1, .method = JoinMethod::HJ, .isLeftChild = false}},
        {4,
         PlanEnumerationMode::CHEAPEST,
         JoinHint{.node = 2, .method = JoinMethod::HJ, .isLeftChild = true}},
        {5,
         PlanEnumerationMode::CHEAPEST,
         JoinHint{.node = 1, .method = JoinMethod::HJ, .isLeftChild = true}},  // Bad hint.
    });
}
DEATH_TEST(PerSubsetLevelEnumerationModeDeathTest, HintedWithLevelSkip, "11391600") {
    PerSubsetLevelEnumerationMode({
        {0, PlanEnumerationMode::CHEAPEST},
        {3,
         PlanEnumerationMode::CHEAPEST,
         JoinHint{.node = 1, .method = JoinMethod::HJ, .isLeftChild = false}},
        {4,
         PlanEnumerationMode::CHEAPEST,
         JoinHint{.node = 2, .method = JoinMethod::HJ, .isLeftChild = true}},
        {6,
         PlanEnumerationMode::CHEAPEST,
         JoinHint{.node = 3, .method = JoinMethod::HJ, .isLeftChild = true}},  // Bad hint.
    });
}
DEATH_TEST(PerSubsetLevelEnumerationModeDeathTest, DuplicateMethodHints, "11391600") {
    PerSubsetLevelEnumerationMode({
        {0,
         PlanEnumerationMode::ALL,
         JoinHint{.node = boost::none, .method = JoinMethod::INLJ, .isLeftChild = boost::none}},
        {1,
         PlanEnumerationMode::ALL,
         JoinHint{.node = boost::none, .method = JoinMethod::INLJ, .isLeftChild = boost::none}},
    });
}

TEST(JoinHintParseTest, NodeOutOfRangeFailsToParse) {
    // A node id must be a valid index into the NodeSet bitset, i.e. in range
    // [0, kHardMaxNodesInJoin). Out-of-range ids that are otherwise valid int32s must be rejected
    // at parse time rather than crashing the bitset.
    ASSERT_THROWS_CODE(JoinHint::fromBSON(BSON("node" << -1)), DBException, 12016305);
    ASSERT_THROWS_CODE(JoinHint::fromBSON(BSON("node" << static_cast<int>(kHardMaxNodesInJoin))),
                       DBException,
                       12016305);
    ASSERT_THROWS_CODE(JoinHint::fromBSON(BSON("node" << 1000000)), DBException, 12016305);
}

TEST(JoinHintParseTest, NodeInRangeParses) {
    // The largest in-range node id (kHardMaxNodesInJoin - 1) must parse successfully.
    auto hint = JoinHint::fromBSON(BSON("node" << static_cast<int>(kHardMaxNodesInJoin - 1)));
    ASSERT_TRUE(hint.node.has_value());
    ASSERT_EQ(*hint.node, kHardMaxNodesInJoin - 1);
}

TEST(JoinHintParseTest, OutOfRangeNodeInEnumerationStrategyFailsToParse) {
    // Reproduces the parser path exercised by $_internalJoinHint: an out-of-range node hint must
    // surface as a clean uassert instead of a std::out_of_range from the NodeSet bitset.
    auto spec =
        BSON("perSubsetLevelMode" << BSON_ARRAY(
                 BSON("level" << 0 << "mode"
                              << "CHEAPEST"
                              << "hint" << BSON("node" << static_cast<int>(kHardMaxNodesInJoin)))));
    ASSERT_THROWS_CODE(EnumerationStrategy::fromBSON(spec), DBException, 12016305);
}

TEST(JoinHintParseTest, JoinMethodsRoundTrip) {
    EnabledJoinMethods enabledJoinMethods = EnabledJoinMethods::only(JoinMethod::NLJ);
    EnumerationStrategy strat =
        EnumerationStrategy::make(PlanTreeShape::ZIG_ZAG,
                                  PerSubsetLevelEnumerationMode(PlanEnumerationMode::CHEAPEST),
                                  enabledJoinMethods,
                                  /*enableHJOrderPruning=*/false);

    // 'joinMethods' is only serialized when some method is disabled, and round-trips.
    auto bson = strat.toBSON();
    ASSERT_BSONOBJ_EQ(bson, EnumerationStrategy::fromBSON(bson).toBSON());
    ASSERT_EQ(EnumerationStrategy::fromBSON(bson).joinMethods, enabledJoinMethods);

    // All methods enabled by default: the field is omitted entirely.
    EnabledJoinMethods allEnabled;
    ASSERT_EQ(EnumerationStrategy::fromBSON(BSON("planShape" << "zigZag")).joinMethods, allEnabled);

    // The 'joinMethods' field must be an object of booleans.
    ASSERT_THROWS_CODE(
        EnumerationStrategy::fromBSON(BSON("joinMethods" << 1)), DBException, 12380760);
    ASSERT_THROWS_CODE(EnumerationStrategy::fromBSON(BSON("joinMethods" << BSON("hashJoin" << 1))),
                       DBException,
                       12380761);
    ASSERT_THROWS_CODE(
        EnumerationStrategy::fromBSON(BSON("joinMethods" << BSON("sortMergeJoin" << true))),
        DBException,
        12380763);
}

TEST(JoinHintParseTest, EnumerationStrategyDropsAllJoinMethodsDisabled) {
    EnabledJoinMethods allDisabled;
    allDisabled.unset(JoinMethod::HJ).unset(JoinMethod::NLJ).unset(JoinMethod::INLJ);
    auto strat =
        EnumerationStrategy::make(PlanTreeShape::LEFT_DEEP,
                                  PerSubsetLevelEnumerationMode(PlanEnumerationMode::CHEAPEST),
                                  allDisabled,
                                  /*enableHJOrderPruning=*/false);
    ASSERT(strat.joinMethods.all());
    ASSERT_EQ(planShapeToString(strat.planShape), "leftDeep");
}

TEST(JoinHintParseTest, EnumerationStrategyDropsDisabledHJWithRightDeepShape) {
    EnabledJoinMethods noHJ;
    noHJ.unset(JoinMethod::HJ);
    auto strat =
        EnumerationStrategy::make(PlanTreeShape::RIGHT_DEEP,
                                  PerSubsetLevelEnumerationMode(PlanEnumerationMode::CHEAPEST),
                                  noHJ,
                                  /*enableHJOrderPruning=*/false);
    ASSERT(strat.joinMethods.all());
    ASSERT_EQ(planShapeToString(strat.planShape), "zigZag");
}

TEST(JoinHintParseTest, EnumerationStrategyDropsDisabledHJAndINLJWithRightDeepShape) {
    auto strat =
        EnumerationStrategy::make(PlanTreeShape::RIGHT_DEEP,
                                  PerSubsetLevelEnumerationMode(PlanEnumerationMode::CHEAPEST),
                                  EnabledJoinMethods::only(JoinMethod::NLJ),
                                  /*enableHJOrderPruning=*/false);
    ASSERT(strat.joinMethods.all());
    ASSERT_EQ(planShapeToString(strat.planShape), "zigZag");
}

TEST(JoinHintParseTest, EnumerationStrategyDropsDisabledHJAndNLJWithRightDeepShape) {
    auto strat =
        EnumerationStrategy::make(PlanTreeShape::RIGHT_DEEP,
                                  PerSubsetLevelEnumerationMode(PlanEnumerationMode::CHEAPEST),
                                  EnabledJoinMethods::only(JoinMethod::INLJ),
                                  /*enableHJOrderPruning=*/false);
    ASSERT(strat.joinMethods.all());
    ASSERT_EQ(planShapeToString(strat.planShape), "zigZag");
}

TEST(JoinHintParseTest, EnumerationStrategyKeepsNonConflictingSettings) {
    EnabledJoinMethods noHJ;
    noHJ.unset(JoinMethod::HJ);
    auto strat =
        EnumerationStrategy::make(PlanTreeShape::LEFT_DEEP,
                                  PerSubsetLevelEnumerationMode(PlanEnumerationMode::CHEAPEST),
                                  noHJ,
                                  /*enableHJOrderPruning=*/false);
    ASSERT_EQ(strat.joinMethods, noHJ);
    ASSERT_EQ(planShapeToString(strat.planShape), "leftDeep");
}

class JoinPlanEnumeratorHintingTest : public JoinOrderingTestFixture {
public:
    void validateEnumerationStrategySerialization(const EnumerationStrategy& strat) {
        if (!_goldenCtx) {
            // Initialize if not yet initialized.
            _goldenCtx = std::make_unique<unittest::GoldenTestContext>(&goldenTestConfig);
        }
        auto bson = strat.toBSON();
        _goldenCtx->outStream() << tojson(bson, ExtendedCanonicalV2_0_0, /* pretty */ true)
                                << std::endl;
        auto parsed = EnumerationStrategy::fromBSON(bson);
        // Ensure round-trip parsing works. Golden-testing this ensures it doesn't change.
        ASSERT_BSONOBJ_EQ(bson, parsed.toBSON());
    }

    PlanEnumeratorContext makeEnumeratorContext(const JoinReorderingContext& ctx,
                                                EnumerationStrategy strategy) {
        // Test serialization while we're here.
        validateEnumerationStrategySerialization(strategy);
        return {ctx, nullptr, nullptr, std::move(strategy)};
    }

    void validatePlanWasHintedCorrectly(const JoinReorderingContext& jCtx,
                                        EnumerationStrategy strat) {
        // Note: copy 'strat' here so we can compare it with the plan we get.
        auto ctx = makeEnumeratorContext(jCtx, strat);
        ctx.enumerateJoinSubsets();
        const auto& registry = ctx.registry();

        // Validate we have all base nodes.
        auto it = strat.mode.begin();
        ASSERT_EQ(it.get().mode(), PlanEnumerationMode::CHEAPEST);
        ASSERT(it.get().specifiesHint());
        const auto firstHintNode = it.get().baseNode();
        ASSERT_EQ(ctx.getSubsets(0).size(), jCtx.joinGraph.numNodes());
        for (const auto& s : ctx.getSubsets(0)) {
            // We may have a base node AND an INLJ node.
            ASSERT_LTE(s.plans.size(), 2);
            ASSERT(registry.isOfType<BaseNode>(s.plans[0]));
            ASSERT_EQ(registry.getAs<BaseNode>(s.plans[0]).node, s.getNodeId());
            if (s.plans.size() > 1) {
                ASSERT(registry.isOfType<INLJRHSNode>(s.plans[1]));
                ASSERT_EQ(registry.getAs<INLJRHSNode>(s.plans[1]).node, s.getNodeId());
            }
        }
        it.next();

        // Validate we have exactly one subset and one join node per subset per level after this.
        // Furthermore, ensure that each such plan matches its corresponding hint.
        for (size_t i = 1; i < jCtx.joinGraph.numNodes(); i++) {
            const auto& nxt = it.get();
            ASSERT_EQ(nxt.mode(), PlanEnumerationMode::CHEAPEST);
            ASSERT(nxt.specifiesHint());

            const auto& s = ctx.getSubsets(i);
            ASSERT_EQ(s.size(), 1);
            ASSERT_EQ(s[0].plans.size(), 1);
            ASSERT(registry.isOfType<JoiningNode>(s[0].plans[0]));
            const auto& j = registry.getAs<JoiningNode>(s[0].plans[0]);
            ASSERT_EQ(j.method, nxt.method());

            if (nxt.baseNodeOnLeft()) {
                // Only a HJ can have a left child be a base collection access.
                ASSERT(j.method == JoinMethod::HJ);
            }

            const JoinPlanNodeId child = nxt.baseNodeOnLeft() ? j.left : j.right;
            if (j.method != JoinMethod::INLJ) {
                ASSERT(registry.isOfType<BaseNode>(child));
                ASSERT_EQ(registry.getAs<BaseNode>(child).node, nxt.baseNode());
            } else {
                ASSERT(registry.isOfType<INLJRHSNode>(child));
                ASSERT_EQ(registry.getAs<INLJRHSNode>(child).node, nxt.baseNode());
            }

            if (i == 1) {
                // Validate both children of node for the join level.
                const JoinPlanNodeId otherChild = nxt.baseNodeOnLeft() ? j.right : j.left;
                if (j.method != JoinMethod::INLJ || !nxt.baseNodeOnLeft()) {
                    ASSERT(registry.isOfType<BaseNode>(otherChild));
                    ASSERT_EQ(registry.getAs<BaseNode>(otherChild).node, firstHintNode);
                } else {
                    ASSERT(registry.isOfType<INLJRHSNode>(otherChild));
                    ASSERT_EQ(registry.getAs<INLJRHSNode>(otherChild).node, firstHintNode);
                }
            }

            it.next();
        }
    }

    void assertFailsToEnumerate(const JoinReorderingContext& jCtx,
                                const EnumerationStrategy& strategy) {
        auto ctx = makeEnumeratorContext(jCtx, strategy);
        ctx.enumerateJoinSubsets();
        ASSERT_FALSE(ctx.enumerationSuccessful());
    }

private:
    std::unique_ptr<unittest::GoldenTestContext> _goldenCtx;
};

TEST_F(JoinPlanEnumeratorHintingTest, MultiEnumerationModes) {
    initGraph(3);
    graph.addSimpleEqualityEdge(NodeId(0), NodeId(1), 0, 1);
    graph.addSimpleEqualityEdge(NodeId(0), NodeId(2), 0, 2);
    graph.addSimpleEqualityEdge(NodeId(1), NodeId(2), 1, 2);

    auto jCtx = makeContext();
    {
        auto ctx =
            makeEnumeratorContext(jCtx,
                                  EnumerationStrategy::make(PlanTreeShape::ZIG_ZAG,
                                                            PerSubsetLevelEnumerationMode(
                                                                {{0, PlanEnumerationMode::ALL},
                                                                 {1, PlanEnumerationMode::CHEAPEST},
                                                                 {2, PlanEnumerationMode::ALL}}),
                                                            {},
                                                            false));
        ctx.enumerateJoinSubsets();
        ASSERT_TRUE(ctx.enumerationSuccessful());

        auto& level0 = ctx.getSubsets(0);
        // 3 nodes => 3 base collection accesses (regardless of mode).
        ASSERT_EQ(level0.size(), 3);
        for (auto& subset : level0) {
            ASSERT_EQ(subset.plans.size(), 1);
        }

        auto& level1 = ctx.getSubsets(1);
        ASSERT_EQ(level1.size(), 3);
        size_t totalPlans = 0;
        for (auto& subset : level1) {
            // Use cheapest enumeration mode => our "best plan" is always the last one enumerated.
            // Depending on what's cheapest, we may have more/fewer plans. In this case, however, we
            // enumerate the best plan first, so we only have one per subset.
            ASSERT_EQ(subset.plans.size(), 1);
            totalPlans += subset.plans.size();
        }
        // In all-plans enumeration mode, we would expect more plans.
        ASSERT_EQ(totalPlans, 3);

        auto& level2 = ctx.getSubsets(2);
        ASSERT_EQ(level2.size(), 1);  // Only one subset left.
        // Use ALL enumeration mode => every pair of plans generates 2HJ + 1NLJ (RHS must be
        // base collection for NLJ), and we can enumerate all pairs of plans.
        ASSERT_EQ(level2[0].plans.size(), 3 * totalPlans * (totalPlans - 1) / 2);
    }

    {
        auto ctx = makeEnumeratorContext(
            jCtx,
            EnumerationStrategy::make(
                PlanTreeShape::ZIG_ZAG,
                PerSubsetLevelEnumerationMode({{0, PlanEnumerationMode::CHEAPEST},
                                               {1, PlanEnumerationMode::ALL},
                                               {2, PlanEnumerationMode::CHEAPEST}}),
                {},
                false));
        ctx.enumerateJoinSubsets();
        ASSERT_TRUE(ctx.enumerationSuccessful());

        auto& level0 = ctx.getSubsets(0);
        // 3 nodes => 3 base collection accesses (regardless of mode).
        ASSERT_EQ(level0.size(), 3);
        for (auto& subset : level0) {
            ASSERT_EQ(subset.plans.size(), 1);
        }

        auto& level1 = ctx.getSubsets(1);
        ASSERT_EQ(level1.size(), 3);
        for (auto& subset : level1) {
            // Enumerate up to 2HJ + 2NLJ per subset.
            ASSERT_EQ(subset.plans.size(), 4);
        }

        auto& level2 = ctx.getSubsets(2);
        ASSERT_EQ(level2.size(), 1);  // Only one subset left.
        // Use CHEAPEST enumeration mode => best plan is always the last one we enumerated.
        ASSERT_EQ(level2[0].plans.size(), level2[0].bestPlanIndex + 1);
    }

    {
        auto ctx =
            makeEnumeratorContext(jCtx,
                                  EnumerationStrategy::make(PlanTreeShape::ZIG_ZAG,
                                                            PerSubsetLevelEnumerationMode(
                                                                {{0, PlanEnumerationMode::CHEAPEST},
                                                                 {2, PlanEnumerationMode::ALL}}),
                                                            {},
                                                            false));
        ctx.enumerateJoinSubsets();
        ASSERT_TRUE(ctx.enumerationSuccessful());

        auto& level0 = ctx.getSubsets(0);
        // 3 nodes => 3 base collection accesses (regardless of mode).
        ASSERT_EQ(level0.size(), 3);
        for (auto& subset : level0) {
            ASSERT_EQ(subset.plans.size(), 1);
        }

        auto& level1 = ctx.getSubsets(1);
        ASSERT_EQ(level1.size(), 3);
        size_t totalPlans = 0;
        for (auto& subset : level1) {
            ASSERT_EQ(subset.plans.size(), 1);
            totalPlans += subset.plans.size();
        }
        ASSERT_EQ(totalPlans, 3);

        auto& level2 = ctx.getSubsets(2);
        ASSERT_EQ(level2.size(), 1);  // Only one subset left.
        // Use ALL enumeration mode => every pair of plans generates 2HJ + 1NLJ (RHS must be
        // base collection for NLJ), and we can enumerate all pairs of plans.
        ASSERT_EQ(level2[0].plans.size(), 3 * totalPlans * (totalPlans - 1) / 2);
    }

    {
        auto ctx = makeEnumeratorContext(
            jCtx,
            EnumerationStrategy::make(
                PlanTreeShape::ZIG_ZAG,
                PerSubsetLevelEnumerationMode(
                    {{0, PlanEnumerationMode::ALL}, {2, PlanEnumerationMode::CHEAPEST}}),
                {},
                false));
        ctx.enumerateJoinSubsets();

        auto& level0 = ctx.getSubsets(0);
        // 3 nodes => 3 base collection accesses (regardless of mode).
        ASSERT_EQ(level0.size(), 3);
        for (auto& subset : level0) {
            ASSERT_EQ(subset.plans.size(), 1);
        }

        auto& level1 = ctx.getSubsets(1);
        ASSERT_EQ(level1.size(), 3);
        for (auto& subset : level1) {
            // ALL => enumerate 2HJ + 2NLJ per subset.
            ASSERT_EQ(subset.plans.size(), 4);
        }

        auto& level2 = ctx.getSubsets(2);
        ASSERT_EQ(level2.size(), 1);  // Only one subset left.
        // Best plan must be last plan enumerated.
        ASSERT_EQ(level2[0].plans.size(), level2[0].bestPlanIndex + 1);
    }
}

TEST_F(JoinPlanEnumeratorHintingTest, HintedEnumeration) {
    initGraph(3);
    graph.addSimpleEqualityEdge(NodeId(0), NodeId(1), 0, 1);
    graph.addSimpleEqualityEdge(NodeId(0), NodeId(2), 0, 2);
    graph.addSimpleEqualityEdge(NodeId(1), NodeId(2), 1, 2);

    auto jCtx = makeContext();
    validatePlanWasHintedCorrectly(
        jCtx,
        EnumerationStrategy::make(
            PlanTreeShape::ZIG_ZAG,
            PerSubsetLevelEnumerationMode({
                {0,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 1, .method = JoinMethod::HJ, .isLeftChild = true}},
                {1,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 2, .method = JoinMethod::NLJ, .isLeftChild = false}},
                {2,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 0, .method = JoinMethod::HJ, .isLeftChild = true}},
            }),
            {},
            false));

    validatePlanWasHintedCorrectly(
        jCtx,
        EnumerationStrategy::make(
            PlanTreeShape::LEFT_DEEP,
            PerSubsetLevelEnumerationMode({
                {0,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 0, .method = JoinMethod::NLJ, .isLeftChild = false}},
                {1,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 2, .method = JoinMethod::HJ, .isLeftChild = false}},
                {2,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 1, .method = JoinMethod::NLJ, .isLeftChild = false}},
            }),
            {},
            false));

    // Can't enumerate INLJ without index information.
    assertFailsToEnumerate(
        jCtx,
        EnumerationStrategy::make(
            PlanTreeShape::LEFT_DEEP,
            PerSubsetLevelEnumerationMode({
                {0,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 0, .method = JoinMethod::NLJ, .isLeftChild = false}},
                {1,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 2, .method = JoinMethod::NLJ, .isLeftChild = false}},
                {2,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 1, .method = JoinMethod::INLJ, .isLeftChild = false}},
            }),
            {},
            false));

    // Can't enumerate a LEFT_DEEP plan in RIGHT_DEEP mode.
    assertFailsToEnumerate(
        jCtx,
        EnumerationStrategy::make(
            PlanTreeShape::RIGHT_DEEP,
            PerSubsetLevelEnumerationMode({
                {0,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 0, .method = JoinMethod::NLJ, .isLeftChild = false}},
                {1,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 2, .method = JoinMethod::NLJ, .isLeftChild = false}},
                {2,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 1, .method = JoinMethod::NLJ, .isLeftChild = false}},
            }),
            {},
            false));
}

TEST_F(JoinPlanEnumeratorHintingTest, HintedEnumerationINLJ) {
    initGraph(2, /*withIndexes=*/true);
    graph.addSimpleEqualityEdge(NodeId(0), NodeId(1), 0, 1);

    auto jCtx = makeContext();
    validatePlanWasHintedCorrectly(
        jCtx,
        EnumerationStrategy::make(
            PlanTreeShape::ZIG_ZAG,
            PerSubsetLevelEnumerationMode({
                {0,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 0, .method = JoinMethod::INLJ, .isLeftChild = true}},
                {1,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 1, .method = JoinMethod::INLJ, .isLeftChild = false}},
            }),
            {},
            false));
    validatePlanWasHintedCorrectly(
        jCtx,
        EnumerationStrategy::make(
            PlanTreeShape::RIGHT_DEEP,
            PerSubsetLevelEnumerationMode({
                {0,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 1, .method = JoinMethod::INLJ, .isLeftChild = false}},
                {1,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 0, .method = JoinMethod::INLJ, .isLeftChild = false}},
            }),
            {},
            false));

    assertFailsToEnumerate(
        jCtx,
        EnumerationStrategy::make(
            PlanTreeShape::LEFT_DEEP,
            PerSubsetLevelEnumerationMode({
                {0,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 0, .method = JoinMethod::NLJ, .isLeftChild = false}},
                {1,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 2, .method = JoinMethod::NLJ, .isLeftChild = false}},
                {2,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 1, .method = JoinMethod::NLJ, .isLeftChild = false}},
            }),
            {},
            false));
}

TEST_F(JoinPlanEnumeratorHintingTest, HintedEnumerationNoContradictoryShapes) {
    initGraph(3, /*withIndexes=*/true);
    graph.addSimpleEqualityEdge(NodeId(0), NodeId(1), 0, 1);
    graph.addSimpleEqualityEdge(NodeId(1), NodeId(2), 1, 2);
    graph.addSimpleEqualityEdge(NodeId(0), NodeId(2), 0, 2);

    auto jCtx = makeContext();
    // Can't enumerate an INLJ-only plan if base nodes all on left.
    assertFailsToEnumerate(
        jCtx,
        EnumerationStrategy::make(
            PlanTreeShape::ZIG_ZAG,
            PerSubsetLevelEnumerationMode({
                {0,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 0, .method = JoinMethod::INLJ, .isLeftChild = true}},
                {1,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 2, .method = JoinMethod::INLJ, .isLeftChild = true}},
                {2,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 1, .method = JoinMethod::INLJ, .isLeftChild = true}},
            }),
            {},
            false));
    // If we set the shape, we still can't enumerate if contradicts with 'isLeftChild'.
    assertFailsToEnumerate(
        jCtx,
        EnumerationStrategy::make(
            PlanTreeShape::LEFT_DEEP,
            PerSubsetLevelEnumerationMode({
                {0,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 0, .method = JoinMethod::HJ, .isLeftChild = true}},
                {1,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 2, .method = JoinMethod::HJ, .isLeftChild = true}},
                {2,
                 PlanEnumerationMode::CHEAPEST,
                 JoinHint{.node = 1, .method = JoinMethod::HJ, .isLeftChild = true}},
            }),
            {},
            false));
}

template <typename LeftNodeType, typename RightNodeType>
std::pair<std::reference_wrapper<const LeftNodeType>, std::reference_wrapper<const RightNodeType>>
assertJoinShapeAndGetChildNodes(const PlanEnumeratorContext& ctx,
                                const JoiningNode& jn,
                                JoinMethod method) {
    const auto& registry = ctx.registry();
    ASSERT_EQ(jn.method, method);

    auto l = jn.left;
    auto r = jn.right;
    ASSERT_TRUE(registry.isOfType<LeftNodeType>(l));
    ASSERT_TRUE(registry.isOfType<RightNodeType>(r));

    return {registry.getAs<LeftNodeType>(l), registry.getAs<RightNodeType>(r)};
}

template <typename LeftNodeType, typename RightNodeType>
std::pair<std::reference_wrapper<const LeftNodeType>, std::reference_wrapper<const RightNodeType>>
assertJoinShapeAndGetChildNodes(const PlanEnumeratorContext& ctx,
                                JoinPlanNodeId j,
                                JoinMethod method) {
    const auto& registry = ctx.registry();
    ASSERT_TRUE(registry.isOfType<JoiningNode>(j));
    auto jn = registry.getAs<JoiningNode>(j);
    return assertJoinShapeAndGetChildNodes<LeftNodeType, RightNodeType>(ctx, jn, method);
}

TEST_F(JoinPlanEnumeratorHintingTest, WildcardEnumerationHinting) {
    initGraph(2, /*withIndexes=*/true);
    graph.addSimpleEqualityEdge(NodeId(0), NodeId(1), 0, 1);

    auto jCtx = makeContext();
    {
        auto ctx = makeEnumeratorContext(
            jCtx,
            EnumerationStrategy::make(
                PlanTreeShape::ZIG_ZAG,
                PerSubsetLevelEnumerationMode({{0,
                                                PlanEnumerationMode::ALL,
                                                JoinHint{.node = boost::none,
                                                         .method = JoinMethod::INLJ,
                                                         .isLeftChild = boost::none}}}),
                {},
                false));
        ctx.enumerateJoinSubsets();
        ASSERT_TRUE(ctx.enumerationSuccessful());

        // Validate that we get exactly 2 INLJ plans for the last subset.
        const auto& subsets = ctx.getSubsets(1);
        ASSERT_EQ(subsets.size(), 1);
        ASSERT_EQ(subsets[0].plans.size(), 2);

        auto [l0, r0] = assertJoinShapeAndGetChildNodes<BaseNode, INLJRHSNode>(
            ctx, subsets[0].plans[0], JoinMethod::INLJ);
        auto [l1, r1] = assertJoinShapeAndGetChildNodes<BaseNode, INLJRHSNode>(
            ctx, subsets[0].plans[1], JoinMethod::INLJ);

        // Ensure they represent a different order.
        ASSERT_EQ(l1.get().node, r0.get().node);
        ASSERT_EQ(l0.get().node, r1.get().node);
        ASSERT_NE(l0.get().node, r0.get().node);
    }

    // HJ version.
    {
        auto ctx = makeEnumeratorContext(
            jCtx,
            EnumerationStrategy::make(
                PlanTreeShape::ZIG_ZAG,
                PerSubsetLevelEnumerationMode({{0,
                                                PlanEnumerationMode::ALL,
                                                JoinHint{.node = boost::none,
                                                         .method = JoinMethod::HJ,
                                                         .isLeftChild = boost::none}}}),
                {},
                false));
        ctx.enumerateJoinSubsets();
        ASSERT_TRUE(ctx.enumerationSuccessful());

        // Validate that we get exactly 2 HJ plans for the last subset.
        const auto& subsets = ctx.getSubsets(1);
        ASSERT_EQ(subsets.size(), 1);
        ASSERT_EQ(subsets[0].plans.size(), 2);

        auto [l0, r0] = assertJoinShapeAndGetChildNodes<BaseNode, BaseNode>(
            ctx, subsets[0].plans[0], JoinMethod::HJ);
        auto [l1, r1] = assertJoinShapeAndGetChildNodes<BaseNode, BaseNode>(
            ctx, subsets[0].plans[1], JoinMethod::HJ);

        // Ensure they represent a different order.
        ASSERT_EQ(l1.get().node, r0.get().node);
        ASSERT_EQ(l0.get().node, r1.get().node);
        ASSERT_NE(l0.get().node, r0.get().node);
    }

    // NLJ version.
    {
        auto ctx = makeEnumeratorContext(
            jCtx,
            EnumerationStrategy::make(
                PlanTreeShape::ZIG_ZAG,
                PerSubsetLevelEnumerationMode({{0,
                                                PlanEnumerationMode::ALL,
                                                JoinHint{.node = boost::none,
                                                         .method = JoinMethod::NLJ,
                                                         .isLeftChild = boost::none}}}),
                {},
                false));
        ctx.enumerateJoinSubsets();
        ASSERT_TRUE(ctx.enumerationSuccessful());

        // Validate that we get exactly 2 NLJ plans for the last subset.
        const auto& subsets = ctx.getSubsets(1);
        ASSERT_EQ(subsets.size(), 1);
        ASSERT_EQ(subsets[0].plans.size(), 2);

        auto [l0, r0] = assertJoinShapeAndGetChildNodes<BaseNode, BaseNode>(
            ctx, subsets[0].plans[0], JoinMethod::NLJ);
        auto [l1, r1] = assertJoinShapeAndGetChildNodes<BaseNode, BaseNode>(
            ctx, subsets[0].plans[1], JoinMethod::NLJ);

        // Ensure they represent a different order.
        ASSERT_EQ(l1.get().node, r0.get().node);
        ASSERT_EQ(l0.get().node, r1.get().node);
        ASSERT_NE(l0.get().node, r0.get().node);
    }

    // Choosing a different shape won't matter for the first subset level.
    {
        auto ctx = makeEnumeratorContext(
            jCtx,
            EnumerationStrategy::make(
                PlanTreeShape::LEFT_DEEP,
                PerSubsetLevelEnumerationMode({{0,
                                                PlanEnumerationMode::ALL,
                                                JoinHint{.node = boost::none,
                                                         .method = JoinMethod::NLJ,
                                                         .isLeftChild = boost::none}}}),
                {},
                false));
        ctx.enumerateJoinSubsets();
        ASSERT_TRUE(ctx.enumerationSuccessful());

        // Validate that we get exactly 2 NLJ plans for the last subset.
        const auto& subsets = ctx.getSubsets(1);
        ASSERT_EQ(subsets.size(), 1);
        ASSERT_EQ(subsets[0].plans.size(), 2);

        auto [l0, r0] = assertJoinShapeAndGetChildNodes<BaseNode, BaseNode>(
            ctx, subsets[0].plans[0], JoinMethod::NLJ);
        auto [l1, r1] = assertJoinShapeAndGetChildNodes<BaseNode, BaseNode>(
            ctx, subsets[0].plans[1], JoinMethod::NLJ);

        // Ensure they represent a different order.
        ASSERT_EQ(l1.get().node, r0.get().node);
        ASSERT_EQ(l0.get().node, r1.get().node);
        ASSERT_NE(l0.get().node, r0.get().node);
    }

    // Pick an order, but not an algorithm.
    {
        auto ctx = makeEnumeratorContext(
            jCtx,
            EnumerationStrategy::make(
                PlanTreeShape::LEFT_DEEP,
                PerSubsetLevelEnumerationMode(
                    {{0,
                      PlanEnumerationMode::ALL,
                      JoinHint{.node = 1, .method = boost::none, .isLeftChild = boost::none}},
                     {1,
                      PlanEnumerationMode::ALL,
                      JoinHint{.node = 0, .method = boost::none, .isLeftChild = true}}}),
                {},
                false));
        ctx.enumerateJoinSubsets();
        ASSERT_TRUE(ctx.enumerationSuccessful());

        // Validate that we get exactly 3 plans for the last subset.
        const auto& subsets = ctx.getSubsets(1);
        ASSERT_EQ(subsets.size(), 1);
        ASSERT_EQ(subsets[0].plans.size(), 3);

        auto [l0, r0] = assertJoinShapeAndGetChildNodes<BaseNode, INLJRHSNode>(
            ctx, subsets[0].plans[0], JoinMethod::INLJ);
        auto [l1, r1] = assertJoinShapeAndGetChildNodes<BaseNode, BaseNode>(
            ctx, subsets[0].plans[1], JoinMethod::HJ);
        auto [l2, r2] = assertJoinShapeAndGetChildNodes<BaseNode, BaseNode>(
            ctx, subsets[0].plans[2], JoinMethod::NLJ);

        // Ensure they represent the same order.
        ASSERT_EQ(l1.get().node, l0.get().node);
        ASSERT_EQ(l0.get().node, l2.get().node);
        ASSERT_EQ(r0.get().node, r2.get().node);
        ASSERT_EQ(r1.get().node, r2.get().node);
        ASSERT_NE(l1.get().node, r1.get().node);
    }
}

TEST_F(JoinPlanEnumeratorHintingTest, WildcardEnumeration3Node) {
    initGraph(3, /*withIndexes=*/true);
    graph.addSimpleEqualityEdge(NodeId(0), NodeId(1), 0, 1);
    graph.addSimpleEqualityEdge(NodeId(1), NodeId(2), 0, 1);

    auto jCtx = makeContext();

    // Enumerate only left-deep HJ plans for the given order.
    {
        auto ctx = makeEnumeratorContext(
            jCtx,
            EnumerationStrategy::make(
                PlanTreeShape::LEFT_DEEP,
                PerSubsetLevelEnumerationMode({
                    {0,
                     PlanEnumerationMode::ALL,
                     JoinHint{.node = 2, .method = JoinMethod::HJ, .isLeftChild = boost::none}},
                    {1,
                     PlanEnumerationMode::ALL,
                     JoinHint{.node = 1, .method = JoinMethod::HJ, .isLeftChild = boost::none}},
                    {2,
                     PlanEnumerationMode::ALL,
                     JoinHint{.node = 0, .method = JoinMethod::HJ, .isLeftChild = boost::none}},
                }),
                {},
                false));
        ctx.enumerateJoinSubsets();
        ASSERT_TRUE(ctx.enumerationSuccessful());

        // Validate that we get exactly 2 plans for the last subset, since we haven't specified
        // whether node 1 is on the left.
        const auto& subsets = ctx.getSubsets(2);
        ASSERT_EQ(subsets.size(), 1);
        ASSERT_EQ(subsets[0].plans.size(), 2);

        // Check first plan.
        {
            auto [l0, r0] = assertJoinShapeAndGetChildNodes<JoiningNode, BaseNode>(
                ctx, subsets[0].plans[0], JoinMethod::HJ);
            ASSERT_EQ(r0.get().node, 0);

            auto [l1, r1] =
                assertJoinShapeAndGetChildNodes<BaseNode, BaseNode>(ctx, l0.get(), JoinMethod::HJ);
            ASSERT_EQ(l1.get().node, 2);
            ASSERT_EQ(r1.get().node, 1);
        }

        // Check second plan.
        {
            auto [l0, r0] = assertJoinShapeAndGetChildNodes<JoiningNode, BaseNode>(
                ctx, subsets[0].plans[1], JoinMethod::HJ);
            ASSERT_EQ(r0.get().node, 0);

            auto [l1, r1] =
                assertJoinShapeAndGetChildNodes<BaseNode, BaseNode>(ctx, l0.get(), JoinMethod::HJ);
            ASSERT_EQ(l1.get().node, 1);
            ASSERT_EQ(r1.get().node, 2);
        }
    }

    // Show we can't enumerate right-deep INLJ plan even with a hint + indexes.
    assertFailsToEnumerate(
        jCtx,
        EnumerationStrategy::make(
            PlanTreeShape::RIGHT_DEEP,
            PerSubsetLevelEnumerationMode({
                {0,
                 PlanEnumerationMode::ALL,
                 JoinHint{.node = 2, .method = JoinMethod::INLJ, .isLeftChild = boost::none}},
                {1,
                 PlanEnumerationMode::ALL,
                 JoinHint{.node = 1, .method = JoinMethod::INLJ, .isLeftChild = boost::none}},
                {2,
                 PlanEnumerationMode::ALL,
                 JoinHint{.node = 0, .method = JoinMethod::INLJ, .isLeftChild = boost::none}},
            }),
            {},
            false));
}

}  // namespace mongo::join_ordering
