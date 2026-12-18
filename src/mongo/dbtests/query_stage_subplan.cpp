// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/db/client.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/exec/classic/plan_stage.h"
#include "mongo/db/exec/classic/sort.h"
#include "mongo/db/exec/classic/subplan.h"
#include "mongo/db/exec/classic/subplanning_utils.h"
#include "mongo/db/exec/classic/working_set.h"
#include "mongo/db/exec/plan_cache_util.h"
#include "mongo/db/index_builds/index_build_test_helpers.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/query/canonical_query.h"
#include "mongo/db/query/compiler/parsers/matcher/expression_parser.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/query/mock_yield_policies.h"
#include "mongo/db/query/parsed_find_command.h"
#include "mongo/db/query/query_execution_knobs_gen.h"
#include "mongo/db/query/query_integration_knobs_gen.h"
#include "mongo/db/query/query_knobs/query_knob_configuration_test_util.h"
#include "mongo/db/query/query_optimization_knobs_gen.h"
#include "mongo/db/query/query_planner_params.h"
#include "mongo/db/query/query_request_helper.h"
#include "mongo/db/service_context.h"
#include "mongo/dbtests/dbtests.h"  // IWYU pragma: keep
#include "mongo/platform/atomic.h"
#include "mongo/rpc/op_msg.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/clock_source.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo {
namespace {

static const NamespaceString nss =
    NamespaceString::createNamespaceString_forTest("unittests.QueryStageSubplan");

class AutoYieldPolicy final : public MockYieldPolicy {
public:
    AutoYieldPolicy(OperationContext* opCtx, ClockSource* clockSource)
        // This policy is not downgraded to INTERRUPT_ONLY by the dbtest fixture's write locks.
        // Both virtual methods are overridden, so no timeout is actually triggered.
        : MockYieldPolicy(opCtx, clockSource, PlanYieldPolicy::YieldPolicy::ALWAYS_TIME_OUT) {}

    bool doShouldYieldOrInterrupt(OperationContext*) override {
        return true;
    }

    Status yieldOrInterrupt(OperationContext*,
                            const std::function<void()>&,
                            RestoreContext::RestoreType,
                            const std::function<void()>& = nullptr) override {
        return Status::OK();
    }
};

void appendSortYieldCounts(const PlanStage& stage, std::vector<uint64_t>& yieldCounts) {
    if (stage.stageType() == STAGE_SORT_DEFAULT || stage.stageType() == STAGE_SORT_SIMPLE) {
        yieldCounts.push_back(static_cast<const SortStage&>(stage).numYieldPolicyYieldsForTest());
    }
    for (const auto& child : stage.getChildren()) {
        appendSortYieldCounts(*child, yieldCounts);
    }
}

std::vector<uint64_t> getCandidateSortYieldCounts(const MultiPlanStage& multiPlanStage) {
    std::vector<uint64_t> yieldCounts;
    for (const auto& candidate : multiPlanStage.getChildren()) {
        appendSortYieldCounts(*candidate, yieldCounts);
    }
    return yieldCounts;
}

void assertEachSortCandidateYielded(const std::vector<uint64_t>& yieldCounts,
                                    size_t expectedNumCandidates) {
    ASSERT_EQ(yieldCounts.size(), expectedNumCandidates);
    ASSERT_TRUE(std::all_of(yieldCounts.begin(), yieldCounts.end(), [](auto numYields) {
        return numYields > 0;
    })) << ::testing::PrintToString(yieldCounts);
}

class QueryStageSubplanTest : public unittest::Test {
public:
    QueryStageSubplanTest() : _client(_opCtx.get()) {}

    ~QueryStageSubplanTest() override {
        _client.dropCollection(nss);
    }

    void addIndex(const BSONObj& obj) {
        ASSERT_OK(createIndex(opCtx(), nss.ns_forTest(), obj));
    }

    void addIndexWithWildcardProjection(BSONObj keys, BSONObj wildcardProjection) {
        auto indexSpec = BSON(
            IndexDescriptor::kIndexNameFieldName
            << DBClientBase::genIndexName(keys) << IndexDescriptor::kKeyPatternFieldName << keys
            << IndexDescriptor::kUniqueFieldName << false << IndexDescriptor::kIndexVersionFieldName
            << static_cast<int>(IndexDescriptor::IndexVersion::kV2)
            << IndexDescriptor::kWildcardProjectionFieldName << wildcardProjection);
        ASSERT_OK(createIndexFromSpec(opCtx(), nss.ns_forTest(), indexSpec));
    }

    void dropIndex(DBDirectClient& client, BSONObj keyPattern) {
        client.dropIndex(nss, std::move(keyPattern));
    }

    void insert(const BSONObj& doc) {
        _client.insert(nss, doc);
    }

    OperationContext* opCtx() {
        return _opCtx.get();
    }

    ExpressionContext* expCtx() {
        return _expCtx.get();
    }

    ServiceContext* serviceContext() {
        return _opCtx->getServiceContext();
    }

