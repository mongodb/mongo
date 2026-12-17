// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/planner_analysis.h"

#include "mongo/bson/json.h"
#include "mongo/db/feature_flag.h"
#include "mongo/db/index/wildcard_key_generator.h"
#include "mongo/db/index_names.h"
#include "mongo/db/matcher/expression_always_boolean.h"
#include "mongo/db/matcher/expression_geo.h"
#include "mongo/db/matcher/expression_leaf.h"
#include "mongo/db/matcher/expression_tree.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/pipeline/pipeline.h"
#include "mongo/db/pipeline/pipeline_factory.h"
#include "mongo/db/query/compiler/metadata/index_entry.h"
#include "mongo/db/query/compiler/optimizer/index_bounds_builder/index_bounds_builder.h"
#include "mongo/db/query/compiler/physical_model/index_bounds/index_bounds.h"
#include "mongo/db/query/compiler/physical_model/interval/interval.h"
#include "mongo/db/query/compiler/physical_model/query_solution/query_solution.h"
#include "mongo/db/query/query_planner.h"
#include "mongo/db/query/query_planner_test_fixture.h"
#include "mongo/db/query/query_stats/plan_shape_counters/plan_shape_counters.h"
#include "mongo/unittest/log_capture.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"

#include <cstdint>
#include <map>
#include <set>
#include <string_view>
#include <vector>

#include <s2cellid.h>


using namespace mongo;

namespace {
using namespace std::literals::string_view_literals;

/**
 * Make a minimal IndexEntry from just a key pattern. A dummy name will be added.
 */
IndexEntry buildSimpleIndexEntry(const BSONObj& kp,
                                 WildcardProjection* wcProjection = nullptr,
                                 bool sparse = false) {
    return {kp,
            IndexNames::nameToType(IndexNames::findPluginName(kp)),
            IndexConfig::kLatestIndexVersion,
            false,
            {},
            {},
            sparse,
            false,
            CoreIndexInfo::Identifier("test_foo"),
            {},
            wcProjection};
}

class BatchedFetchConversionTest : public QueryPlannerTest {
protected:
    int64_t eligibleAccessPaths(const QuerySolution& solution) {
        plan_shape_counters::PlanShapeCounts counts;
        plan_shape_counters::analyzePlanShapeForCounters(solution).addTo(counts);
        return counts.getCount(
            plan_shape_counters::AccessPathCounter::kBatchedIndexScanFetchEligible);
    }

    std::unique_ptr<Pipeline> pipeline(std::initializer_list<const char*> stages) {
        std::vector<BSONObj> raw;
        for (auto stage : stages) {
            raw.push_back(fromjson(stage));
        }
        return pipeline_factory::makePipeline(
            raw, cq->getExpCtx(), pipeline_factory::kOptionsMinimal);
    }

    /**
     * Asserts that 'solution' contains a Fetch node above an IndexScan node whose batching hints
     * match 'allowBatching': both the fetch's batching hint and stale key filter, and the index
     * scan's allowBatching flag, must agree.
     */
    void assertBatchingHints(const QuerySolution& solution, bool allowBatching) {
        auto scan = solution.root()->getFirstNodeByType(STAGE_IXSCAN).first;
        auto fetch = solution.root()->getFirstNodeByType(STAGE_FETCH).first;
        ASSERT(scan);
        ASSERT(fetch);
        auto* fetchNode = static_cast<const FetchNode*>(fetch);
        ASSERT_EQ(fetchNode->batchingHint,
                  allowBatching ? FetchNode::BatchingHint::kAllowBatching
                                : FetchNode::BatchingHint::kDisallow);
        ASSERT_EQ(static_cast<bool>(fetchNode->staleKeyFilter), allowBatching);
        ASSERT_EQ(static_cast<const IndexScanNode*>(scan)->allowBatching, allowBatching);
        ASSERT_GT(fetch->nodeId(), scan->nodeId());
        ASSERT_GT(scan->nodeId(), 0);
    }

