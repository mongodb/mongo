// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

/**
 * This file contains tests for mongo/db/query/get_executor.h
 */

#include "mongo/db/query/query_planner_params.h"

#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj_comparator_interface.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/bson/simple_bsonobj_comparator.h"
#include "mongo/db/exec/index_path_projection.h"
#include "mongo/db/exec/projection_executor_builder.h"
#include "mongo/db/index_names.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/pipeline/expression_context_for_test.h"
#include "mongo/db/query/compiler/logical_model/projection/projection_parser.h"
#include "mongo/db/query/compiler/logical_model/projection/projection_policies.h"
#include "mongo/db/query/distinct_access.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/query/get_executor.h"
#include "mongo/db/query/plan_ranking/plan_ranker_reason.h"
#include "mongo/db/query/query_knobs/query_knob_configuration_test_util.h"
#include "mongo/db/query/query_settings.h"
#include "mongo/db/query/query_settings/query_settings_gen.h"
#include "mongo/db/query/query_settings_decoration.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/db/shard_role/shard_catalog/collection_mock.h"
#include "mongo/stdx/unordered_set.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"

#include <string>
#include <utility>

#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo {
namespace {

const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.collection");

class QueryPlannerParamsTest : public ServiceContextTest {
protected:
    void setUp() override {
        ServiceContextTest::setUp();
        _opCtx = makeOperationContext();
    }

    /**
     * Utility functions to create a CanonicalQuery
     */
    std::unique_ptr<CanonicalQuery> canonicalize(const NamespaceString& targetNss,
                                                 const char* queryStr,
                                                 const char* sortStr,
                                                 const char* projStr) {
        auto findCommand = std::make_unique<FindCommandRequest>(targetNss);
        findCommand->setFilter(fromjson(queryStr));
        findCommand->setSort(fromjson(sortStr));
        findCommand->setProjection(fromjson(projStr));
        return std::make_unique<CanonicalQuery>(CanonicalQueryParams{
            .expCtx = ExpressionContextBuilder{}.fromRequest(_opCtx.get(), *findCommand).build(),
            .parsedFind = ParsedFindCommandParams{std::move(findCommand)}});
    }

    auto createProjectionExecutor(const BSONObj& spec, const ProjectionPolicies& policies) {
        const boost::intrusive_ptr<ExpressionContextForTest> expCtx(
            new ExpressionContextForTest(_opCtx.get()));
        auto projection = projection_ast::parseAndAnalyze(expCtx, spec, policies);
        auto executor = projection_executor::buildProjectionExecutor(
            expCtx, &projection, policies, projection_executor::kDefaultBuilderParams);
        return WildcardProjection{std::move(executor)};
    }

    /**
     * Asserts index filters are applied correctly and the list of available indexes after
     * application equals to 'expectedFilteredNames'.
     */
    void assertIndexFiltersApplication(std::vector<IndexEntry> indexes,
                                       BSONObjSet keyPatterns,
                                       stdx::unordered_set<std::string> indexNames,
                                       stdx::unordered_set<std::string> expectedFilteredNames) {
        // Create collection.
        std::shared_ptr<Collection> collection = std::make_shared<CollectionMock>(nss);
        auto catalog = CollectionCatalog::get(_opCtx.get());
        catalog->onCreateCollection(_opCtx.get(), collection);
        auto collectionPtr = CollectionPtr(catalog->establishConsistentCollection(
            _opCtx.get(), nss, /*readTimestamp=*/boost::none));

        // Retrieve query settings decoration.
        auto& querySettings = *QuerySettingsDecoration::get(collectionPtr->getSharedDecorations());

        // Ensure getAllowedIndices() returns boost::none if no index filters are specified for the
        // query shape.
        std::unique_ptr<CanonicalQuery> cq(canonicalize(nss, "{a: 1}", "{}", "{}"));
        ASSERT_FALSE(querySettings.getAllowedIndicesFilter(*cq));

        // Set index filter on the given query shape.
        querySettings.setAllowedIndices(*cq, keyPatterns, indexNames);

        // "Fill out" planner params and apply the index filters.
        QueryPlannerParams plannerParams(QueryPlannerParams::ArgsForTest{});
        plannerParams.mainCollectionInfo.indexes = indexes;
        plannerParams.applyIndexFilters(*cq.get(), collectionPtr);
        ASSERT_EQ(expectedFilteredNames.size(), plannerParams.mainCollectionInfo.indexes.size());
        for (const auto& indexEntry : plannerParams.mainCollectionInfo.indexes) {
            ASSERT_TRUE(expectedFilteredNames.find(indexEntry.identifier.catalogName) !=
                        expectedFilteredNames.end());
        }
    }