    std::unique_ptr<SubplanStage> makeSubplanStage(const CollectionAcquisition& coll,
                                                   CanonicalQuery* cq,
                                                   WorkingSet& ws) {
        auto callbacks = SubplanStage::PlanSelectionCallbacks{
            .onPickPlanForBranch =
                plan_cache_util::ConditionalClassicPlanCacheWriter{
                    plan_cache_util::CacheMode::SometimesCache, opCtx(), coll},
            .onPickPlanWholeQuery = plan_cache_util::ClassicPlanCacheWriter{opCtx(), coll},
        };

        return std::make_unique<SubplanStage>(_expCtx.get(), coll, &ws, cq, std::move(callbacks));
    }

protected:
    /**
     * Parses the json string 'findCmd', specifying a find command, to a CanonicalQuery.
     */
    std::unique_ptr<CanonicalQuery> cqFromFindCommand(const std::string& findCmd) {
        BSONObj cmdObj = fromjson(findCmd);

        // If there is no '$db', append it.
        auto cmd = OpMsgRequestBuilder::create(
                       auth::ValidatedTenancyScope::get(_opCtx.get()),
                       DatabaseName::createDatabaseName_forTest(boost::none, "test"),
                       cmdObj)
                       .body;
        auto findCommand =
            query_request_helper::makeFromFindCommandForTests(cmd, NamespaceString());

        return std::make_unique<CanonicalQuery>(CanonicalQueryParams{
            .expCtx = expCtx(),
            .parsedFind = ParsedFindCommandParams{
                .findCommand = std::move(findCommand),
                .allowedFeatures = MatchExpressionParser::kAllowAllSpecialFeatures}});
    }

    QueryPlannerParams makePlannerParams(const CollectionAcquisition& collection,
                                         const CanonicalQuery& canonicalQuery) {
        const MultipleCollectionAccessor collections{collection};
        return QueryPlannerParams{
            QueryPlannerParams::ArgsForSingleCollectionQuery{
                .opCtx = opCtx(),
                .canonicalQuery = canonicalQuery,
                .collections = collections,
                .plannerOptions = QueryPlannerParams::DEFAULT,
                .traversalPreference = boost::none,
            },
        };
    }

    void assertSubplanFromCache(QueryStageSubplanTest* test,
                                const dbtests::WriteContextForTests& ctx);