    unittest::ServerParameterGuard _flag{"featureFlagBatchedIndexScanFetch", true};
};

TEST_F(BatchedFetchConversionTest, BlockingSortEnablesBatchingAndClonePreservesEligibility) {
    addIndex(BSON("a" << 1));
    runQuerySortHint(BSON("a" << 1), BSON("b" << 1), BSON("a" << 1));
    ASSERT_EQ(solns.size(), 1);
    assertBatchingHints(*solns[0], true);
    auto cloned = solns[0]->root()->clone();
    ASSERT_TRUE(static_cast<const IndexScanNode*>(cloned->getFirstNodeByType(STAGE_IXSCAN).first)
                    ->allowBatching);
    auto* fetch = cloned->getFirstNodeByType(STAGE_FETCH).first;
    ASSERT(fetch);
    auto* clonedFetch = static_cast<const FetchNode*>(fetch);
    ASSERT_EQ(clonedFetch->batchingHint, FetchNode::BatchingHint::kAllowBatching);
    ASSERT(clonedFetch->staleKeyFilter);
    ASSERT(clonedFetch->staleKeyFilter->equivalent(cq->getPrimaryMatchExpression()));
}

TEST_F(BatchedFetchConversionTest, ConsumeAllWithoutSortQualifiesDuringPlanning) {
    params.mainCollectionInfo.options |= QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE;
    addIndex(BSON("a" << 1));
    runQueryHint(BSON("a" << 1), BSON("a" << 1));
    assertBatchingHints(*solns[0], true);
    ASSERT_EQ(solns[0]->root()->getType(), STAGE_FETCH);
}

TEST_F(BatchedFetchConversionTest, IndexProvidedExplicitSortRejectsGroup) {
    params.mainCollectionInfo.options |= QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE;
    addIndex(BSON("a" << 1));
    runQuerySortHint(BSON("a" << BSON("$gte" << 1)), BSON("a" << 1), BSON("a" << 1));
    assertBatchingHints(*solns[0], false);
}

TEST_F(BatchedFetchConversionTest, ConvertsInPlaceAndRechecksFullFilterAndPreservesScanLimit) {
    addIndex(BSON("a" << 1));
    runQueryHint(BSON("a" << 1 << "c" << 2), BSON("a" << 1));
    auto root = solns[0]->root()->clone();
    ASSERT_EQ(root->getType(), STAGE_FETCH);
    const auto* fetch = static_cast<const FetchNode*>(root.get());
    const auto* child = root->children[0].get();
    ASSERT(root->filter);
    root->hitScanLimit = true;
    params.mainCollectionInfo.options |= QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE;

    auto solution = QueryPlannerAnalysis::analyzeDataAccess(*cq, params, std::move(root));
    ASSERT(solution);
    assertBatchingHints(*solution, true);
    ASSERT_EQ(solution->root(), fetch);
    ASSERT_EQ(solution->root()->getType(), STAGE_FETCH);
    ASSERT_EQ(solution->root()->children[0].get(), child);
    ASSERT(solution->root()->filter);
    ASSERT_BSONOBJ_EQ(fetch->filter->serialize(), BSON("c" << BSON("$eq" << 2)));
    ASSERT(fetch->staleKeyFilter);
    ASSERT(fetch->staleKeyFilter->equivalent(cq->getPrimaryMatchExpression()));
    ASSERT_TRUE(solution->root()->hitScanLimit);
    ASSERT_EQ(static_cast<const FetchNode*>(solution->root())->nss, cq->nss());
}

TEST_F(BatchedFetchConversionTest, ConsumeAllWithBlockingSortQualifies) {
    params.mainCollectionInfo.options |= QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE;
    addIndex(BSON("a" << 1));
    runQuerySortHint(BSON("a" << 1), BSON("b" << 1), BSON("a" << 1));
    assertBatchingHints(*solns[0], true);
}

TEST_F(BatchedFetchConversionTest, PipelineExtensionPreservesBatchingEligibility) {
    params.mainCollectionInfo.options |= QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE;
    addIndex(BSON("a" << 1));
    runQueryHint(BSON("a" << 1), BSON("a" << 1));
    auto pushedDown = pipeline({"{$group: {_id: null, total: {$sum: '$a'}}}"});
    cq->setCqPipeline({pushedDown->getSources().front()}, true);
    auto solution = QueryPlanner::extendWithAggPipeline(*cq, std::move(solns[0]), {});
    ASSERT(solution->hasExtension());
    assertBatchingHints(*solution, true);
    ASSERT_EQ(eligibleAccessPaths(*solution), 1);
}

TEST_F(BatchedFetchConversionTest,
       PipelineExtensionPreservesBatchingRejectionForIndexProvidedSort) {
    params.mainCollectionInfo.options |= QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE;
    addIndex(BSON("a" << 1));
    runQuerySortHint(BSON("a" << BSON("$gte" << 1)), BSON("a" << 1), BSON("a" << 1));
    auto pushedDown =
        pipeline({"{$group: {_id: null, first: {$first: '$a'}}}", "{$sort: {first: 1}}"});
    cq->setCqPipeline({pushedDown->getSources().begin(), pushedDown->getSources().end()}, true);
    auto solution = QueryPlanner::extendWithAggPipeline(*cq, std::move(solns[0]), {});
    ASSERT(solution->hasExtension());
    ASSERT(solution->root()->getFirstNodeByType(STAGE_SORT_DEFAULT).first);
    assertBatchingHints(*solution, false);
}

TEST_F(BatchedFetchConversionTest, StructuralOrderingBelowBlockerRejectsBatching) {
    addIndex(BSON("a" << 1));
    runQueryHint(BSON("a" << 1), BSON("a" << 1));
    auto merge = std::make_unique<MergeSortNode>();
    merge->sort = BSON("a" << 1);
    merge->dedup = false;
    merge->children.push_back(solns[0]->root()->clone());
    params.mainCollectionInfo.options |= QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE;
    auto solution = QueryPlannerAnalysis::analyzeDataAccess(*cq, params, std::move(merge));
    ASSERT(solution);
    assertBatchingHints(*solution, false);
}

TEST_F(BatchedFetchConversionTest, RequiresBlocker) {
    addIndex(BSON("a" << 1));
    runQueryHint(BSON("a" << 1), BSON("a" << 1));
    assertBatchingHints(*solns[0], false);
}

TEST_F(BatchedFetchConversionTest, ConsumeAllPreservesCountScanRewrite) {
    setIsCountLike();
    params.mainCollectionInfo.options |= QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE;
    addIndex(BSON("a" << 1));
    runQueryHint(BSON("a" << 1), BSON("a" << 1));
    ASSERT_EQ(solns.size(), 1);
    ASSERT_EQ(solns[0]->root()->getType(), STAGE_COUNT_SCAN);
    ASSERT_FALSE(solns[0]->hasNode(STAGE_FETCH));
}

TEST_F(BatchedFetchConversionTest, RejectsMultikey) {
    addIndex(BSON("a" << 1), true);
    runQuerySortHint(BSON("a" << 1), BSON("b" << 1), BSON("a" << 1));
    assertBatchingHints(*solns[0], false);
}

TEST_F(BatchedFetchConversionTest, RejectsIndexKeyMetadata) {
    addIndex(BSON("a" << 1));
    runQueryAsCommand(
        fromjson("{find: 'testns', filter: {a: 1}, sort: {b: 1}, hint: {a: 1}, "
                 "projection: {key: {$meta: 'indexKey'}}}"));
    ASSERT_EQ(solns.size(), 1);
    auto* scan = solns[0]->root()->getFirstNodeByType(STAGE_IXSCAN).first;
    ASSERT(scan);
    ASSERT_TRUE(static_cast<const IndexScanNode*>(scan)->addKeyMetadata);
    assertBatchingHints(*solns[0], false);
}

TEST_F(BatchedFetchConversionTest, RejectsPartialIndex) {
    // The match expression borrows BSON elements, so keep its backing BSON alive during planning.
    const auto partialFilterObj = fromjson("{a: {$gt: 0}}");
    auto partialFilter = parseMatchExpression(partialFilterObj);
    addIndex(BSON("a" << 1), partialFilter.get());
    runQuerySortHint(BSON("a" << 1), BSON("b" << 1), BSON("a" << 1));
    ASSERT_EQ(solns.size(), 1);
    assertBatchingHints(*solns[0], false);
}

TEST_F(BatchedFetchConversionTest, RejectsPreFetchResidualFilters) {
    addIndex(BSON("a" << 1));
    for (auto filter : {"{a: {$mod: [2, 0]}}", "{a: /foo/}"}) {
        runQuerySortHint(fromjson(filter), BSON("b" << 1), BSON("a" << 1));
        ASSERT(solns[0]->root()->getFirstNodeByType(STAGE_IXSCAN).first->filter);
        assertBatchingHints(*solns[0], false);
    }
}

TEST_F(BatchedFetchConversionTest, AllowsFetchResidualFilter) {
    addIndex(BSON("a" << 1));
    runQuerySortHint(BSON("a" << 1 << "c" << 2), BSON("b" << 1), BSON("a" << 1));
    auto* fetch =
        static_cast<const FetchNode*>(solns[0]->root()->getFirstNodeByType(STAGE_FETCH).first);
    ASSERT(fetch);
    ASSERT(fetch->filter);
    ASSERT_BSONOBJ_EQ(fetch->filter->serialize(), BSON("c" << BSON("$eq" << 2)));
    ASSERT(fetch->staleKeyFilter);
    ASSERT(fetch->staleKeyFilter->equivalent(cq->getPrimaryMatchExpression()));
    ASSERT_EQ(fetch->nss, cq->nss());
    ASSERT_EQ(fetch->children.size(), 1);
    ASSERT_EQ(fetch->children[0]->getType(), STAGE_IXSCAN);
    assertBatchingHints(*solns[0], true);
}

TEST_F(BatchedFetchConversionTest, RechecksIndexPredicateWithoutFetchResidualFilter) {
    addIndex(BSON("a" << 1));
    runQuerySortHint(BSON("a" << 1), BSON("b" << 1), BSON("a" << 1));
    assertBatchingHints(*solns[0], true);
    auto* fetch =
        static_cast<const FetchNode*>(solns[0]->root()->getFirstNodeByType(STAGE_FETCH).first);
    ASSERT_FALSE(fetch->filter);
    ASSERT(fetch->staleKeyFilter->equivalent(cq->getPrimaryMatchExpression()));
}

TEST_F(BatchedFetchConversionTest, CollapsedOrRechecksEntirePredicate) {
    unittest::ServerParameterGuard simplifier("internalQueryEnableBooleanExpressionsSimplifier",
                                              false);
    addIndex(BSON("a" << 1));
    runQuerySortHint(
        fromjson("{$or: [{a: 1, c: 2}, {a: 1, d: 3}]}"), BSON("b" << 1), BSON("a" << 1));
    ASSERT_EQ(solns.size(), 1);
    assertBatchingHints(*solns[0], true);
    ASSERT_FALSE(solns[0]->hasNode(STAGE_OR));
    ASSERT_EQ(solns[0]->root()->getFirstNodeByType(STAGE_IXSCAN).second, 1U);
    const auto* fetch =
        static_cast<const FetchNode*>(solns[0]->root()->getFirstNodeByType(STAGE_FETCH).first);
    ASSERT_EQ(fetch->children.size(), 1U);
    ASSERT_EQ(fetch->children[0]->getType(), STAGE_IXSCAN);
    ASSERT_EQ(cq->getPrimaryMatchExpression()->matchType(), MatchExpression::OR);
    ASSERT(fetch->filter);
    // Recheck the indexed predicate in both branches, not just the residual {$or: [{c: 2},
    // {d: 3}]}.
    ASSERT(fetch->staleKeyFilter->equivalent(cq->getPrimaryMatchExpression()));
}

TEST_F(BatchedFetchConversionTest, RemovesImpreciseExprFiltersAfterConversion) {
    addIndex(BSON("a" << 1));
    // Cover both an $expr that supplies index bounds and one evaluated only after fetching.
    for (auto filter : {"{$expr: {$eq: ['$a', 123]}}", "{a: 1, $expr: {$eq: ['$c', 123]}}"}) {
        runQuerySortHint(fromjson(filter), BSON("b" << 1), BSON("a" << 1));
        ASSERT_EQ(solns.size(), 1);
        assertBatchingHints(*solns[0], true);
        ASSERT_STRING_CONTAINS(cq->getPrimaryMatchExpression()->serialize().toString(),
                               "$_internalExprEq");
        auto* fetch =
            static_cast<const FetchNode*>(solns[0]->root()->getFirstNodeByType(STAGE_FETCH).first);
        const auto serialized = fetch->staleKeyFilter->serialize().toString();
        ASSERT_STRING_OMITS(serialized, "$_internalExprEq");
        ASSERT_STRING_CONTAINS(serialized, "$expr");
        ASSERT_STRING_CONTAINS(serialized, "$eq");
    }
}

TEST_F(BatchedFetchConversionTest, PreservesImpreciseExprFiltersOnTimeseriesAfterConversion) {
    params.mainCollectionInfo.stats.isTimeseries = true;
    addIndex(BSON("a" << 1));
    runQuerySortHint(fromjson("{a: 1, $expr: {$eq: ['$c', 123]}}"), BSON("b" << 1), BSON("a" << 1));
    ASSERT_EQ(solns.size(), 1);
    assertBatchingHints(*solns[0], true);
    auto* fetch =
        static_cast<const FetchNode*>(solns[0]->root()->getFirstNodeByType(STAGE_FETCH).first);
    ASSERT_STRING_CONTAINS(fetch->staleKeyFilter->serialize().toString(), "$_internalExprEq");
    ASSERT(fetch->staleKeyFilter->equivalent(cq->getPrimaryMatchExpression()));
}

TEST_F(BatchedFetchConversionTest, FlagDisabledLeavesDefaults) {
    unittest::ServerParameterGuard flagOff("featureFlagBatchedIndexScanFetch", false);
    addIndex(BSON("a" << 1));
    runQuerySortHint(BSON("a" << 1), BSON("b" << 1), BSON("a" << 1));
    assertBatchingHints(*solns[0], false);
}

TEST_F(BatchedFetchConversionTest, ReportsEligibleBlockingSortAccessPathWithEitherFlagValue) {
    addIndex(BSON("a" << 1));
    for (bool enabled : {false, true}) {
        unittest::ServerParameterGuard flag("featureFlagBatchedIndexScanFetch", enabled);
        // Flag values are saved per operation, so each iteration needs a fresh IFR context.
        IncrementalFeatureRolloutContext::set(opCtx.get(),
                                              std::make_shared<IncrementalFeatureRolloutContext>());
        runQuerySortHint(BSON("a" << 1), BSON("b" << 1), BSON("a" << 1));
        ASSERT_EQ(solns.size(), 1);
        ASSERT_EQ(eligibleAccessPaths(*solns[0]), 1);
        assertBatchingHints(*solns[0], enabled);
    }
}

TEST_F(BatchedFetchConversionTest, ReportsEligibleConsumeAllAccessPathWithEitherFlagValue) {
    params.mainCollectionInfo.options |= QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE;
    addIndex(BSON("a" << 1));
    for (bool enabled : {false, true}) {
        unittest::ServerParameterGuard flag("featureFlagBatchedIndexScanFetch", enabled);
        IncrementalFeatureRolloutContext::set(opCtx.get(),
                                              std::make_shared<IncrementalFeatureRolloutContext>());
        runQueryHint(BSON("a" << 1), BSON("a" << 1));
        ASSERT_EQ(solns.size(), 1);
        ASSERT_EQ(eligibleAccessPaths(*solns[0]), 1);
        assertBatchingHints(*solns[0], enabled);
        auto pushedDown = pipeline({"{$group: {_id: null, total: {$sum: '$a'}}}"});
        cq->setCqPipeline({pushedDown->getSources().front()}, true);
        auto solution = QueryPlanner::extendWithAggPipeline(*cq, std::move(solns[0]), {});
        ASSERT(solution->hasExtension());
        ASSERT_EQ(eligibleAccessPaths(*solution), 1);
    }
}

TEST_F(BatchedFetchConversionTest,
       TelemetryReportsEligibleSortedLimitAndSkipAccessPathsWithEitherFlagValue) {
    addIndex(BSON("a" << 1));
    for (bool enabled : {false, true}) {
        unittest::ServerParameterGuard flag("featureFlagBatchedIndexScanFetch", enabled);
        IncrementalFeatureRolloutContext::set(opCtx.get(),
                                              std::make_shared<IncrementalFeatureRolloutContext>());
        for (auto skip : {0, 1}) {
            for (auto limit : {0, 1}) {
                runQuerySortProjSkipLimitHint(
                    BSON("a" << 1), BSON("b" << 1), BSONObj(), skip, limit, BSON("a" << 1));
                ASSERT_EQ(solns.size(), 1);
                ASSERT_EQ(eligibleAccessPaths(*solns[0]), 1);
                assertBatchingHints(*solns[0], enabled);
            }
        }
    }
}

TEST_F(BatchedFetchConversionTest, ReportsEligibilityOnEachCandidateWithEitherFlagValue) {
    params.mainCollectionInfo.options = QueryPlannerParams::NO_TABLE_SCAN;
    addIndex(BSON("a" << 1), "a_1"sv);
    addIndex(BSON("b" << 1), "b_1"sv);
    for (bool enabled : {false, true}) {
        unittest::ServerParameterGuard flag("featureFlagBatchedIndexScanFetch", enabled);
        IncrementalFeatureRolloutContext::set(opCtx.get(),
                                              std::make_shared<IncrementalFeatureRolloutContext>());
        runQuerySortProj(BSON("a" << 1 << "b" << 1), BSON("c" << 1), BSONObj());
        ASSERT_EQ(solns.size(), 2);
        for (const auto& solution : solns) {
            ASSERT_EQ(eligibleAccessPaths(*solution), 1);
            assertBatchingHints(*solution, enabled);
        }
    }
}

TEST_F(BatchedFetchConversionTest, DoesNotReportIneligibleAccessPathsWithEitherFlagValue) {
    addIndex(BSON("a" << 1));
    for (bool enabled : {false, true}) {
        unittest::ServerParameterGuard flag("featureFlagBatchedIndexScanFetch", enabled);
        IncrementalFeatureRolloutContext::set(opCtx.get(),
                                              std::make_shared<IncrementalFeatureRolloutContext>());
        runQueryHint(BSON("a" << 1), BSON("a" << 1));
        assertBatchingHints(*solns[0], false);
        ASSERT_EQ(eligibleAccessPaths(*solns[0]), 0);
        // Even a consume-all pipeline cannot override an explicit index-provided sort, limit,
        // or skip.
        params.mainCollectionInfo.options |= QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE;
        runQuerySortHint(BSON("a" << BSON("$gte" << 1)), BSON("a" << 1), BSON("a" << 1));
        assertBatchingHints(*solns[0], false);
        ASSERT_EQ(eligibleAccessPaths(*solns[0]), 0);
        runQuerySortProjSkipLimitHint(BSON("a" << 1), BSONObj(), BSONObj(), 0, 1, BSON("a" << 1));
        assertBatchingHints(*solns[0], false);
        ASSERT_EQ(eligibleAccessPaths(*solns[0]), 0);
        runQuerySortProjSkipLimitHint(BSON("a" << 1), BSONObj(), BSONObj(), 1, 0, BSON("a" << 1));
        assertBatchingHints(*solns[0], false);
        ASSERT_EQ(eligibleAccessPaths(*solns[0]), 0);
        // An index-provided sort cannot restore eligibility for skip and limit.
        runQuerySortProjSkipLimitHint(
            BSON("a" << 1), BSON("a" << 1), BSONObj(), 1, 1, BSON("a" << 1));
        assertBatchingHints(*solns[0], false);
        ASSERT_EQ(eligibleAccessPaths(*solns[0]), 0);
        // A blocking sort is insufficient when the index scan has a residual filter.
        runQuerySortHint(fromjson("{a: {$mod: [2, 0]}}"), BSON("b" << 1), BSON("a" << 1));
        assertBatchingHints(*solns[0], false);
        ASSERT_EQ(eligibleAccessPaths(*solns[0]), 0);
        params.mainCollectionInfo.options &= ~QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE;
    }
}

TEST_F(BatchedFetchConversionTest, DoesNotReportMultikeyAccessPathsWithEitherFlagValue) {
    addIndex(BSON("a" << 1), true);
    for (bool enabled : {false, true}) {
        unittest::ServerParameterGuard flag("featureFlagBatchedIndexScanFetch", enabled);
        IncrementalFeatureRolloutContext::set(opCtx.get(),
                                              std::make_shared<IncrementalFeatureRolloutContext>());
        runQuerySortHint(BSON("a" << 1), BSON("b" << 1), BSON("a" << 1));
        assertBatchingHints(*solns[0], false);
        ASSERT_EQ(eligibleAccessPaths(*solns[0]), 0);
    }
}

TEST_F(BatchedFetchConversionTest, ConsumeAllDoesNotAllowFindLimitConversion) {
    params.mainCollectionInfo.options |= QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE;
    addIndex(BSON("a" << 1));
    runQuerySortProjSkipLimitHint(BSON("a" << 1), BSONObj(), BSONObj(), 0, 1, BSON("a" << 1));
    assertBatchingHints(*solns[0], false);
    ASSERT(solns[0]->hasNode(STAGE_LIMIT));
    ASSERT_FALSE(solns[0]->eligibleForBatchedIndexScanFetch);
    ASSERT_EQ(eligibleAccessPaths(*solns[0]), 0);
}

TEST_F(BatchedFetchConversionTest, ConsumeAllDoesNotAllowFindSkipConversion) {
    params.mainCollectionInfo.options |= QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE;
    addIndex(BSON("a" << 1));
    runQuerySortProjSkipLimitHint(BSON("a" << 1), BSONObj(), BSONObj(), 1, 0, BSON("a" << 1));
    assertBatchingHints(*solns[0], false);
    ASSERT(solns[0]->hasNode(STAGE_SKIP));
    ASSERT_FALSE(solns[0]->eligibleForBatchedIndexScanFetch);
    ASSERT_EQ(eligibleAccessPaths(*solns[0]), 0);
}

TEST_F(BatchedFetchConversionTest, TopKSortEnablesBatching) {
    addIndex(BSON("a" << 1));
    runQuerySortProjSkipLimitHint(BSON("a" << 1), BSON("b" << 1), BSONObj(), 0, 1, BSON("a" << 1));
    ASSERT_EQ(solns.size(), 1);
    const auto* root = solns[0]->root();
    ASSERT_EQ(root->getType(), STAGE_SORT_SIMPLE);
    ASSERT_EQ(static_cast<const SortNode*>(root)->limit, 1U);
    assertBatchingHints(*solns[0], true);
}

TEST_F(BatchedFetchConversionTest, ConsumeAllWithTopKSortQualifies) {
    params.mainCollectionInfo.options |= QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE;
    addIndex(BSON("a" << 1));
    runQuerySortProjSkipLimitHint(BSON("a" << 1), BSON("b" << 1), BSONObj(), 0, 1, BSON("a" << 1));
    ASSERT_EQ(solns.size(), 1);
    ASSERT_EQ(solns[0]->root()->getType(), STAGE_SORT_SIMPLE);
    ASSERT_EQ(static_cast<const SortNode*>(solns[0]->root())->limit, 1U);
    assertBatchingHints(*solns[0], true);
}

TEST_F(BatchedFetchConversionTest, TopKDefaultSortEnablesBatching) {
    addIndex(BSON("a" << 1));
    // Needing the record id precludes the simple sort, so the planner emits a default top-k sort.
    forceRecordId = true;
    runQuerySortProjSkipLimitHint(BSON("a" << 1), BSON("b" << 1), BSONObj(), 0, 1, BSON("a" << 1));
    ASSERT_EQ(solns.size(), 1);
    const auto* sort = solns[0]->root()->getFirstNodeByType(STAGE_SORT_DEFAULT).first;
    ASSERT(sort);
    ASSERT_EQ(static_cast<const SortNode*>(sort)->limit, 1U);
    assertBatchingHints(*solns[0], true);
}

TEST_F(BatchedFetchConversionTest, TopKSortWithSkipEnablesBatching) {
    addIndex(BSON("a" << 1));
    runQuerySortProjSkipLimitHint(BSON("a" << 1), BSON("b" << 1), BSONObj(), 1, 1, BSON("a" << 1));
    ASSERT_EQ(solns.size(), 1);
    ASSERT_FALSE(solns[0]->hasNode(STAGE_LIMIT));
    const auto* root = solns[0]->root();
    ASSERT_EQ(root->getType(), STAGE_SKIP);
    ASSERT_EQ(static_cast<const SkipNode*>(root)->skip, 1);
    const auto* sort = root->children[0].get();
    ASSERT_EQ(sort->getType(), STAGE_SORT_SIMPLE);
    ASSERT_EQ(static_cast<const SortNode*>(sort)->limit, 2U);
    assertBatchingHints(*solns[0], true);
    ASSERT_TRUE(solns[0]->eligibleForBatchedIndexScanFetch);
}

TEST_F(BatchedFetchConversionTest, SkipAboveBlockingSortQualifiesWithEitherFlagValue) {
    addIndex(BSON("a" << 1));
    for (bool enabled : {false, true}) {
        unittest::ServerParameterGuard flag("featureFlagBatchedIndexScanFetch", enabled);
        IncrementalFeatureRolloutContext::set(opCtx.get(),
                                              std::make_shared<IncrementalFeatureRolloutContext>());
        runQuerySortProjSkipLimitHint(
            BSON("a" << 1), BSON("b" << 1), BSONObj(), 1, 0, BSON("a" << 1));
        ASSERT_EQ(solns.size(), 1);
        const auto* root = solns[0]->root();
        ASSERT_EQ(root->getType(), STAGE_SKIP);
        ASSERT_EQ(root->children[0]->getType(), STAGE_SORT_SIMPLE);
        ASSERT_EQ(static_cast<const SortNode*>(root->children[0].get())->limit, 0U);
        assertBatchingHints(*solns[0], enabled);
        ASSERT_TRUE(solns[0]->eligibleForBatchedIndexScanFetch);
        ASSERT_EQ(eligibleAccessPaths(*solns[0]), 1);
    }
}

TEST_F(BatchedFetchConversionTest, SkipAboveDefaultBlockingSortQualifies) {
    addIndex(BSON("a" << 1));
    // Needing the record id precludes the simple sort, so the planner emits a default blocking
    // sort for the skip to sit above.
    forceRecordId = true;
    runQuerySortProjSkipLimitHint(BSON("a" << 1), BSON("b" << 1), BSONObj(), 1, 0, BSON("a" << 1));
    ASSERT_EQ(solns.size(), 1);
    const auto* root = solns[0]->root();
    ASSERT_EQ(root->getType(), STAGE_SKIP);
    ASSERT_EQ(root->children[0]->getType(), STAGE_SORT_DEFAULT);
    ASSERT_EQ(static_cast<const SortNode*>(root->children[0].get())->limit, 0U);
    assertBatchingHints(*solns[0], true);
    ASSERT_TRUE(solns[0]->eligibleForBatchedIndexScanFetch);
}

TEST_F(BatchedFetchConversionTest, SkipOrLimitBeforeBlockingSortPreventsBatching) {
    addIndex(BSON("a" << 1));
    runQueryHint(BSON("a" << 1), BSON("a" << 1));
    // Plan the access path before enabling consume-all so each synthetic tree starts with an
    // ordinary FETCH and an unbatched IXSCAN.
    params.mainCollectionInfo.options |= QueryPlannerParams::CONSUME_ALL_ORDER_INSENSITIVE;
    for (bool useLimit : {false, true}) {
        auto fetch = solns[0]->root()->clone();
        std::unique_ptr<QuerySolutionNode> barrier;
        if (useLimit) {
            barrier = std::make_unique<LimitNode>(
                std::move(fetch), 1, LimitSkipParameterization::Disabled);
        } else {
            barrier = std::make_unique<SkipNode>(
                std::move(fetch), 1, LimitSkipParameterization::Disabled);
        }
        auto sort = std::make_unique<SortNodeDefault>(std::move(barrier),
                                                      BSON("b" << 1),
                                                      0,
                                                      LimitSkipParameterization::Disabled,
                                                      100 * 1024 * 1024);
        auto solution = QueryPlannerAnalysis::analyzeDataAccess(*cq, params, std::move(sort));
        ASSERT(solution);
        assertBatchingHints(*solution, false);
        ASSERT_EQ(eligibleAccessPaths(*solution), 0);
    }
}

TEST(QueryPlannerAnalysis, CanUseIndexForRightSideOfLookupOnlyInClassic) {
    QueryTestServiceContext testServiceContext;
    auto opCtx = testServiceContext.makeOperationContext();
    const auto kNss = NamespaceString::createNamespaceString_forTest("test.test");
    boost::intrusive_ptr<ExpressionContextForTest> expCtx =
        new ExpressionContextForTest(opCtx.get(), kNss);

    std::string foreignField = "b";
    std::vector<IndexEntry> indexList;
    BSONObj keyPattern = BSON("$**" << 1);

    auto wcProjection = WildcardKeyGenerator::createProjectionExecutor(keyPattern, BSONObj());
    auto compatibleWcIndex = buildSimpleIndexEntry(keyPattern, &wcProjection);

    auto wcProjectionExclude =
        WildcardKeyGenerator::createProjectionExecutor(keyPattern, BSON("b" << 0));
    auto incompatibleWcIndex = buildSimpleIndexEntry(keyPattern, &wcProjectionExclude);

    BSONObj compoundKeyPattern = BSON("a" << 1 << "$**" << 1);
    auto compoundWcProjection =
        WildcardKeyGenerator::createProjectionExecutor(compoundKeyPattern, BSONObj());
    auto compoundWcIndex = buildSimpleIndexEntry(compoundKeyPattern, &compoundWcProjection);

    // A partial single-path wildcard index covering the foreign field is still classic-only:
    // DILJ's runtime guards don't account for documents excluded by a partial filter.
    AlwaysTrueMatchExpression partialFilterExpr;
    auto partialWcIndex = buildSimpleIndexEntry(keyPattern, &wcProjection);
    partialWcIndex.filterExpr = &partialFilterExpr;

    auto sbeIndex = buildSimpleIndexEntry(BSON("b" << 1));

    // There are no indexes.
    ASSERT_FALSE(QueryPlannerAnalysis::canUseIndexForRightSideOfLookupOnlyInClassic(
        expCtx, foreignField, indexList));
    // A single-path wildcard index covering the foreign field can now be used in SBE via the
    // dynamic indexed loop join, so it must NOT force the $lookup into the classic engine.
    indexList.push_back(compatibleWcIndex);
    ASSERT_FALSE(QueryPlannerAnalysis::canUseIndexForRightSideOfLookupOnlyInClassic(
        expCtx, foreignField, indexList));

    // A compound wildcard index covering the foreign field is still classic-only: SBE only
    // supports single-path wildcard indexes for $lookup pushdown.
    indexList.clear();
    indexList.push_back(compoundWcIndex);
    ASSERT_TRUE(QueryPlannerAnalysis::canUseIndexForRightSideOfLookupOnlyInClassic(
        expCtx, foreignField, indexList));

    // A partial wildcard index covering the foreign field is also classic-only.
    indexList.clear();
    indexList.push_back(partialWcIndex);
    ASSERT_TRUE(QueryPlannerAnalysis::canUseIndexForRightSideOfLookupOnlyInClassic(
        expCtx, foreignField, indexList));

    // A single index that is a  wildcard index that excludes the foreignField, thus it is not
    // eligible for the query.
    indexList.clear();
    indexList.push_back(incompatibleWcIndex);
    ASSERT_FALSE(QueryPlannerAnalysis::canUseIndexForRightSideOfLookupOnlyInClassic(
        expCtx, foreignField, indexList));

    // A second index that can be used in SBE.
    indexList.push_back(sbeIndex);
    ASSERT_FALSE(QueryPlannerAnalysis::canUseIndexForRightSideOfLookupOnlyInClassic(
        expCtx, foreignField, indexList));

    // A compound wildcard index that can only be used in classic, plus a second index that can be
    // used in SBE.
    indexList.clear();
    indexList.push_back(compoundWcIndex);
    indexList.push_back(sbeIndex);
    ASSERT_FALSE(QueryPlannerAnalysis::canUseIndexForRightSideOfLookupOnlyInClassic(
        expCtx, foreignField, indexList));

    // A single index that can be used in SBE.
    indexList.clear();
    indexList.push_back(sbeIndex);
    ASSERT_FALSE(QueryPlannerAnalysis::canUseIndexForRightSideOfLookupOnlyInClassic(
        expCtx, foreignField, indexList));

    // A sparse (non-partial) index on the foreign field can now be used in SBE via the dynamic
    // indexed loop join, so it must NOT force the $lookup into the classic engine.
    auto sparseIndex = buildSimpleIndexEntry(BSON("b" << 1), nullptr, /*sparse=*/true);
    indexList.clear();
    indexList.push_back(sparseIndex);
    ASSERT_FALSE(QueryPlannerAnalysis::canUseIndexForRightSideOfLookupOnlyInClassic(
        expCtx, foreignField, indexList));
}

TEST(QueryPlannerAnalysis, GetSortPatternBasic) {
    ASSERT_BSONOBJ_EQ(fromjson("{a: 1}"), QueryPlannerAnalysis::getSortPattern(fromjson("{a: 1}")));
    ASSERT_BSONOBJ_EQ(fromjson("{a: -1}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: -1}")));
    ASSERT_BSONOBJ_EQ(fromjson("{a: 1, b: 1}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: 1, b: 1}")));
    ASSERT_BSONOBJ_EQ(fromjson("{a: 1, b: -1}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: 1, b: -1}")));
    ASSERT_BSONOBJ_EQ(fromjson("{a: -1, b: 1}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: -1, b: 1}")));
    ASSERT_BSONOBJ_EQ(fromjson("{a: -1, b: -1}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: -1, b: -1}")));
}