    ServiceContext::UniqueOperationContext _opCtx;
};

/**
 * Make a minimal IndexEntry from just a key pattern and a name.
 */
IndexEntry buildSimpleIndexEntry(const BSONObj& kp, const std::string& indexName) {
    return {kp,
            IndexNames::nameToType(IndexNames::findPluginName(kp)),
            IndexConfig::kLatestIndexVersion,
            false,
            {},
            {},
            false,
            false,
            CoreIndexInfo::Identifier(indexName),
            {},
            nullptr};
}

/**
 * Make a minimal IndexEntry from just a key pattern and a name. Include a wildcardProjection which
 * is neccesary for wildcard indicies.
 */
IndexEntry buildWildcardIndexEntry(const BSONObj& kp,
                                   const WildcardProjection& wcProj,
                                   const std::string& indexName) {
    return {kp,
            IndexNames::nameToType(IndexNames::findPluginName(kp)),
            IndexConfig::kLatestIndexVersion,
            false,
            {},
            {},
            false,
            false,
            CoreIndexInfo::Identifier(indexName),
            {},
            &wcProj};
}

query_settings::IndexHintSpec buildIndexHintSpec(const NamespaceString& targetNss,
                                                 std::vector<IndexHint> allowedIndexes) {
    NamespaceSpec nsSpec;
    nsSpec.setDb(targetNss.dbName());
    nsSpec.setColl(targetNss.coll());
    return query_settings::IndexHintSpec(nsSpec, std::move(allowedIndexes));
}

// Use of index filters to select compound index over single key index.
TEST_F(QueryPlannerParamsTest, GetAllowedIndices) {
    assertIndexFiltersApplication(
        {buildSimpleIndexEntry(fromjson("{a: 1}"), "a_1"),
         buildSimpleIndexEntry(fromjson("{a: 1, b: 1}"), "a_1_b_1"),
         buildSimpleIndexEntry(fromjson("{a: 1, c: 1}"), "a_1_c_1")},
        SimpleBSONObjComparator::kInstance.makeBSONObjSet({fromjson("{a: 1, b: 1}")}),
        stdx::unordered_set<std::string>{},
        {"a_1_b_1"});
}

// Setting index filter referring to non-existent indexes
// will effectively disregard the index catalog and
// result in the planner generating a collection scan.
TEST_F(QueryPlannerParamsTest, GetAllowedIndicesNonExistentIndexKeyPatterns) {
    assertIndexFiltersApplication(
        {buildSimpleIndexEntry(fromjson("{a: 1}"), "a_1"),
         buildSimpleIndexEntry(fromjson("{a: 1, b: 1}"), "a_1_b_1"),
         buildSimpleIndexEntry(fromjson("{a: 1, c: 1}"), "a_1_c_1")},
        SimpleBSONObjComparator::kInstance.makeBSONObjSet({fromjson("{nosuchfield: 1}")}),
        stdx::unordered_set<std::string>{},
        stdx::unordered_set<std::string>{});
}

// This test case shows how to force query execution to use
// an index that orders items in descending order.
TEST_F(QueryPlannerParamsTest, GetAllowedIndicesDescendingOrder) {
    assertIndexFiltersApplication(
        {buildSimpleIndexEntry(fromjson("{a: 1}"), "a_1"),
         buildSimpleIndexEntry(fromjson("{a: -1}"), "a_-1")},
        SimpleBSONObjComparator::kInstance.makeBSONObjSet({fromjson("{a: -1}")}),
        stdx::unordered_set<std::string>{},
        {"a_-1"});
}

TEST_F(QueryPlannerParamsTest, GetAllowedIndicesMatchesByName) {
    assertIndexFiltersApplication({buildSimpleIndexEntry(fromjson("{a: 1}"), "a_1"),
                                   buildSimpleIndexEntry(fromjson("{a: 1}"), "a_1:en")},
                                  // BSONObjSet default constructor is explicit, so we cannot
                                  // copy-list-initialize until C++14.
                                  SimpleBSONObjComparator::kInstance.makeBSONObjSet(),
                                  {"a_1"},
                                  {"a_1"});
}

TEST_F(QueryPlannerParamsTest, GetAllowedIndicesMatchesMultipleIndexesByKey) {
    assertIndexFiltersApplication(
        {buildSimpleIndexEntry(fromjson("{a: 1}"), "a_1"),
         buildSimpleIndexEntry(fromjson("{a: 1}"), "a_1:en")},
        SimpleBSONObjComparator::kInstance.makeBSONObjSet({fromjson("{a: 1}")}),
        stdx::unordered_set<std::string>{},
        {"a_1", "a_1:en"});
}

TEST_F(QueryPlannerParamsTest, GetAllowedWildcardIndicesByKey) {
    auto wcProj = createProjectionExecutor(
        fromjson("{_id: 0}"),
        {ProjectionPolicies::DefaultIdPolicy::kExcludeId,
         ProjectionPolicies::ArrayRecursionPolicy::kDoNotRecurseNestedArrays});
    assertIndexFiltersApplication(
        {buildWildcardIndexEntry(BSON("$**" << 1), wcProj, "$**_1"),
         buildSimpleIndexEntry(fromjson("{a: 1}"), "a_1"),
         buildSimpleIndexEntry(fromjson("{a: 1, b: 1}"), "a_1_b_1"),
         buildSimpleIndexEntry(fromjson("{a: 1, c: 1}"), "a_1_c_1")},
        SimpleBSONObjComparator::kInstance.makeBSONObjSet({BSON("$**" << 1)}),
        stdx::unordered_set<std::string>{},
        {"$**_1"});
}

TEST_F(QueryPlannerParamsTest, GetAllowedWildcardIndicesByName) {
    auto wcProj = createProjectionExecutor(
        fromjson("{_id: 0}"),
        {ProjectionPolicies::DefaultIdPolicy::kExcludeId,
         ProjectionPolicies::ArrayRecursionPolicy::kDoNotRecurseNestedArrays});
    assertIndexFiltersApplication({buildWildcardIndexEntry(BSON("$**" << 1), wcProj, "$**_1"),
                                   buildSimpleIndexEntry(fromjson("{a: 1}"), "a_1"),
                                   buildSimpleIndexEntry(fromjson("{a: 1, b: 1}"), "a_1_b_1"),
                                   buildSimpleIndexEntry(fromjson("{a: 1, c: 1}"), "a_1_c_1")},
                                  SimpleBSONObjComparator::kInstance.makeBSONObjSet(),
                                  {"$**_1"},
                                  {"$**_1"});
}

TEST_F(QueryPlannerParamsTest, GetAllowedPathSpecifiedWildcardIndicesByKey) {
    auto wcProj = createProjectionExecutor(
        fromjson("{_id: 0}"),
        {ProjectionPolicies::DefaultIdPolicy::kExcludeId,
         ProjectionPolicies::ArrayRecursionPolicy::kDoNotRecurseNestedArrays});
    assertIndexFiltersApplication(
        {buildWildcardIndexEntry(BSON("a.$**" << 1), wcProj, "a.$**_1"),
         buildSimpleIndexEntry(fromjson("{a: 1}"), "a_1"),
         buildSimpleIndexEntry(fromjson("{a: 1, b: 1}"), "a_1_b_1"),
         buildSimpleIndexEntry(fromjson("{a: 1, c: 1}"), "a_1_c_1")},
        SimpleBSONObjComparator::kInstance.makeBSONObjSet({BSON("a.$**" << 1)}),
        stdx::unordered_set<std::string>{},
        {"a.$**_1"});
}

TEST_F(QueryPlannerParamsTest, GetAllowedPathSpecifiedWildcardIndicesByName) {
    auto wcProj = createProjectionExecutor(
        fromjson("{_id: 0}"),
        {ProjectionPolicies::DefaultIdPolicy::kExcludeId,
         ProjectionPolicies::ArrayRecursionPolicy::kDoNotRecurseNestedArrays});
    assertIndexFiltersApplication({buildWildcardIndexEntry(BSON("a.$**" << 1), wcProj, "a.$**_1"),
                                   buildSimpleIndexEntry(fromjson("{a: 1}"), "a_1"),
                                   buildSimpleIndexEntry(fromjson("{a: 1, b: 1}"), "a_1_b_1"),
                                   buildSimpleIndexEntry(fromjson("{a: 1, c: 1}"), "a_1_c_1")},
                                  SimpleBSONObjComparator::kInstance.makeBSONObjSet(),
                                  {"a.$**_1"},
                                  {"a.$**_1"});
}

TEST_F(QueryPlannerParamsTest, isComponentOfPathMultikeyNoMetadata) {
    BSONObj indexKey = BSON("a" << 1 << "b.c" << -1);
    MultikeyPaths multikeyInfo = {};

    ASSERT_TRUE(isAnyComponentOfPathOrProjectionMultikey(indexKey, true, multikeyInfo, "a"));
    ASSERT_TRUE(isAnyComponentOfPathOrProjectionMultikey(indexKey, true, multikeyInfo, "b.c"));

    ASSERT_FALSE(isAnyComponentOfPathOrProjectionMultikey(indexKey, false, multikeyInfo, "a"));
    ASSERT_FALSE(isAnyComponentOfPathOrProjectionMultikey(indexKey, false, multikeyInfo, "b.c"));
}

TEST_F(QueryPlannerParamsTest, isComponentOfPathMultikeyWithMetadata) {
    BSONObj indexKey = BSON("a" << 1 << "b.c" << -1);
    MultikeyPaths multikeyInfo = {{}, {1}};

    ASSERT_FALSE(isAnyComponentOfPathOrProjectionMultikey(indexKey, true, multikeyInfo, "a"));
    ASSERT_TRUE(isAnyComponentOfPathOrProjectionMultikey(indexKey, true, multikeyInfo, "b.c"));
}

TEST_F(QueryPlannerParamsTest, isComponentOfPathMultikeyWithEmptyMetadata) {
    BSONObj indexKey = BSON("a" << 1 << "b.c" << -1);

    MultikeyPaths multikeyInfoAllPathsScalar = {{}, {}};
    ASSERT_FALSE(
        isAnyComponentOfPathOrProjectionMultikey(indexKey, false, multikeyInfoAllPathsScalar, "a"));
    ASSERT_FALSE(isAnyComponentOfPathOrProjectionMultikey(
        indexKey, false, multikeyInfoAllPathsScalar, "b.c"));
}

TEST_F(QueryPlannerParamsTest, isComponentOfProjectionMultikeyWithMetadata) {
    BSONObj indexKey = BSON("a" << 1 << "b.c" << -1);
    MultikeyPaths multikeyInfo = {{}, {1}};

    ASSERT_FALSE(isAnyComponentOfPathOrProjectionMultikey(indexKey, true, multikeyInfo, "a"));

    OrderedPathSet projectionFields = {"b.c"};
    ASSERT_TRUE(isAnyComponentOfPathOrProjectionMultikey(
        indexKey, true, multikeyInfo, "a", projectionFields, false));
    ASSERT_FALSE(isAnyComponentOfPathOrProjectionMultikey(
        indexKey, true, multikeyInfo, "a", projectionFields, true));
    ASSERT_TRUE(isAnyComponentOfPathOrProjectionMultikey(
        indexKey, true, multikeyInfo, "b.c", projectionFields, false));
}

// ---------------------------------------------------------------------------
// planRanker feature flag enforcement in ArgsForSingleCollectionQuery constructor
// ---------------------------------------------------------------------------

// When gFeatureFlagCostBasedRanker is disabled the constructor must override any configured
// planRanker back to kMultiPlanner, regardless of what was passed in args. The rewrite destroys
// the knob's provenance, so it must also record kCBRFeatureFlagDisabled as the overwrite reason.
TEST_F(QueryPlannerParamsTest, PlanRankerForcedToMultiPlannerWhenFlagDisabled) {
    unittest::ServerParameterGuard flagGuard{"featureFlagCostBasedRanker", false};
    auto cq = canonicalize(nss, "{}", "{}", "{}");
    QueryPlannerParams params(QueryPlannerParams::ArgsForSingleCollectionQuery{
        .opCtx = _opCtx.get(),
        .canonicalQuery = *cq,
        .collections = MultipleCollectionAccessor{},
        .plannerOptions = QueryPlannerParams::DEFAULT,
        .planRanker = QueryPlanRankerEnum::kCostBased,
    });
    ASSERT_EQ(params.planRanker, QueryPlanRankerEnum::kMultiPlanner);
    ASSERT_FALSE(params.isCBREnabled());
    ASSERT_TRUE(params.planRankerOverwriteReason.has_value());
    ASSERT_EQ(*params.planRankerOverwriteReason, PlanRankerReason::kCBRFeatureFlagDisabled);
    ASSERT_EQ(*params.getPlanRankerReasonFromConfig(), PlanRankerReason::kCBRFeatureFlagDisabled);
}

// When gFeatureFlagCostBasedRanker is enabled the configured planRanker is left untouched: no
// overwrite reason is recorded, and the config reason resolves to kQueryPlanRankerKnob (an explicit
// knob value).
TEST_F(QueryPlannerParamsTest, PlanRankerPreservedWhenFlagEnabled) {
    auto cq = canonicalize(nss, "{}", "{}", "{}");
    QueryPlannerParams params(QueryPlannerParams::ArgsForSingleCollectionQuery{
        .opCtx = _opCtx.get(),
        .canonicalQuery = *cq,
        .collections = MultipleCollectionAccessor{},
        .plannerOptions = QueryPlannerParams::DEFAULT,
        .planRanker = QueryPlanRankerEnum::kCostBased,
    });
    ASSERT_EQ(params.planRanker, QueryPlanRankerEnum::kCostBased);
    ASSERT_TRUE(params.isCBREnabled());
    ASSERT_FALSE(params.planRankerOverwriteReason.has_value());
    ASSERT_EQ(*params.getPlanRankerReasonFromConfig(), PlanRankerReason::kQueryPlanRankerKnob);
}

// An unrewritten kMixed ranker has no config-fixed reason: the ranker choice is decided by the
// mixed strategy at planning time, which records its own reason.
TEST_F(QueryPlannerParamsTest, MixedPlanRankerHasNoConfigReason) {
    auto cq = canonicalize(nss, "{}", "{}", "{}");
    QueryPlannerParams params(QueryPlannerParams::ArgsForSingleCollectionQuery{
        .opCtx = _opCtx.get(),
        .canonicalQuery = *cq,
        .collections = MultipleCollectionAccessor{},
        .plannerOptions = QueryPlannerParams::DEFAULT,
        .planRanker = QueryPlanRankerEnum::kMixed,
    });
    ASSERT_EQ(params.planRanker, QueryPlanRankerEnum::kMixed);
    ASSERT_FALSE(params.planRankerOverwriteReason.has_value());
    ASSERT_FALSE(params.getPlanRankerReasonFromConfig().has_value());
}

TEST_F(QueryPlannerParamsTest, IndexAllowedByQuerySettingsKeyPatternMatchesKeyPatternOnly) {
    const std::vector<IndexHint> allowed{IndexHint(fromjson("{a: 1}"))};
    ASSERT_TRUE(indexAllowedByQuerySettings(allowed, fromjson("{a: 1}"), "a_1"));
    // The name is ignored for a key pattern hint.
    ASSERT_TRUE(indexAllowedByQuerySettings(allowed, fromjson("{a: 1}"), "zzz"));
    // A name equal to the hinted key pattern's default name is ignored.
    ASSERT_FALSE(indexAllowedByQuerySettings(allowed, fromjson("{b: 1}"), "a_1"));
    ASSERT_FALSE(indexAllowedByQuerySettings(allowed, fromjson("{a: -1}"), "a_-1"));
}

TEST_F(QueryPlannerParamsTest, IndexAllowedByQuerySettingsNameMatchesNameOnly) {
    const std::vector<IndexHint> allowed{IndexHint("b_1")};
    ASSERT_TRUE(indexAllowedByQuerySettings(allowed, fromjson("{b: 1}"), "b_1"));
    // The key-pattern is ignored for a name hint.
    ASSERT_TRUE(indexAllowedByQuerySettings(allowed, fromjson("{zzz: 1}"), "b_1"));
    // A matching key pattern is ignored for a name hint.
    ASSERT_FALSE(indexAllowedByQuerySettings(allowed, fromjson("{b: 1}"), "zzz"));
    ASSERT_FALSE(indexAllowedByQuerySettings(allowed, fromjson("{b: -1}"), "b_-1"));
}

TEST_F(QueryPlannerParamsTest, IndexAllowedByQuerySettingsNaturalHintNeverMatchesAnIndex) {
    const std::vector<IndexHint> allowed{
        IndexHint(NaturalOrderHint(NaturalOrderHint::Direction::kForward))};
    ASSERT_FALSE(indexAllowedByQuerySettings(allowed, fromjson("{a: 1}"), "a_1"));
    ASSERT_FALSE(indexAllowedByQuerySettings(allowed, fromjson("{$natural: 1}"), "$natural"));
}

TEST_F(QueryPlannerParamsTest, GetAllowedIndexesForCollectionReturnsHintsOfMatchingNamespace) {
    const auto otherNss = NamespaceString::createNamespaceString_forTest("test.other");
    const query_settings::IndexHintSpecs hintSpecs{
        buildIndexHintSpec(otherNss, {IndexHint("other_idx")}),
        buildIndexHintSpec(nss, {IndexHint(fromjson("{a: 1}")), IndexHint("b_1")})};

    const auto allowed = getAllowedIndexesForCollection(nss, hintSpecs, boost::none);
    ASSERT_TRUE(allowed.has_value());
    ASSERT_EQ(2U, allowed->size());
    ASSERT_TRUE(indexAllowedByQuerySettings(*allowed, fromjson("{a: 1}"), "a_1"));
    ASSERT_TRUE(indexAllowedByQuerySettings(*allowed, fromjson("{b: 1}"), "b_1"));
    ASSERT_FALSE(indexAllowedByQuerySettings(*allowed, fromjson("{x: 1}"), "other_idx"));
}

TEST_F(QueryPlannerParamsTest, GetAllowedIndexesForCollectionIsNoneWhenNamespaceUnconstrained) {
    const auto otherNss = NamespaceString::createNamespaceString_forTest("test.other");
    const query_settings::IndexHintSpecs hintSpecs{
        buildIndexHintSpec(otherNss, {IndexHint("other_idx")})};
    ASSERT_FALSE(getAllowedIndexesForCollection(nss, hintSpecs, boost::none).has_value());
}

TEST_F(QueryPlannerParamsTest, NoTableScanKnobAppliesIsFalseWhenKnobIsOff) {
    const auto cq = canonicalize(nss, "{a: 1}", "{}", "{}");
    ASSERT_FALSE(noTableScanKnobApplies(*cq));
}

TEST_F(QueryPlannerParamsTest, NoTableScanKnobAppliesToQueryWithFilter) {
    QueryKnobGuardForTest noTableScan(_opCtx.get(), "notablescan", true);
    const auto cq = canonicalize(nss, "{a: 1}", "{}", "{}");
    ASSERT_TRUE(noTableScanKnobApplies(*cq));
}

// 'notablescan' ignores empty queries, system collections, and internal databases.
TEST_F(QueryPlannerParamsTest, NoTableScanKnobAppliesExemptions) {
    QueryKnobGuardForTest noTableScan(_opCtx.get(), "notablescan", true);

    const auto cqEmptyQuery = canonicalize(nss, "{}", "{}", "{}");
    ASSERT_FALSE(noTableScanKnobApplies(*cqEmptyQuery));

    const auto systemNss = NamespaceString::createNamespaceString_forTest("test.system.profile");
    const auto cqSystemNss = canonicalize(systemNss, "{a: 1}", "{}", "{}");
    ASSERT_FALSE(noTableScanKnobApplies(*cqSystemNss));

    for (const char* internalNss : {"admin.coll", "local.coll", "config.coll"}) {
        const auto ns = NamespaceString::createNamespaceString_forTest(internalNss);
        const auto cq = canonicalize(ns, "{a: 1}", "{}", "{}");
        ASSERT_FALSE(noTableScanKnobApplies(*cq)) << internalNss;
    }
}

}  // namespace
}  // namespace mongo