    const ServiceContext::UniqueOperationContext _opCtx = cc().makeOperationContext();
    ClockSource* _clock = &_opCtx->fastClockSource();
    boost::intrusive_ptr<ExpressionContext> _expCtx =
        ExpressionContextBuilder{}.opCtx(_opCtx.get()).ns(nss).build();

private:
    DBDirectClient _client;
};

/**
 * SERVER-15012: test that the subplan stage does not crash when the winning solution
 * for an $or clause uses a '2d' index. We don't produce cache data for '2d'. The subplanner
 * should gracefully fail after finding that no cache data is available, allowing us to fall
 * back to regular planning.
 */
TEST_F(QueryStageSubplanTest, QueryStageSubplanGeo2dOr) {
    dbtests::WriteContextForTests ctx(opCtx(), nss.ns_forTest());
    addIndex(BSON("a" << "2d"
                      << "b" << 1));
    addIndex(BSON("a" << "2d"));

    BSONObj query = fromjson(
        "{$or: [{a: {$geoWithin: {$centerSphere: [[0,0],10]}}},"
        "{a: {$geoWithin: {$centerSphere: [[1,1],10]}}}]}");

    auto findCommand = std::make_unique<FindCommandRequest>(nss);
    findCommand->setFilter(query);
    auto cq = std::make_unique<CanonicalQuery>(CanonicalQueryParams{
        .expCtx = ExpressionContextBuilder{}.fromRequest(opCtx(), *findCommand).build(),
        .parsedFind = ParsedFindCommandParams{std::move(findCommand)}});

    auto collection = ctx.getCollection();

    // Get planner params.
    auto plannerParams = makePlannerParams(collection, *cq);

    WorkingSet ws;
    auto subplan = makeSubplanStage(collection, cq.get(), ws);

    // Plan selection should succeed due to falling back on regular planning.
    NoopYieldPolicy yieldPolicy(_expCtx->getOperationContext(), _clock);
    ASSERT_OK(subplan->pickBestPlan(plannerParams, &yieldPolicy));
}

/**
 * Helper function to verify that branches of an $or can be subplanned from the cache. Assumes
 * that the indexes to be tested have already been created for the given WriteContextForTest.
 */
void QueryStageSubplanTest::assertSubplanFromCache(QueryStageSubplanTest* test,
                                                   const dbtests::WriteContextForTests& ctx) {
    // This query should result in a plan cache entry for the first $or branch, because
    // there are two competing indices. The second branch has only one relevant index, so
    // its winning plan should not be cached.
    BSONObj query = fromjson("{$or: [{a: 1, b: 3}, {c: 1}]}");

    for (int i = 0; i < 10; i++) {
        test->insert(BSON("a" << 1 << "b" << i << "c" << i));
    }

    auto collection = ctx.getCollection();

    auto findCommand = std::make_unique<FindCommandRequest>(nss);
    findCommand->setFilter(query);
    auto cq = std::make_unique<CanonicalQuery>(CanonicalQueryParams{
        .expCtx = ExpressionContextBuilder{}.fromRequest(test->opCtx(), *findCommand).build(),
        .parsedFind = ParsedFindCommandParams{std::move(findCommand)}});

    // Get planner params.
    auto plannerParams = makePlannerParams(collection, *cq);

    // For the remainder of this test, ensure that cache entries are available immediately, and
    // don't need go through an 'inactive' state before being usable.
    internalQueryCacheDisableInactiveEntries.store(true);

    WorkingSet ws;
    auto subplan = makeSubplanStage(collection, cq.get(), ws);

    NoopYieldPolicy yieldPolicy(test->opCtx(), test->serviceContext()->getFastClockSource());
    ASSERT_OK(subplan->pickBestPlan(plannerParams, &yieldPolicy));

    // Nothing is in the cache yet, so neither branch should have been planned from
    // the plan cache.
    ASSERT_FALSE(subplan->branchPlannedFromCache(0));
    ASSERT_FALSE(subplan->branchPlannedFromCache(1));

    // If we repeat the same query, the plan for the first branch should have come from
    // the cache.
    ws.clear();
    subplan = makeSubplanStage(collection, cq.get(), ws);

    ASSERT_OK(subplan->pickBestPlan(plannerParams, &yieldPolicy));

    ASSERT_TRUE(subplan->branchPlannedFromCache(0));
    ASSERT_FALSE(subplan->branchPlannedFromCache(1));
}

/**
 * Test the SubplanStage's ability to plan an individual branch using the plan cache.
 */
TEST_F(QueryStageSubplanTest, QueryStageSubplanPlanFromCache) {
    dbtests::WriteContextForTests ctx(opCtx(), nss.ns_forTest());

    addIndex(BSON("a" << 1));
    addIndex(BSON("a" << 1 << "b" << 1));
    addIndex(BSON("c" << 1));

    assertSubplanFromCache(this, ctx);
}

/**
 * Test that the SubplanStage can plan an individual branch from the cache using a $** index.
 */
TEST_F(QueryStageSubplanTest, QueryStageSubplanPlanFromCacheWithWildcardIndex) {
    dbtests::WriteContextForTests ctx(opCtx(), nss.ns_forTest());

    addIndex(BSON("$**" << 1));
    addIndex(BSON("a.$**" << 1));

    assertSubplanFromCache(this, ctx);
}

/**
 * Ensure that the subplan stage doesn't create a plan cache entry if there are no query results
 * (when it is configured with the 'SometimesCache' policy for its per-branch callback).
 */
TEST_F(QueryStageSubplanTest, QueryStageSubplanDoesNotCacheZeroResults) {
    dbtests::WriteContextForTests ctx(opCtx(), nss.ns_forTest());

    addIndex(BSON("a" << 1 << "b" << 1));
    addIndex(BSON("a" << 1));
    addIndex(BSON("c" << 1));
    // Exclude field 'c' from the wildcard index to make sure that the field has only one
    // relevant index.
    addIndexWithWildcardProjection(BSON("$**" << 1), BSON("c" << 0));

    for (int i = 0; i < 10; i++) {
        insert(BSON("a" << 1 << "b" << i << "c" << i));
    }

    // Running this query should not create any cache entries. For the first branch, it's
    // because there are no matching results. For the second branch it's because there is only
    // one relevant index.
    BSONObj query = fromjson("{$or: [{a: 1, b: 15}, {c: 1}]}");

    auto collection = ctx.getCollection();

    auto findCommand = std::make_unique<FindCommandRequest>(nss);
    findCommand->setFilter(query);
    auto cq = std::make_unique<CanonicalQuery>(CanonicalQueryParams{
        .expCtx = ExpressionContextBuilder{}.fromRequest(opCtx(), *findCommand).build(),
        .parsedFind = ParsedFindCommandParams{std::move(findCommand)}});

    // Get planner params.
    auto plannerParams = makePlannerParams(ctx.getCollection(), *cq);

    WorkingSet ws;

    auto subplan = makeSubplanStage(collection, cq.get(), ws);

    NoopYieldPolicy yieldPolicy(_expCtx->getOperationContext(), _clock);
    ASSERT_OK(subplan->pickBestPlan(plannerParams, &yieldPolicy));

    // Nothing is in the cache yet, so neither branch should have been planned from
    // the plan cache.
    ASSERT_FALSE(subplan->branchPlannedFromCache(0));
    ASSERT_FALSE(subplan->branchPlannedFromCache(1));

    // If we run the query again, it should again be the case that neither branch gets planned
    // from the cache (because the first call to pickBestPlan() refrained from creating any
    // cache entries).
    ws.clear();
    subplan = makeSubplanStage(collection, cq.get(), ws);

    ASSERT_OK(subplan->pickBestPlan(plannerParams, &yieldPolicy));

    ASSERT_FALSE(subplan->branchPlannedFromCache(0));
    ASSERT_FALSE(subplan->branchPlannedFromCache(1));
}

/**
 * Ensure that the subplan stage doesn't create a plan cache entry if the candidate plans tie.
 */
TEST_F(QueryStageSubplanTest, QueryStageSubplanDontCacheTies) {
    dbtests::WriteContextForTests ctx(opCtx(), nss.ns_forTest());

    addIndex(BSON("a" << 1 << "b" << 1));
    addIndex(BSON("a" << 1 << "c" << 1));
    addIndex(BSON("d" << 1));
    // Exclude field 'd' from the wildcard index to make sure that the field has only one
    // relevant index.
    addIndexWithWildcardProjection(BSON("$**" << 1), BSON("d" << 0));

    for (int i = 0; i < 10; i++) {
        insert(BSON("a" << 1 << "e" << 1 << "d" << 1));
    }

    // Running this query should not create any cache entries. For the first branch, it's
    // because plans using the {a: 1, b: 1} and {a: 1, c: 1} indices should tie during plan
    // ranking. For the second branch it's because there is only one relevant index.
    BSONObj query = fromjson("{$or: [{a: 1, e: 1}, {d: 1}]}");

    auto collection = ctx.getCollection();

    auto findCommand = std::make_unique<FindCommandRequest>(nss);
    findCommand->setFilter(query);
    auto cq = std::make_unique<CanonicalQuery>(CanonicalQueryParams{
        .expCtx = ExpressionContextBuilder{}.fromRequest(opCtx(), *findCommand).build(),
        .parsedFind = ParsedFindCommandParams{std::move(findCommand)}});

    // Get planner params.
    auto plannerParams = makePlannerParams(collection, *cq);

    WorkingSet ws;
    auto subplan = makeSubplanStage(collection, cq.get(), ws);

    NoopYieldPolicy yieldPolicy(_expCtx->getOperationContext(), _clock);
    ASSERT_OK(subplan->pickBestPlan(plannerParams, &yieldPolicy));

    // Nothing is in the cache yet, so neither branch should have been planned from
    // the plan cache.
    ASSERT_FALSE(subplan->branchPlannedFromCache(0));
    ASSERT_FALSE(subplan->branchPlannedFromCache(1));

    // If we run the query again, it should again be the case that neither branch gets planned
    // from the cache (because the first call to pickBestPlan() refrained from creating any
    // cache entries).
    ws.clear();
    subplan = makeSubplanStage(collection, cq.get(), ws);

    ASSERT_OK(subplan->pickBestPlan(plannerParams, &yieldPolicy));

    ASSERT_FALSE(subplan->branchPlannedFromCache(0));
    ASSERT_FALSE(subplan->branchPlannedFromCache(1));
}

/**
 * Unit test the subplan stage's canUseSubplanning() method.
 */
TEST_F(QueryStageSubplanTest, QueryStageSubplanCanUseSubplanning) {
    // We won't try and subplan something that doesn't have an $or.
    {
        std::string findCmd = "{find: 'testns', filter: {$and:[{a:1}, {b:1}]}}";
        std::unique_ptr<CanonicalQuery> cq = cqFromFindCommand(findCmd);
        ASSERT_FALSE(SubPlanningUtils::canUseSubplanning(*cq));
    }

    // Don't try and subplan if there is no filter.
    {
        std::string findCmd = "{find: 'testns'}";
        std::unique_ptr<CanonicalQuery> cq = cqFromFindCommand(findCmd);
        ASSERT_FALSE(SubPlanningUtils::canUseSubplanning(*cq));
    }

    // We won't try and subplan two contained ORs.
    {
        std::string findCmd =
            "{find: 'testns',"
            "filter: {$or:[{a:1}, {b:1}], $or:[{c:1}, {d:1}], e:1}}";
        std::unique_ptr<CanonicalQuery> cq = cqFromFindCommand(findCmd);
        ASSERT_FALSE(SubPlanningUtils::canUseSubplanning(*cq));
    }

    // Can't use subplanning if there is a hint.
    {
        std::string findCmd =
            "{find: 'testns',"
            "filter: {$or: [{a:1, b:1}, {c:1, d:1}]},"
            "hint: {a:1, b:1}}";
        std::unique_ptr<CanonicalQuery> cq = cqFromFindCommand(findCmd);
        ASSERT_FALSE(SubPlanningUtils::canUseSubplanning(*cq));
    }

    // Can't use subplanning with min.
    {
        std::string findCmd =
            "{find: 'testns',"
            "filter: {$or: [{a:1, b:1}, {c:1, d:1}]},"
            "min: {a:1, b:1}}";
        std::unique_ptr<CanonicalQuery> cq = cqFromFindCommand(findCmd);
        ASSERT_FALSE(SubPlanningUtils::canUseSubplanning(*cq));
    }

    // Can't use subplanning with max.
    {
        std::string findCmd =
            "{find: 'testns',"
            "filter: {$or: [{a:1, b:1}, {c:1, d:1}]},"
            "max: {a:2, b:2}}";
        std::unique_ptr<CanonicalQuery> cq = cqFromFindCommand(findCmd);
        ASSERT_FALSE(SubPlanningUtils::canUseSubplanning(*cq));
    }

    // Can't use subplanning with tailable.
    {
        std::string findCmd =
            "{find: 'testns',"
            "filter: {$or: [{a:1, b:1}, {c:1, d:1}]},"
            "tailable: true}";
        std::unique_ptr<CanonicalQuery> cq = cqFromFindCommand(findCmd);
        ASSERT_FALSE(SubPlanningUtils::canUseSubplanning(*cq));
    }

    // Can use subplanning for rooted $or.
    {
        std::string findCmd =
            "{find: 'testns',"
            "filter: {$or: [{a:1, b:1}, {c:1, d:1}]}}";
        std::unique_ptr<CanonicalQuery> cq = cqFromFindCommand(findCmd);
        ASSERT_TRUE(SubPlanningUtils::canUseSubplanning(*cq));

        std::string findCmd2 =
            "{find: 'testns',"
            "filter: {$or: [{a:1}, {c:1}]}}";
        std::unique_ptr<CanonicalQuery> cq2 = cqFromFindCommand(findCmd2);
        ASSERT_TRUE(SubPlanningUtils::canUseSubplanning(*cq2));
    }

    // Can't use subplanning for a single contained $or.
    {
        std::string findCmd =
            "{find: 'testns',"
            "filter: {e: 1, $or: [{a:1, b:1}, {c:1, d:1}]}}";
        std::unique_ptr<CanonicalQuery> cq = cqFromFindCommand(findCmd);
        ASSERT_FALSE(SubPlanningUtils::canUseSubplanning(*cq));
    }

    // Can't use subplanning if the contained $or query has a geo predicate.
    {
        std::string findCmd =
            "{find: 'testns',"
            "filter: {loc: {$geoWithin: {$centerSphere: [[0,0], 1]}},"
            "e: 1, $or: [{a:1, b:1}, {c:1, d:1}]}}";
        std::unique_ptr<CanonicalQuery> cq = cqFromFindCommand(findCmd);
        ASSERT_FALSE(SubPlanningUtils::canUseSubplanning(*cq));
    }

    // Can't use subplanning if the contained $or query also has a $text predicate.
    {
        std::string findCmd =
            "{find: 'testns',"
            "filter: {$text: {$search: 'foo'},"
            "e: 1, $or: [{a:1, b:1}, {c:1, d:1}]}}";
        std::unique_ptr<CanonicalQuery> cq = cqFromFindCommand(findCmd);
        ASSERT_FALSE(SubPlanningUtils::canUseSubplanning(*cq));
    }

    // Can't use subplanning if the contained $or query also has a $near predicate.
    {
        std::string findCmd =
            "{find: 'testns',"
            "filter: {loc: {$near: [0, 0]},"
            "e: 1, $or: [{a:1, b:1}, {c:1, d:1}]}}";
        std::unique_ptr<CanonicalQuery> cq = cqFromFindCommand(findCmd);
        ASSERT_FALSE(SubPlanningUtils::canUseSubplanning(*cq));
    }
}

/**
 * Test the subplan stage's ability to answer a rooted $or query with a $ne and a sort.
 *
 * Regression test for SERVER-19388.
 */
TEST_F(QueryStageSubplanTest, QueryStageSubplanPlanRootedOrNE) {
    dbtests::WriteContextForTests ctx(opCtx(), nss.ns_forTest());
    addIndex(BSON("a" << 1 << "b" << 1));
    addIndex(BSON("a" << 1 << "c" << 1));

    // Every doc matches.
    insert(BSON("_id" << 1 << "a" << 1));
    insert(BSON("_id" << 2 << "a" << 2));
    insert(BSON("_id" << 3 << "a" << 3));
    insert(BSON("_id" << 4));

    auto findCommand = std::make_unique<FindCommandRequest>(nss);
    findCommand->setFilter(fromjson("{$or: [{a: 1}, {a: {$ne:5}}]}"));
    findCommand->setSort(BSON("d" << 1));
    auto cq = std::make_unique<CanonicalQuery>(CanonicalQueryParams{
        .expCtx = ExpressionContextBuilder{}.fromRequest(opCtx(), *findCommand).build(),
        .parsedFind = ParsedFindCommandParams{std::move(findCommand)}});

    auto collection = ctx.getCollection();
    auto plannerParams = makePlannerParams(collection, *cq);

    WorkingSet ws;
    auto subplan = makeSubplanStage(collection, cq.get(), ws);

    NoopYieldPolicy yieldPolicy(_expCtx->getOperationContext(), _clock);
    ASSERT_OK(subplan->pickBestPlan(plannerParams, &yieldPolicy));

    size_t numResults = 0;
    PlanStage::StageState stageState = PlanStage::NEED_TIME;
    while (stageState != PlanStage::IS_EOF) {
        WorkingSetID id = WorkingSet::INVALID_ID;
        stageState = subplan->work(&id);
        if (stageState == PlanStage::ADVANCED) {
            ++numResults;
        }
    }

    ASSERT_EQ(numResults, 4U);
}

TEST_F(QueryStageSubplanTest, SortCandidatesReceiveYieldPolicy) {
    dbtests::WriteContextForTests ctx(opCtx(), nss.ns_forTest());
    addIndex(BSON("a" << 1));
    addIndex(BSON("a" << 1 << "b" << 1));
    addIndex(BSON("c" << 1));
    addIndex(BSON("c" << 1 << "b" << 1));

    // Reverse the sort input so every candidate reaches the sorter's 4096-comparison checkpoint.
    constexpr int kDocuments = 8192;
    for (int i = 0; i < kDocuments; ++i) {
        insert(BSON("a" << 1 << "c" << 1 << "d" << kDocuments - i));
    }

    auto findCommand = std::make_unique<FindCommandRequest>(nss);
    findCommand->setFilter(fromjson("{$or: [{a: 1}, {c: 1}]}"));
    findCommand->setSort(BSON("d" << 1));
    auto cq = std::make_unique<CanonicalQuery>(CanonicalQueryParams{
        .expCtx = ExpressionContextBuilder{}.fromRequest(opCtx(), *findCommand).build(),
        .parsedFind = ParsedFindCommandParams{std::move(findCommand)}});

    auto collection = ctx.getCollection();
    auto plannerParams = makePlannerParams(collection, *cq);
    WorkingSet ws;

    // A branch's MultiPlanStage is destroyed after planning, so observe each candidate in the
    // plan-selection callback. These counts include only yields initiated by SORT, not saves
    // initiated by MultiPlanStage itself.
    std::vector<std::vector<uint64_t>> branchSortYields;
    SubplanStage::PlanSelectionCallbacks callbacks{
        .onPickPlanForBranch =
            [&](const CanonicalQuery&,
                MultiPlanStage& multiPlanStage,
                std::unique_ptr<plan_ranker::PlanRankingDecision>,
                std::vector<plan_ranker::CandidatePlan>&) {
                branchSortYields.push_back(getCandidateSortYieldCounts(multiPlanStage));
            },
        .onPickPlanWholeQuery = plan_cache_util::NoopPlanCacheWriter{},
    };
    auto subplan = std::make_unique<SubplanStage>(
        _expCtx.get(), collection, &ws, cq.get(), std::move(callbacks));

    unittest::ServerParameterGuard yieldIterations("internalQueryExecYieldIterations", 1);
    AutoYieldPolicy yieldPolicy(_expCtx->getOperationContext(), _clock);
    ASSERT_TRUE(yieldPolicy.canAutoYield());
    subplan->attachNewYieldPolicy(&yieldPolicy);
    ASSERT_OK(subplan->pickBestPlan(plannerParams, &yieldPolicy));

    ASSERT_FALSE(subplan->usesMultiplanning());
    ASSERT_EQ(subplan->planSelectionStrategy(), PlanSelectionStrategy::kMultiPlanner);
    ASSERT_EQ(branchSortYields.size(), 2U);
    for (const auto& candidateYields : branchSortYields) {
        assertEachSortCandidateYielded(candidateYields, 2);
    }
}

TEST_F(QueryStageSubplanTest, WholeQuerySortCandidatesReceiveYieldPolicy) {
    dbtests::WriteContextForTests ctx(opCtx(), nss.ns_forTest());
    addIndex(BSON("a" << "2d"
                      << "b" << 1));
    addIndex(BSON("a" << "2d"));

    // Reverse the sort input so every candidate reaches the sorter's 4096-comparison checkpoint.
    constexpr int kDocuments = 8192;
    for (int i = 0; i < kDocuments; ++i) {
        insert(BSON("a" << BSON_ARRAY(0 << 0) << "d" << kDocuments - i));
    }

    QueryKnobGuardForTest maxWorks(opCtx(), "internalQueryPlanEvaluationWorks", 100000);
    QueryKnobGuardForTest maxResults(
        opCtx(), "internalQueryPlanEvaluationMaxResults", kDocuments + 1);
    auto findCommand = std::make_unique<FindCommandRequest>(nss);
    // The 2d solutions cannot be cached for per-branch planning, forcing whole-query fallback.
    findCommand->setFilter(
        fromjson("{$or: [{a: {$geoWithin: {$centerSphere: [[0,0],10]}}},"
                 "{a: {$geoWithin: {$centerSphere: [[1,1],10]}}}]}"));
    findCommand->setSort(BSON("d" << 1));
    auto cq = std::make_unique<CanonicalQuery>(CanonicalQueryParams{
        .expCtx = ExpressionContextBuilder{}.fromRequest(opCtx(), *findCommand).build(),
        .parsedFind = ParsedFindCommandParams{std::move(findCommand)}});

    auto collection = ctx.getCollection();
    auto plannerParams = makePlannerParams(collection, *cq);
    WorkingSet ws;

    std::vector<uint64_t> candidateSortYields;
    SubplanStage::PlanSelectionCallbacks callbacks{
        .onPickPlanForBranch = plan_cache_util::NoopPlanCacheWriter{},
        .onPickPlanWholeQuery =
            [&](const CanonicalQuery&,
                MultiPlanStage& multiPlanStage,
                std::unique_ptr<plan_ranker::PlanRankingDecision>,
                std::vector<plan_ranker::CandidatePlan>&) {
                candidateSortYields = getCandidateSortYieldCounts(multiPlanStage);
            },
    };
    auto subplan = std::make_unique<SubplanStage>(
        _expCtx.get(), collection, &ws, cq.get(), std::move(callbacks));

    unittest::ServerParameterGuard yieldIterations("internalQueryExecYieldIterations", 1);
    AutoYieldPolicy yieldPolicy(_expCtx->getOperationContext(), _clock);
    ASSERT_TRUE(yieldPolicy.canAutoYield());
    subplan->attachNewYieldPolicy(&yieldPolicy);
    ASSERT_OK(subplan->pickBestPlan(plannerParams, &yieldPolicy));

    ASSERT_TRUE(subplan->usesMultiplanning());
    ASSERT_EQ(subplan->planSelectionStrategy(), PlanSelectionStrategy::kMultiPlanner);
    assertEachSortCandidateYielded(candidateSortYields, 4);
}

TEST_F(QueryStageSubplanTest, ShouldReportErrorIfExceedsTimeLimitDuringPlanning) {
    dbtests::WriteContextForTests ctx(opCtx(), nss.ns_forTest());
    // Build a query with a rooted $or.
    auto findCommand = std::make_unique<FindCommandRequest>(nss);
    findCommand->setFilter(BSON("$or" << BSON_ARRAY(BSON("p1" << 1) << BSON("p2" << 2))));
    auto canonicalQuery = std::make_unique<CanonicalQuery>(CanonicalQueryParams{
        .expCtx = ExpressionContextBuilder{}.fromRequest(opCtx(), *findCommand).build(),
        .parsedFind = ParsedFindCommandParams{std::move(findCommand)}});

    // Add 4 indices: 2 for each predicate to choose from.
    addIndex(BSON("p1" << 1 << "opt1" << 1));
    addIndex(BSON("p1" << -1 << "opt2" << 1));
    addIndex(BSON("p2" << 1 << "opt1" << 1));
    addIndex(BSON("p2" << -1 << "opt2" << 1));
    auto coll = ctx.getCollection();
    auto plannerParams = makePlannerParams(coll, *canonicalQuery);

    // Add some data so planning has to do some thinking.
    for (int i = 0; i < 100; ++i) {
        insert(BSON("_id" << i << "p1" << 1 << "p2" << 1));
        insert(BSON("_id" << 2 * i << "p1" << 1 << "p2" << 2));
        insert(BSON("_id" << 3 * i << "p1" << 2 << "p2" << 1));
        insert(BSON("_id" << 4 * i << "p1" << 2 << "p2" << 2));
    }

    // Create the SubplanStage.
    WorkingSet workingSet;
    auto subplanStage = makeSubplanStage(coll, canonicalQuery.get(), workingSet);

    AlwaysTimeOutYieldPolicy alwaysTimeOutPolicy(_expCtx->getOperationContext(),
                                                 serviceContext()->getFastClockSource());
    ASSERT_EQ(ErrorCodes::ExceededTimeLimit,
              subplanStage->pickBestPlan(plannerParams, &alwaysTimeOutPolicy));
}

TEST_F(QueryStageSubplanTest, ShouldReportErrorIfKilledDuringPlanning) {
    dbtests::WriteContextForTests ctx(opCtx(), nss.ns_forTest());
    // Build a query with a rooted $or.
    auto findCommand = std::make_unique<FindCommandRequest>(nss);
    findCommand->setFilter(BSON("$or" << BSON_ARRAY(BSON("p1" << 1) << BSON("p2" << 2))));
    auto canonicalQuery = std::make_unique<CanonicalQuery>(CanonicalQueryParams{
        .expCtx = ExpressionContextBuilder{}.fromRequest(opCtx(), *findCommand).build(),
        .parsedFind = ParsedFindCommandParams{std::move(findCommand)}});

    // Add 4 indices: 2 for each predicate to choose from.
    addIndex(BSON("p1" << 1 << "opt1" << 1));
    addIndex(BSON("p1" << -1 << "opt2" << 1));
    addIndex(BSON("p2" << 1 << "opt1" << 1));
    addIndex(BSON("p2" << -1 << "opt2" << 1));
    auto coll = ctx.getCollection();
    auto plannerParams = makePlannerParams(coll, *canonicalQuery);

    // Create the SubplanStage.
    WorkingSet workingSet;
    auto subplanStage = makeSubplanStage(coll, canonicalQuery.get(), workingSet);

    AlwaysPlanKilledYieldPolicy alwaysPlanKilledYieldPolicy(_expCtx->getOperationContext(),
                                                            serviceContext()->getFastClockSource());
    ASSERT_EQ(ErrorCodes::QueryPlanKilled,
              subplanStage->pickBestPlan(plannerParams, &alwaysPlanKilledYieldPolicy));
}

TEST_F(QueryStageSubplanTest, ShouldThrowOnRestoreIfIndexDroppedBeforePlanSelection) {
    {
        dbtests::WriteContextForTests ctx{opCtx(), nss.ns_forTest()};
        addIndex(BSON("p1" << 1 << "opt1" << 1));
        addIndex(BSON("p1" << 1 << "opt2" << 1));
        addIndex(BSON("p2" << 1 << "opt1" << 1));
        addIndex(BSON("p2" << 1 << "opt2" << 1));
        addIndex(BSON("irrelevant" << 1));
    }

    auto collection =
        acquireCollection(opCtx(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              opCtx(), nss, AcquisitionPrerequisites::OperationType::kRead),
                          MODE_IS);
    ASSERT(collection.exists());

    // Build a query with a rooted $or.
    auto findCommand = std::make_unique<FindCommandRequest>(nss);
    findCommand->setFilter(BSON("$or" << BSON_ARRAY(BSON("p1" << 1) << BSON("p2" << 2))));
    auto canonicalQuery = std::make_unique<CanonicalQuery>(CanonicalQueryParams{
        .expCtx = ExpressionContextBuilder{}.fromRequest(opCtx(), *findCommand).build(),
        .parsedFind = ParsedFindCommandParams{std::move(findCommand)}});

    // Create the SubplanStage.
    WorkingSet workingSet;
    auto subplanStage = makeSubplanStage(collection, canonicalQuery.get(), workingSet);

    // Mimic a yield by saving the state of the subplan stage. Then, drop an index not being
    // used while yielded.
    subplanStage->saveState();
    auto yieldedTransactionResources = yieldTransactionResourcesFromOperationContext(opCtx());
    shard_role_details::getRecoveryUnit(opCtx())->abandonSnapshot();

    // Drop an index.
    // Do it from a different opCtx to avoid polluting the yielded transaction resources for the
    // query.
    {
        auto newClient =
            opCtx()->getServiceContext()->getService()->makeClient("AlternativeClient");
        AlternativeClientRegion acr(newClient);
        auto opCtx2 = cc().makeOperationContext();
        DBDirectClient client(opCtx2.get());
        dropIndex(client, BSON("irrelevant" << 1));
    }

    // Attempt to restore state. This should throw due the index drop. As a future improvement,
    // we may wish to make the subplan stage tolerate drops of indices it is not using.
    restoreTransactionResourcesToOperationContext(opCtx(), std::move(yieldedTransactionResources));
    ASSERT_THROWS_CODE(subplanStage->restoreState(RestoreContext(nullptr)),
                       DBException,
                       ErrorCodes::QueryPlanKilled);
}

TEST_F(QueryStageSubplanTest, ShouldNotThrowOnRestoreIfIndexDroppedAfterPlanSelection) {
    {
        dbtests::WriteContextForTests ctx{opCtx(), nss.ns_forTest()};
        addIndex(BSON("p1" << 1 << "opt1" << 1));
        addIndex(BSON("p1" << 1 << "opt2" << 1));
        addIndex(BSON("p2" << 1 << "opt1" << 1));
        addIndex(BSON("p2" << 1 << "opt2" << 1));
        addIndex(BSON("irrelevant" << 1));
    }

    auto collection =
        acquireCollection(opCtx(),
                          CollectionAcquisitionRequest::fromOpCtx(
                              opCtx(), nss, AcquisitionPrerequisites::OperationType::kRead),
                          MODE_IS);
    ASSERT(collection.exists());

    // Build a query with a rooted $or.
    auto findCommand = std::make_unique<FindCommandRequest>(nss);
    findCommand->setFilter(BSON("$or" << BSON_ARRAY(BSON("p1" << 1) << BSON("p2" << 2))));
    auto canonicalQuery = std::make_unique<CanonicalQuery>(CanonicalQueryParams{
        .expCtx = ExpressionContextBuilder{}.fromRequest(opCtx(), *findCommand).build(),
        .parsedFind = ParsedFindCommandParams{std::move(findCommand)}});

    // Add 4 indices: 2 for each predicate to choose from, and one index which is not relevant
    // to the query.
    auto plannerParams = makePlannerParams(collection, *canonicalQuery);

    // Create the SubplanStage.
    WorkingSet workingSet;
    auto subplanStage = makeSubplanStage(collection, canonicalQuery.get(), workingSet);

    NoopYieldPolicy yieldPolicy(_expCtx->getOperationContext(),
                                serviceContext()->getFastClockSource());
    ASSERT_OK(subplanStage->pickBestPlan(plannerParams, &yieldPolicy));

    // Mimic a yield by saving the state of the subplan stage and dropping our lock. Then drop
    // an index not being used while yielded.
    subplanStage->saveState();
    auto yieldedTransactionResources = yieldTransactionResourcesFromOperationContext(opCtx());
    shard_role_details::getRecoveryUnit(opCtx())->abandonSnapshot();

    // Drop an index.
    // Do it from a different opCtx to avoid polluting the yielded transaction resources for the
    // query.
    {
        auto newClient =
            opCtx()->getServiceContext()->getService()->makeClient("AlternativeClient");
        AlternativeClientRegion acr(newClient);
        auto opCtx2 = cc().makeOperationContext();
        DBDirectClient client(opCtx2.get());
        dropIndex(client, BSON("irrelevant" << 1));
    }

    // Restoring state should succeed, since the plan selected by pickBestPlan() does not use
    // the index {irrelevant: 1}.
    restoreTransactionResourcesToOperationContext(opCtx(), std::move(yieldedTransactionResources));
    subplanStage->restoreState(RestoreContext(nullptr));
}

}  // namespace
}  // namespace mongo