TEST(QueryPlannerAnalysis, GetSortPatternOtherElements) {
    ASSERT_BSONOBJ_EQ(fromjson("{a: 1}"), QueryPlannerAnalysis::getSortPattern(fromjson("{a: 0}")));
    ASSERT_BSONOBJ_EQ(fromjson("{a: 1}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: 100}")));
    ASSERT_BSONOBJ_EQ(fromjson("{a: 1}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: Infinity}")));
    ASSERT_BSONOBJ_EQ(fromjson("{a: 1}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: true}")));
    ASSERT_BSONOBJ_EQ(fromjson("{a: 1}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: false}")));
    ASSERT_BSONOBJ_EQ(fromjson("{a: 1}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: []}")));
    ASSERT_BSONOBJ_EQ(fromjson("{a: 1}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: {}}")));

    ASSERT_BSONOBJ_EQ(fromjson("{a: -1}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: -100}")));
    ASSERT_BSONOBJ_EQ(fromjson("{a: -1}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: -Infinity}")));

    ASSERT_BSONOBJ_EQ(fromjson("{}"), QueryPlannerAnalysis::getSortPattern(fromjson("{}")));
}

TEST(QueryPlannerAnalysis, GetSortPatternSpecialIndexTypes) {
    ASSERT_BSONOBJ_EQ(fromjson("{}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: 'hashed'}")));
    ASSERT_BSONOBJ_EQ(fromjson("{}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: 'text'}")));
    ASSERT_BSONOBJ_EQ(fromjson("{}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: '2dsphere'}")));
    ASSERT_BSONOBJ_EQ(fromjson("{}"), QueryPlannerAnalysis::getSortPattern(fromjson("{a: ''}")));
    ASSERT_BSONOBJ_EQ(fromjson("{}"), QueryPlannerAnalysis::getSortPattern(fromjson("{a: 'foo'}")));

    ASSERT_BSONOBJ_EQ(fromjson("{a: -1}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: -1, b: 'text'}")));
    ASSERT_BSONOBJ_EQ(fromjson("{a: -1}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: -1, b: '2dsphere'}")));
    ASSERT_BSONOBJ_EQ(fromjson("{a: 1}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: 1, b: 'text'}")));
    ASSERT_BSONOBJ_EQ(fromjson("{a: 1}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: 1, b: '2dsphere'}")));

    ASSERT_BSONOBJ_EQ(fromjson("{a: 1}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: 1, b: 'text', c: 1}")));
    ASSERT_BSONOBJ_EQ(
        fromjson("{a: 1}"),
        QueryPlannerAnalysis::getSortPattern(fromjson("{a: 1, b: '2dsphere', c: 1}")));

    ASSERT_BSONOBJ_EQ(fromjson("{a: 1, b: 1}"),
                      QueryPlannerAnalysis::getSortPattern(fromjson("{a: 1, b: 1, c: 'text'}")));
    ASSERT_BSONOBJ_EQ(
        fromjson("{a: 1, b: 1}"),
        QueryPlannerAnalysis::getSortPattern(fromjson("{a: 1, b: 1, c: 'text', d: 1}")));
}

