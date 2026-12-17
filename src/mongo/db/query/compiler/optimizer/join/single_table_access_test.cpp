// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/optimizer/join/single_table_access.h"

#include "mongo/bson/json.h"
#include "mongo/db/exec/document_value/document_metadata_fields.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/query/compiler/ce/sampling/sampling_test_utils.h"
#include "mongo/db/query/compiler/optimizer/join/unit_test_helpers.h"
#include "mongo/db/query/compiler/physical_model/query_solution/stage_types.h"
#include "mongo/db/query/query_knobs/query_knob_configuration_test_util.h"
#include "mongo/db/query/query_settings/query_settings_context_test_util.h"
#include "mongo/unittest/unittest.h"

namespace mongo::join_ordering {

using namespace mongo::cost_based_ranker;

using SingleTableAccessTestFixture = JoinOrderingTestFixture;

void assertQuerySolutionHasEstimate(const QuerySolutionNode* qsn, const EstimateMap& estimates) {
    auto it = estimates.find(qsn);
    ASSERT(it != estimates.end());
    // 'Code' is also valid: when the effective sample covers the full collection, the
    // sampling estimator tags the resulting CE as authoritative (see SERVER-123070).
    auto source = it->second->outCE.source();
    ASSERT(source == EstimationSource::Sampling || source == EstimationSource::Code)
        << "unexpected source " << toStringData(source);
    for (auto&& child : qsn->children) {
        assertQuerySolutionHasEstimate(child.get(), estimates);
    }
}

TEST_F(SingleTableAccessTestFixture, EstimatesPopulated) {
    auto opCtx = operationContext();
    auto nss1 = NamespaceString::createNamespaceString_forTest("test", "coll1");
    auto nss2 = NamespaceString::createNamespaceString_forTest("test", "coll2");

    std::vector<BSONObj> docs;
    for (int i = 0; i < 10; ++i) {
        docs.push_back(BSON("_id" << i << "a" << 1 << "b" << i));
    }
    ce::createCollAndInsertDocuments(opCtx, nss1, docs);

    // coll2 is 10x larger than coll1.
    for (int i = 10; i < 100; ++i) {
        docs.push_back(BSON("_id" << i << "a" << 1 << "b" << i));
    }
    ce::createCollAndInsertDocuments(opCtx, nss2, docs);

    {
        auto mca = multipleCollectionAccessor(opCtx, {nss1, nss2});
        auto nss1UUID = mca.lookupCollection(nss1)->uuid();

        createIndex(nss1UUID, fromjson("{a: 1}"), "a_1");
        createIndex(nss1UUID, fromjson("{b: 1}"), "b_1");
    }

    // Get new MultiCollectionAccessor after all DDLs are done.
    auto mca = multipleCollectionAccessor(opCtx, {nss1, nss2});

    SamplingEstimatorMap estimators;
    estimators[nss1] = samplingEstimator(mca, nss1, 1.0);
    estimators[nss2] = samplingEstimator(mca, nss2);

    auto filter1 = fromjson("{a: 1, b: 1}");
    auto filter2 = fromjson("{a: 1}");

    // Mock a JoinGraph for testing purposes.
    MutableJoinGraph mgraph;
    mgraph.addNode(nss1, makeCanonicalQuery(nss1, filter1), boost::none);
    auto node2 = mgraph.addNode(nss2, makeCanonicalQuery(nss2, filter2), boost::none);
    ASSERT(node2);

    JoinGraph graph(std::move(mgraph));
    OpDebug::JoinOptimizationMetrics metrics;  // Unused for testing.
    metrics.planEnumerationMetrics.emplace();
    auto swRes = singleTableAccessPlans(opCtx, mca, graph, estimators, metrics);
    ASSERT_OK(swRes);

    auto& res = swRes.getValue();
    ASSERT_EQ(2, res.cbrCqQsns.size());

    // There are no indexes on nss2, so the chosen access path must use a collection scan.
    auto soln2 = res.cbrCqQsns.at(graph.accessPathAt(*node2)).get();
    ASSERT(soln2);
    ASSERT_EQ(soln2->getFirstNodeByType(STAGE_COLLSCAN).second, 1);

    for (auto&& [_, soln] : res.cbrCqQsns) {
        assertQuerySolutionHasEstimate(soln->root(), res.estimate);
    }

    ASSERT_EQ(graph.numNodes(), res.nodeCardinalitiesOriginalFilter.size());
    ASSERT_EQ(graph.numNodes(), res.nodeCBRCosts.size());
    ASSERT_EQ(graph.numNodes(), res.collCardinalities.size());

    // Illustrates the difference between the cardinalities before & after predicates
    // are applied. The predicate only matches a single document.
    ASSERT_EQ(10.0, res.collCardinalities[0].toDouble());
    ASSERT_EQ(1.0, res.nodeCardinalitiesOriginalFilter[0].toDouble());
    ASSERT_GT(res.nodeCBRCosts[0].toDouble(), 0.0);

    // Predicate matches every document so cardinalities are the same.
    ASSERT_EQ(100.0, res.collCardinalities[1].toDouble());
    ASSERT_EQ(100.0, res.nodeCardinalitiesOriginalFilter[1].toDouble());
    ASSERT_GT(res.nodeCBRCosts[1].toDouble(), 0.0);
}

// A filter that matches nothing gives every index scan a zero estimate. Outside of join
// optimization that makes those plans non-estimable and hands them to the multi-planner, but
// join optimization has no multi-planner to fall back to, so it must still get one costed plan.
TEST_F(SingleTableAccessTestFixture, ZeroScanEstimateStillYieldsSingleCostedPlan) {
    auto opCtx = operationContext();
    auto nss = NamespaceString::createNamespaceString_forTest("test", "coll");

    std::vector<BSONObj> docs;
    for (int i = 0; i < 10; ++i) {
        docs.push_back(BSON("_id" << i << "a" << 1 << "b" << i));
    }
    ce::createCollAndInsertDocuments(opCtx, nss, docs);

    {
        auto mca = multipleCollectionAccessor(opCtx, {nss});
        auto uuid = mca.lookupCollection(nss)->uuid();

        createIndex(uuid, fromjson("{a: 1}"), "a_1");
        createIndex(uuid, fromjson("{b: 1}"), "b_1");
    }

    // Get new MultiCollectionAccessor after all DDLs are done.
    auto mca = multipleCollectionAccessor(opCtx, {nss});

    SamplingEstimatorMap estimators;
    estimators[nss] = samplingEstimator(mca, nss, 1.0);

    // No document has a = 2 or b = 100, so both candidate index scans are estimated at zero.
    MutableJoinGraph mgraph;
    auto node =
        mgraph.addNode(nss, makeCanonicalQuery(nss, fromjson("{a: 2, b: 100}")), boost::none);
    ASSERT(node);

    JoinGraph graph(std::move(mgraph));
    OpDebug::JoinOptimizationMetrics metrics;  // Unused for testing.
    metrics.planEnumerationMetrics.emplace();
    auto swRes = singleTableAccessPlans(opCtx, mca, graph, estimators, metrics);
    ASSERT_OK(swRes);

    auto& res = swRes.getValue();
    ASSERT_EQ(1, res.cbrCqQsns.size());
    auto soln = res.cbrCqQsns.at(graph.accessPathAt(*node)).get();
    ASSERT(soln);
    ASSERT_EQ(soln->getFirstNodeByType(STAGE_IXSCAN).second, 1);
    ASSERT_EQ(1, res.nodeCBRCosts.size());
    ASSERT_GT(res.nodeCBRCosts[0].toDouble(), 0.0);
}

TEST_F(SingleTableAccessTestFixture, SoleUnestimablePlanFails) {
    auto opCtx = operationContext();
    auto nss = NamespaceString::createNamespaceString_forTest("test", "coll");

    std::vector<BSONObj> docs;
    for (int i = 0; i < 10; ++i) {
        docs.push_back(BSON("_id" << i << "a" << i));
    }
    ce::createCollAndInsertDocuments(opCtx, nss, docs);
    auto mca = multipleCollectionAccessor(opCtx, {nss});

    SamplingEstimatorMap estimators;
    estimators[nss] = samplingEstimator(mca, nss, 1.0);

    auto cq = makeCanonicalQuery(nss);
    QueryMetadataBitSet sortKey;
    sortKey.set(DocumentMetadataFields::kSortKey);
    cq->requestAdditionalMetadata(sortKey);

    MutableJoinGraph mgraph;
    ASSERT(mgraph.addNode(nss, std::move(cq), boost::none));

    JoinGraph graph(std::move(mgraph));
    OpDebug::JoinOptimizationMetrics metrics;
    metrics.planEnumerationMetrics.emplace();
    auto swRes = singleTableAccessPlans(opCtx, mca, graph, estimators, metrics);
    ASSERT_EQ(ErrorCodes::NoQueryExecutionPlans, swRes.getStatus().code());
    ASSERT_EQ(JoinFallbackReason::kCbrCouldNotEstimateSingleTablePlan, *metrics.fallbackReason);
}

TEST_F(SingleTableAccessTestFixture, MultipleUnrankablePlansFail) {
    auto opCtx = operationContext();
    auto nss = NamespaceString::createNamespaceString_forTest("test", "coll");

    std::vector<BSONObj> docs;
    for (int i = 0; i < 10; ++i) {
        docs.push_back(BSON("_id" << i << "a" << i << "b" << i));
    }
    ce::createCollAndInsertDocuments(opCtx, nss, docs);

    {
        auto mca = multipleCollectionAccessor(opCtx, {nss});
        auto uuid = mca.lookupCollection(nss)->uuid();
        createIndex(uuid, fromjson("{a: 1}"), "a_1");
        createIndex(uuid, fromjson("{b: 1}"), "b_1");
    }

    auto mca = multipleCollectionAccessor(opCtx, {nss});
    SamplingEstimatorMap estimators;
    estimators[nss] = samplingEstimator(mca, nss, 1.0);

    auto cq = makeCanonicalQuery(nss, fromjson("{a: 1, b: 1}"));
    QueryMetadataBitSet sortKey;
    sortKey.set(DocumentMetadataFields::kSortKey);
    cq->requestAdditionalMetadata(sortKey);

    MutableJoinGraph mgraph;
    ASSERT(mgraph.addNode(nss, std::move(cq), boost::none));

    JoinGraph graph(std::move(mgraph));
    OpDebug::JoinOptimizationMetrics metrics;
    metrics.planEnumerationMetrics.emplace();
    auto swRes = singleTableAccessPlans(opCtx, mca, graph, estimators, metrics);
    ASSERT_EQ(ErrorCodes::NoQueryExecutionPlans, swRes.getStatus().code());
    ASSERT_EQ(JoinFallbackReason::kCbrFailedToFindBestSingleTablePlan, *metrics.fallbackReason);
}

// Query settings for 'test.coll' allowing only index {a: 1}.
BSONObj indexHintsOnlyA() {
    return fromjson(
        R"({indexHints: [{ns: {db: "test", coll: "coll"}, allowedIndexes: [{a: 1}]}]})");
}

struct SingleNodePlanOutcome {
    Status status = Status::OK();
    bool usesCollScan = false;
    bool usesIndexScan = false;
};

// Plans a single-node join graph over 'test.coll' (10 docs, indexes {a: 1} and {b: 1}) for
// 'filter', under whichever query settings and knobs are installed at the call.
SingleNodePlanOutcome planSingleNode(SingleTableAccessTestFixture& fixture, BSONObj filter) {
    auto opCtx = fixture.operationContext();
    auto nss = NamespaceString::createNamespaceString_forTest("test", "coll");

    // A test may plan more than once, so create the collection only the first time.
    if (!multipleCollectionAccessor(opCtx, {nss}).lookupCollection(nss)) {
        std::vector<BSONObj> docs;
        for (int i = 0; i < 10; ++i) {
            docs.push_back(BSON("_id" << i << "a" << i << "b" << i));
        }
        ce::createCollAndInsertDocuments(opCtx, nss, docs);
        auto mca = multipleCollectionAccessor(opCtx, {nss});
        auto uuid = mca.lookupCollection(nss)->uuid();
        fixture.createIndex(uuid, fromjson("{a: 1}"), "a_1");
        fixture.createIndex(uuid, fromjson("{b: 1}"), "b_1");
    }

    // Get new MultiCollectionAccessor after all DDLs are done.
    auto mca = multipleCollectionAccessor(opCtx, {nss});
    SamplingEstimatorMap estimators;
    estimators[nss] = fixture.samplingEstimator(mca, nss, 1.0);

    MutableJoinGraph mgraph;
    auto node = mgraph.addNode(nss, fixture.makeCanonicalQuery(nss, filter), boost::none);
    ASSERT(node);
    JoinGraph graph(std::move(mgraph));

    OpDebug::JoinOptimizationMetrics metrics;  // Unused for testing.
    metrics.planEnumerationMetrics.emplace();
    auto swRes = singleTableAccessPlans(opCtx, mca, graph, estimators, metrics);

    SingleNodePlanOutcome outcome;
    outcome.status = swRes.getStatus();
    if (swRes.isOK()) {
        const auto* soln = swRes.getValue().cbrCqQsns.at(graph.accessPathAt(*node)).get();
        ASSERT(soln);
        outcome.usesCollScan = soln->getFirstNodeByType(STAGE_COLLSCAN).second > 0;
        outcome.usesIndexScan = soln->getFirstNodeByType(STAGE_IXSCAN).second > 0;
    }
    return outcome;
}

// Settings only allow {a: 1}, so a filter on 'b' cannot use the {b: 1} index and falls back to
// collscan.
TEST_F(SingleTableAccessTestFixture, IndexHintsExcludeUnhintedIndex) {
    query_settings::QuerySettingsGuardForTest guard(operationContext(), indexHintsOnlyA());
    auto outcome = planSingleNode(*this, fromjson("{b: 5}"));
    ASSERT_OK(outcome.status);
    ASSERT_TRUE(outcome.usesCollScan);
    ASSERT_FALSE(outcome.usesIndexScan);
}

// Index hints without $natural forbid collection scans, but join optimization lifts this
// restriction so every node gets a plan. A collection scan is therefore available, unless
// 'notablescan' applies to the query (some queries exempt, see 'noTableScanKnobApplies').

// Collection scans are available when hint doesn't include $natural.
TEST_F(SingleTableAccessTestFixture, IndexHintsWithoutNaturalAllowCollScan) {
    query_settings::QuerySettingsGuardForTest guard(operationContext(), indexHintsOnlyA());
    auto outcome = planSingleNode(*this, BSONObj());
    ASSERT_OK(outcome.status);
    ASSERT_TRUE(outcome.usesCollScan);
}

// Collection scans are unavailable when 'notablescan' is set.
TEST_F(SingleTableAccessTestFixture, IndexHintsDoNotOverrideNoTableScan) {
    QueryKnobGuardForTest noTableScan(operationContext(), "notablescan", true);
    query_settings::QuerySettingsGuardForTest guard(operationContext(), indexHintsOnlyA());
    // Must include a filter for 'notablescan' to apply.
    auto outcome = planSingleNode(*this, fromjson("{b: 5}"));
    // Index hint on {a: 1} excludes index {b: 1}, and the collection scan fallback is forbidden.
    ASSERT_EQ(ErrorCodes::NoQueryExecutionPlans, outcome.status.code());
}

// Collection scans are available when 'notablescan' is set but the filter is empty.
TEST_F(SingleTableAccessTestFixture, EmptyFilterCollScanAllowedUnderNoTableScanWithIndexHints) {
    QueryKnobGuardForTest noTableScan(operationContext(), "notablescan", true);
    query_settings::QuerySettingsGuardForTest guard(operationContext(), indexHintsOnlyA());
    auto outcome = planSingleNode(*this, BSONObj());
    ASSERT_OK(outcome.status);
    ASSERT_TRUE(outcome.usesCollScan);
}

TEST_F(SingleTableAccessTestFixture, MultikeyIndexScanPlanFails) {
    auto opCtx = operationContext();
    auto nss = NamespaceString::createNamespaceString_forTest("test", "coll");

    std::vector<BSONObj> docs;
    for (int i = 0; i < 10; ++i) {
        docs.push_back(BSON("_id" << i << "a" << BSON_ARRAY(i)));
    }
    ce::createCollAndInsertDocuments(opCtx, nss, docs);

    {
        auto mca = multipleCollectionAccessor(opCtx, {nss});
        createIndex(mca.lookupCollection(nss)->uuid(), fromjson("{a: 1}"), "a_1");
    }

    auto mca = multipleCollectionAccessor(opCtx, {nss});
    SamplingEstimatorMap estimators;
    estimators[nss] = samplingEstimator(mca, nss, 1.0);

    MutableJoinGraph mgraph;
    auto node = mgraph.addNode(nss, makeCanonicalQuery(nss, fromjson("{a: 42}")), boost::none);
    ASSERT(node);

    JoinGraph graph(std::move(mgraph));
    OpDebug::JoinOptimizationMetrics metrics;
    metrics.planEnumerationMetrics.emplace();
    auto swRes = singleTableAccessPlans(opCtx, mca, graph, estimators, metrics);
    ASSERT_EQ(ErrorCodes::NoQueryExecutionPlans, swRes.getStatus().code());
    ASSERT_EQ(JoinFallbackReason::kSingleTablePlanUnsupportedIndex, *metrics.fallbackReason);
}

}  // namespace mongo::join_ordering