// Test the generation of sort orders provided by an index scan done by
// IndexScanNode::computeProperties().
TEST(QueryPlannerAnalysis, IxscanSortOrdersBasic) {
    auto testNss = NamespaceString::createNamespaceString_forTest("testdb.coll");
    IndexScanNode ixscan(testNss,
                         buildSimpleIndexEntry(fromjson("{a: 1, b: 1, c: 1, d: 1, e: 1}")));

    // Bounds are {a: [[1,1]], b: [[2,2]], c: [[3,3]], d: [[1,5]], e:[[1,1],[2,2]]},
    // all inclusive.
    OrderedIntervalList oil1("a");
    oil1.intervals.push_back(Interval(fromjson("{'': 1, '': 1}"), true, true));
    ixscan.bounds.fields.push_back(oil1);

    OrderedIntervalList oil2("b");
    oil2.intervals.push_back(Interval(fromjson("{'': 2, '': 2}"), true, true));
    ixscan.bounds.fields.push_back(oil2);

    OrderedIntervalList oil3("c");
    oil3.intervals.push_back(Interval(fromjson("{'': 3, '': 3}"), true, true));
    ixscan.bounds.fields.push_back(oil3);

    OrderedIntervalList oil4("d");
    oil4.intervals.push_back(Interval(fromjson("{'': 1, '': 5}"), true, true));
    ixscan.bounds.fields.push_back(oil4);

    OrderedIntervalList oil5("e");
    oil5.intervals.push_back(Interval(fromjson("{'': 1, '': 1}"), true, true));
    oil5.intervals.push_back(Interval(fromjson("{'': 2, '': 2}"), true, true));
    ixscan.bounds.fields.push_back(oil5);

    // Compute and retrieve the set of sorts.
    ixscan.computeProperties();
    auto sorts = ixscan.providedSorts();

    // One possible sort is the index key pattern.
    ASSERT(sorts.contains(fromjson("{a: 1, b: 1, c: 1, d: 1, e: 1}")));

    // All prefixes of the key pattern.
    ASSERT(sorts.contains(fromjson("{a: 1}")));
    ASSERT(sorts.contains(fromjson("{a: -1, b: 1}")));
    ASSERT(sorts.contains(fromjson("{a: 1, b: -1, c: 1}")));
    ASSERT(sorts.contains(fromjson("{a: 1, b: 1, c: -1, d: 1}")));

    // Additional sorts considered due to point intervals on 'a', 'b', and 'c'.
    ASSERT(sorts.contains(fromjson("{b: -1, d: 1, e: 1}")));
    ASSERT(sorts.contains(fromjson("{d: 1, c: 1, e: 1}")));
    ASSERT(sorts.contains(fromjson("{d: 1, c: -1}")));

    // Sorts that are not considered.
    ASSERT_FALSE(sorts.contains(fromjson("{d: -1, e: -1}")));
    ASSERT_FALSE(sorts.contains(fromjson("{e: 1, a: 1}")));
    ASSERT_FALSE(sorts.contains(fromjson("{d: 1, e: -1}")));
    ASSERT_FALSE(sorts.contains(fromjson("{a: 1, d: 1, e: -1}")));

    // Verify that the 'sorts' object has expected internal fields.
    ASSERT(sorts.getIgnoredFields() == std::set<std::string>({"a", "b", "c"}));
    ASSERT_BSONOBJ_EQ(fromjson("{d: 1, e: 1}"), sorts.getBaseSortPattern());
}

TEST(QueryPlannerAnalysis, GeoSkipValidation) {
    BSONObj unsupportedVersion = fromjson("{'2dsphereIndexVersion': 2}");
    BSONObj supportedVersion = fromjson("{'2dsphereIndexVersion': 3}");

    auto relevantIndex = buildSimpleIndexEntry(fromjson("{'geometry.field': '2dsphere'}"));
    auto irrelevantIndex = buildSimpleIndexEntry(fromjson("{'geometry.field': 1}"));
    auto differentFieldIndex = buildSimpleIndexEntry(fromjson("{'geometry.blah': '2dsphere'}"));
    auto compoundIndex = buildSimpleIndexEntry(fromjson("{'geometry.field': '2dsphere', 'a': -1}"));
    auto unsupportedIndex = buildSimpleIndexEntry(fromjson("{'geometry.field': '2dsphere'}"));
    auto partialIndex = buildSimpleIndexEntry(fromjson("{'geometry.field': '2dsphere'}"));

    relevantIndex.infoObj = irrelevantIndex.infoObj = differentFieldIndex.infoObj =
        compoundIndex.infoObj = partialIndex.infoObj = supportedVersion;
    unsupportedIndex.infoObj = unsupportedVersion;
    auto partialFilter = std::make_unique<AndMatchExpression>();
    partialIndex.filterExpr = partialFilter.get();

    QueryPlannerParams params{QueryPlannerParams::ArgsForTest{}};

    auto testNss = NamespaceString::createNamespaceString_forTest("testdb.coll");
    std::unique_ptr<FetchNode> fetchNodePtr = std::make_unique<FetchNode>(testNss);
    std::unique_ptr<GeoMatchExpression> exprPtr =
        std::make_unique<GeoMatchExpression>("geometry.field"sv, nullptr, BSONObj());

    GeoMatchExpression* expr = exprPtr.get();

    FetchNode* fetchNode = fetchNodePtr.get();
    // Takes ownership.
    fetchNode->filter = std::move(exprPtr);

    OrNode orNode;
    // Takes ownership.
    orNode.children.push_back(std::move(fetchNodePtr));

    // We should not skip validation if there are no indices.
    QueryPlannerAnalysis::analyzeGeo(params, fetchNode);
    ASSERT_EQ(expr->getCanSkipValidation(), false);

    QueryPlannerAnalysis::analyzeGeo(params, &orNode);
    ASSERT_EQ(expr->getCanSkipValidation(), false);

    // We should not skip validation if there is a non 2dsphere index.
    params.mainCollectionInfo.indexes.push_back(irrelevantIndex);

    QueryPlannerAnalysis::analyzeGeo(params, fetchNode);
    ASSERT_EQ(expr->getCanSkipValidation(), false);

    QueryPlannerAnalysis::analyzeGeo(params, &orNode);
    ASSERT_EQ(expr->getCanSkipValidation(), false);

    // We should not skip validation if the 2dsphere index isn't on relevant field.
    params.mainCollectionInfo.indexes.push_back(differentFieldIndex);

    QueryPlannerAnalysis::analyzeGeo(params, fetchNode);
    ASSERT_EQ(expr->getCanSkipValidation(), false);

    QueryPlannerAnalysis::analyzeGeo(params, &orNode);
    ASSERT_EQ(expr->getCanSkipValidation(), false);

    // We should not skip validation if the 2dsphere index version does not support it.

    params.mainCollectionInfo.indexes.push_back(unsupportedIndex);

    QueryPlannerAnalysis::analyzeGeo(params, fetchNode);
    ASSERT_EQ(expr->getCanSkipValidation(), false);

    QueryPlannerAnalysis::analyzeGeo(params, &orNode);
    ASSERT_EQ(expr->getCanSkipValidation(), false);

    // We should skip validation if there is a relevant 2dsphere index.
    params.mainCollectionInfo.indexes.push_back(relevantIndex);

    QueryPlannerAnalysis::analyzeGeo(params, fetchNode);
    ASSERT_EQ(expr->getCanSkipValidation(), true);

    // Reset the test.
    expr->setCanSkipValidation(false);

    QueryPlannerAnalysis::analyzeGeo(params, &orNode);
    ASSERT_EQ(expr->getCanSkipValidation(), true);

    // We should skip validation if there is a relevant 2dsphere compound index.

    // Reset the test.
    params.mainCollectionInfo.indexes.clear();
    expr->setCanSkipValidation(false);

    params.mainCollectionInfo.indexes.push_back(compoundIndex);

    QueryPlannerAnalysis::analyzeGeo(params, fetchNode);
    ASSERT_EQ(expr->getCanSkipValidation(), true);

    // Reset the test.
    expr->setCanSkipValidation(false);

    QueryPlannerAnalysis::analyzeGeo(params, &orNode);
    ASSERT_EQ(expr->getCanSkipValidation(), true);

    // We should not skip validation if the only relevant 2dsphere index is a partial index.
    params.mainCollectionInfo.indexes.clear();
    params.mainCollectionInfo.indexes.push_back(partialIndex);

    expr->setCanSkipValidation(false);
    QueryPlannerAnalysis::analyzeGeo(params, fetchNode);
    ASSERT_EQ(expr->getCanSkipValidation(), false);

    expr->setCanSkipValidation(false);
    QueryPlannerAnalysis::analyzeGeo(params, &orNode);
    ASSERT_EQ(expr->getCanSkipValidation(), false);

    // A non-partial relevant 2dsphere index still enables skip validation even when a partial
    // index on the same field is also present.
    params.mainCollectionInfo.indexes.push_back(relevantIndex);

    expr->setCanSkipValidation(false);
    QueryPlannerAnalysis::analyzeGeo(params, fetchNode);
    ASSERT_EQ(expr->getCanSkipValidation(), true);

    expr->setCanSkipValidation(false);
    QueryPlannerAnalysis::analyzeGeo(params, &orNode);
    ASSERT_EQ(expr->getCanSkipValidation(), true);
}

TEST(QueryPlannerAnalysis, GeoSkipValidationOnGeoNearDocFilter) {
    auto relevantIndex = buildSimpleIndexEntry(fromjson("{'geometry.field': '2dsphere'}"));
    relevantIndex.infoObj = fromjson("{'2dsphereIndexVersion': 3}");
    auto differentFieldIndex = buildSimpleIndexEntry(fromjson("{'geometry.blah': '2dsphere'}"));
    differentFieldIndex.infoObj = fromjson("{'2dsphereIndexVersion': 3}");

    QueryPlannerParams params{QueryPlannerParams::ArgsForTest{}};
    auto testNss = NamespaceString::createNamespaceString_forTest("testdb.coll");

    // A geo predicate that has been pushed into the $geoNear node as its residual document filter
    // must be treated exactly like a filter on a fetched node: validation can be skipped when a
    // relevant 2dsphere index exists.
    const auto makeGeoNear2DSphereNodeWithDocFilter = [&](GeoMatchExpression** exprOut) {
        auto node = std::make_unique<GeoNear2DSphereNode>(
            testNss, buildSimpleIndexEntry(fromjson("{'geometry.field': '2dsphere'}")));
        auto exprPtr = std::make_unique<GeoMatchExpression>("geometry.field"sv, nullptr, BSONObj());
        *exprOut = exprPtr.get();
        node->residualFilter = std::move(exprPtr);
        return node;
    };

    {
        GeoMatchExpression* expr = nullptr;
        auto node = makeGeoNear2DSphereNodeWithDocFilter(&expr);

        // No indexes: no skipping.
        QueryPlannerAnalysis::analyzeGeo(params, node.get());
        ASSERT_EQ(expr->getCanSkipValidation(), false);

        // A 2dsphere index on a different field: no skipping.
        params.mainCollectionInfo.indexes.push_back(differentFieldIndex);
        QueryPlannerAnalysis::analyzeGeo(params, node.get());
        ASSERT_EQ(expr->getCanSkipValidation(), false);

        // A relevant 2dsphere index: skip validation.
        params.mainCollectionInfo.indexes.push_back(relevantIndex);
        QueryPlannerAnalysis::analyzeGeo(params, node.get());
        ASSERT_EQ(expr->getCanSkipValidation(), true);
    }

    // The same holds for a $geoNear node nested below another node, and for a node that carries
    // both a 'filter' and a 'residualFilter'.
    {
        GeoMatchExpression* residualFilterExpr = nullptr;
        auto geoNode = makeGeoNear2DSphereNodeWithDocFilter(&residualFilterExpr);

        auto filterPtr =
            std::make_unique<GeoMatchExpression>("geometry.field"sv, nullptr, BSONObj());
        GeoMatchExpression* filterExpr = filterPtr.get();
        geoNode->filter = std::move(filterPtr);

        ShardingFilterNode shardFilterNode;
        shardFilterNode.children.push_back(std::move(geoNode));

        QueryPlannerAnalysis::analyzeGeo(params, &shardFilterNode);
        ASSERT_EQ(filterExpr->getCanSkipValidation(), true);
        ASSERT_EQ(residualFilterExpr->getCanSkipValidation(), true);
    }

    // A GeoNear2DNode's 'residualFilter' is handled as well.
    {
        auto node = std::make_unique<GeoNear2DNode>(
            testNss, buildSimpleIndexEntry(fromjson("{'geometry.field': '2d'}")));
        auto exprPtr = std::make_unique<GeoMatchExpression>("geometry.field"sv, nullptr, BSONObj());
        GeoMatchExpression* expr = exprPtr.get();
        node->residualFilter = std::move(exprPtr);

        QueryPlannerAnalysis::analyzeGeo(params, node.get());
        ASSERT_EQ(expr->getCanSkipValidation(), true);
    }
}

TEST(QueryPlannerAnalysis, GeoNearNodeClonePreservesDocFilter) {
    auto testNss = NamespaceString::createNamespaceString_forTest("testdb.coll");
    const BSONObj kThree = BSON("" << 3);
    // appendToString() dereferences 'nq', so the nodes need a near query even though its contents
    // are irrelevant here.
    const GeoNearExpression nearExpr("a");

    const auto assertClonedDocFilter = [](const auto& original) {
        auto clone = original->clone();
        auto* clonedNode = dynamic_cast<decltype(original.get())>(clone.get());
        ASSERT(clonedNode);
        ASSERT(clonedNode->residualFilter);
        // The clone must own a separate copy of the predicate, not alias the original's.
        ASSERT_NOT_EQUALS(clonedNode->residualFilter.get(), original->residualFilter.get());
        ASSERT_BSONOBJ_EQ(clonedNode->residualFilter->serialize(),
                          original->residualFilter->serialize());
        // The predicate is part of the node's string representation, which explain and log output
        // rely on.
        ASSERT_STRING_CONTAINS(clone->toString(), "residualFilter");
    };

    {
        auto node =
            std::make_unique<GeoNear2DNode>(testNss, buildSimpleIndexEntry(fromjson("{a: '2d'}")));
        node->nq = &nearExpr;
        node->residualFilter = std::make_unique<GTMatchExpression>("b"sv, kThree.firstElement());
        assertClonedDocFilter(node);
    }

    {
        auto node = std::make_unique<GeoNear2DSphereNode>(
            testNss, buildSimpleIndexEntry(fromjson("{a: '2dsphere'}")));
        node->nq = &nearExpr;
        node->residualFilter = std::make_unique<GTMatchExpression>("b"sv, kThree.firstElement());
        assertClonedDocFilter(node);
    }

    // A node without a 'residualFilter' clones into a node without one, and does not mention it in
    // its string representation.
    {
        auto node = std::make_unique<GeoNear2DSphereNode>(
            testNss, buildSimpleIndexEntry(fromjson("{a: '2dsphere'}")));
        node->nq = &nearExpr;
        auto clone = node->clone();
        ASSERT_FALSE(static_cast<GeoNear2DSphereNode*>(clone.get())->residualFilter);
        ASSERT_STRING_OMITS(clone->toString(), "residualFilter");
    }
}

TEST_F(QueryPlannerTest, ExprQueryHasImprecisePredicatesRemoved) {
    // Ensure that all of the $_internalExpr predicates which get added when optimizing are later
    // removed for an $expr on a collection scan.

    runQuery(fromjson("{$expr: {$eq: ['$a', 123]}}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{cscan: {filter: {$and: [{$expr: {$eq: ['$a', {$const: 123}]}}]}, dir: 1}}");

    // Does not remove an InternalExpr* within an OR.
    runQuery(fromjson("{$or: [{$expr: {$eq: ['$a', 123]}}, {$expr: {$eq: ['$b', 456]}}]}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{cscan: {filter: {$or: [{$and: [{$expr: {$eq: ['$a', {$const: 123}]}}]},"
        "                        {$and: [{$expr: {$eq: ['$b', {$const: 456}]}}]}]},"
        "dir: 1}}");

    // Does not remove an InternalExpr* within an OR, even when an adjacent $expr is present.
    runQuery(
        fromjson("{or: [{a: {$_internalExprEq: 123}},"
                 "{$expr: {$eq: ['$a', 123]}}, {$expr: {$eq: ['$b', 456]}}]}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{cscan: {filter: {or: [{a: {$_internalExprEq: 123}},"
        " {$expr: {$eq: ['$a', 123]}}, {$expr: {$eq: ['$b', 456]}}]}, dir: 1}}");

    // Removes an InternalExpr* within an AND when adjacent to precise $expr predicates.
    runQuery(fromjson("{$and: [{$expr: {$eq: ['$a', 123]}}, {$expr: {$eq: ['$b', 456]}}]}"));
    assertNumSolutions(1U);
    assertSolutionExists(
        "{cscan: {filter: "
        "{$and: [{$expr: {$eq: ['$a', 123]}}, {$expr: {$eq: ['$b', 456]}}]}, dir:1}}");
}

TEST_F(QueryPlannerTest, ExprQueryHasImprecisePredicatesRemovedMix) {
    // Ensure that the query plan generated does not include redundant $_internalExpr expressions.
    const auto filter =
        "{$or: [{$and: [{$expr: {$eq: ['$a', 123]}}, {$expr: {$eq: ['$a1', 123]}}]},"
        "       {$and: [{$expr: {$eq: ['$b', 123]}}, {$expr: {$eq: ['$b1', 123]}}]},"
        "       {$and: [{$or: [{$and: [{$expr: {$eq: ['$c', 123]}}]},"
        "                      {$and: [{$expr: {$eq: ['$c1', 123]}}]}]},"
        "               {$or: [{$and: [{$expr: {$eq: ['$d', 123]}},"
        "                              {$expr: {$eq: ['$d1', 123]}}]},"
        "                      {$and: [{$expr: {$eq: ['$e1', 123]}},"
        "                              {$expr: {$eq: ['$e2', 123]}}]}]}]}]}";

    runQuery(fromjson(filter));

    assertNumSolutions(1U);

    auto filterWithConstant = std::string(filter);
    boost::replace_all(filterWithConstant, "123", "{$const: 123}");
    std::string soln = str::stream() << "{cscan: {filter:" << filterWithConstant << ", dir: 1}}";
    assertSolutionExists(soln);
}

TEST_F(QueryPlannerTest, ExprOnFetchDoesNotIncludeImpreciseFilter) {
    params.mainCollectionInfo.options &= ~QueryPlannerParams::INCLUDE_COLLSCAN;
    addIndex(BSON("a" << 1));

    // The residual predicate on b has to be applied after the fetch. Ensure that there is no
    // additional imprecise predicate on the fetch.
    runQuery(fromjson("{$and: [{a: 1}, {$expr: {$eq: ['$b', 99]}}]}"));
    ASSERT_EQUALS(getNumSolutions(), 1U);
    assertSolutionExists(
        "{fetch: {filter: {$and: [{$expr: {$eq: ['$b', {$const: 99}]}}]}, node: "
        "     {ixscan: {pattern: {a: 1}, "
        "      bounds: {a: [[1,1,true,true]]}}}}}");
}

TEST(QueryPlannerAnalysis, TurnIndexScanIntoCount) {
    auto testNss = NamespaceString::createNamespaceString_forTest("testdb.coll");
    auto node = std::make_unique<IndexScanNode>(testNss, buildSimpleIndexEntry(BSON("a" << 1)));

    OrderedIntervalList a{"a"};
    a.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 10), BoundInclusion::kIncludeBothStartAndEndKeys));
    node->bounds.fields.push_back(a);

    QuerySolution qs;
    qs.setRoot(std::move(node));
    ASSERT_TRUE(QueryPlannerAnalysis::turnIxscanIntoCount(&qs));
}

TEST(QueryPlannerAnalysis, TurnIndexScanAndFetchIntoCount) {
    auto testNss = NamespaceString::createNamespaceString_forTest("testdb.coll");
    auto node = std::make_unique<IndexScanNode>(testNss, buildSimpleIndexEntry(BSON("a" << 1)));
    OrderedIntervalList a{"a"};
    a.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 10), BoundInclusion::kIncludeBothStartAndEndKeys));
    node->bounds.fields.push_back(a);

    QuerySolution qs;
    qs.setRoot(std::make_unique<FetchNode>(std::move(node), testNss));
    ASSERT_TRUE(QueryPlannerAnalysis::turnIxscanIntoCount(&qs));
}

TEST(QueryPlannerAnalysis, CannotTurnIndexScanAndFetchIntoCount) {
    auto testNss = NamespaceString::createNamespaceString_forTest("testdb.coll");
    auto node = std::make_unique<IndexScanNode>(testNss, buildSimpleIndexEntry(BSON("a" << 1)));
    OrderedIntervalList a{"a"};
    a.intervals.push_back(IndexBoundsBuilder::makeRangeInterval(
        BSON("" << 1 << "" << 10), BoundInclusion::kIncludeBothStartAndEndKeys));
    node->bounds.fields.push_back(a);

    // Add fetch node with filter.
    auto fetch = std::make_unique<FetchNode>(std::move(node), testNss);
    auto operand = BSON("$lt" << 100);
    std::unique_ptr<LTMatchExpression> expPtr =
        std::make_unique<LTMatchExpression>("a"sv, operand["$lt"]);
    fetch->filter = std::move(expPtr);

    QuerySolution qs;
    qs.setRoot(std::move(fetch));
    ASSERT_FALSE(QueryPlannerAnalysis::turnIxscanIntoCount(&qs));
}

// ---------------------------------------------------------------------------
// sortMatchesTraversalPreference
// ---------------------------------------------------------------------------

// Helper to build a TraversalPreference with just a sortPattern (direction and clusterField
// are unused by sortMatchesTraversalPreference itself).
TraversalPreference makeTraversalPreference(const BSONObj& sortPattern) {
    return TraversalPreference{sortPattern, 1, ""};
}

TEST(QueryPlannerAnalysis, SortMatchesTraversalPreference_ExactMatch) {
    // Sort pattern exactly matches the index pattern → true.
    ASSERT_TRUE(QueryPlannerAnalysis::sortMatchesTraversalPreference(
        makeTraversalPreference(fromjson("{a: 1, b: 1}")), fromjson("{a: 1, b: 1}"), {}));
}

TEST(QueryPlannerAnalysis, SortMatchesTraversalPreference_SortIsProperPrefix) {
    // Sort is a strict prefix of a longer index → true.
    ASSERT_TRUE(QueryPlannerAnalysis::sortMatchesTraversalPreference(
        makeTraversalPreference(fromjson("{a: 1}")), fromjson("{a: 1, b: 1}"), {}));
}

TEST(QueryPlannerAnalysis, SortMatchesTraversalPreference_SortLongerThanIndex) {
    // Sort has more fields than the index can provide → false.
    ASSERT_FALSE(QueryPlannerAnalysis::sortMatchesTraversalPreference(
        makeTraversalPreference(fromjson("{a: 1, b: 1}")), fromjson("{a: 1}"), {}));
}

TEST(QueryPlannerAnalysis, SortMatchesTraversalPreference_SortEvenLongerThanIndex) {
    // Sort has more fields than the index can provide → false.
    ASSERT_FALSE(QueryPlannerAnalysis::sortMatchesTraversalPreference(
        makeTraversalPreference(fromjson("{a: 1, b: 1, c: 1}")), fromjson("{a: 1}"), {}));
}

TEST(QueryPlannerAnalysis, SortMatchesTraversalPreference_SortFieldAfterIgnoreUnmatched) {
    // The last field in the sort has no matching index field (index exhausted on it) → false.
    ASSERT_FALSE(QueryPlannerAnalysis::sortMatchesTraversalPreference(
        makeTraversalPreference(fromjson("{a: 1, x: 1, b: 1}")), fromjson("{a: 1}"), {"x"}));
}

TEST(QueryPlannerAnalysis, SortMatchesTraversalPreference_SortFieldAfterIgnoreDirectionMismatch) {
    // The last field in the sort has no matching index field (index exhausted on it) → false.
    ASSERT_FALSE(QueryPlannerAnalysis::sortMatchesTraversalPreference(
        makeTraversalPreference(fromjson("{a: 1, x: 1, b: -1}")), fromjson("{a: 1, b: 1}"), {"x"}));
}

TEST(QueryPlannerAnalysis, SortMatchesTraversalPreference_TrailingIgnoredFields) {
    // Sort has a trailing ignored field after all matched fields → true.
    ASSERT_TRUE(QueryPlannerAnalysis::sortMatchesTraversalPreference(
        makeTraversalPreference(fromjson("{a: 1, x: 1}")), fromjson("{a: 1}"), {"x"}));
}

TEST(QueryPlannerAnalysis, SortMatchesTraversalPreference_AllSortFieldsIgnored) {
    // Every sort field is ignored → trivially true.
    ASSERT_TRUE(QueryPlannerAnalysis::sortMatchesTraversalPreference(
        makeTraversalPreference(fromjson("{x: 1, y: 1}")), fromjson("{a: 1}"), {"x", "y"}));
}

TEST(QueryPlannerAnalysis, SortMatchesTraversalPreference_IgnoredFieldInMiddle) {
    // An ignored field sits between two non-ignored fields that both match → true.
    ASSERT_TRUE(QueryPlannerAnalysis::sortMatchesTraversalPreference(
        makeTraversalPreference(fromjson("{a: 1, x: 1, b: 1}")), fromjson("{a: 1, b: 1}"), {"x"}));
}

TEST(QueryPlannerAnalysis, SortMatchesTraversalPreference_DirectionMismatch) {
    // Sort direction differs from index direction → false.
    ASSERT_FALSE(QueryPlannerAnalysis::sortMatchesTraversalPreference(
        makeTraversalPreference(fromjson("{a: 1}")), fromjson("{a: -1}"), {}));
}

TEST(QueryPlannerAnalysis, SortMatchesTraversalPreference_DirectionMismatchOnIgnoredField) {
    // Direction mismatch only on an ignored field; the remaining fields match → true.
    ASSERT_TRUE(QueryPlannerAnalysis::sortMatchesTraversalPreference(
        makeTraversalPreference(fromjson("{x: -1, a: 1}")), fromjson("{a: 1}"), {"x"}));
}

TEST(QueryPlannerAnalysis, SortMatchesTraversalPreference_FieldNameMismatch) {
    // Sort field name differs from the index field name → false.
    ASSERT_FALSE(QueryPlannerAnalysis::sortMatchesTraversalPreference(
        makeTraversalPreference(fromjson("{a: 1}")), fromjson("{b: 1}"), {}));
}

TEST(QueryPlannerAnalysis, SortMatchesTraversalPreference_EmptySort) {
    // Empty sort is vacuously a prefix of any index → true.
    ASSERT_TRUE(QueryPlannerAnalysis::sortMatchesTraversalPreference(
        makeTraversalPreference(fromjson("{}")), fromjson("{a: 1}"), {}));
}

TEST(QueryPlannerAnalysis, SortMatchesTraversalPreference_BothEmpty) {
    ASSERT_TRUE(QueryPlannerAnalysis::sortMatchesTraversalPreference(
        makeTraversalPreference(fromjson("{}")), fromjson("{}"), {}));
}

TEST(QueryPlannerAnalysis, SortMatchesTraversalPreference_InvalidData) {
    // Non-number sort direction
    ASSERT_FALSE(QueryPlannerAnalysis::sortMatchesTraversalPreference(
        makeTraversalPreference(fromjson("{a: 'foo'}")), fromjson("{a: 'foo'}"), {}));
}

TEST_F(QueryPlannerTest,
       DetermineLookupStrategyLogsRejectionWhenForeignCollectionExceedsScanBytes) {
    // determineLookupStrategy() has its own COLLECTION_EXCEEDS_SCAN_BYTES rejection path, separate
    // from the ones in query_planner.cpp, with its own LOGV2 id.
    runQuery(fromjson("{}"));

    auto foreignNss = NamespaceString::createNamespaceString_forTest("test.foreign");
    std::map<NamespaceString, CollectionInfo> secondaryCollInfos;
    auto& foreignInfo = secondaryCollInfos[foreignNss];
    foreignInfo.options |= QueryPlannerParams::COLLECTION_EXCEEDS_SCAN_BYTES;
    foreignInfo.maxEstimatedScanBytesCollectionSize = 4000;
    foreignInfo.maxEstimatedScanBytesThreshold = 2000;
    // No index on the foreign field, so neither an indexed nor a hash join is eligible and the
    // nested loop join path evaluates and rejects the unbounded foreign COLLSCAN.

    unittest::LogCaptureGuard logs;
    ASSERT_THROWS_CODE(
        QueryPlannerAnalysis::determineLookupStrategy(*cq, foreignNss, "b", secondaryCollInfos),
        DBException,
        ErrorCodes::NoQueryExecutionPlans);

    ASSERT_EQ(logs.countBSONContainingSubset(BSON("id" << 13466403)), 1);
    ASSERT_EQ(logs.countBSONContainingSubset(
                  BSON("attr" << BSON("namespace" << "test.foreign" << "estimatedSize" << 4000
                                                  << "threshold" << 2000))),
              1);
}
}  // namespace
