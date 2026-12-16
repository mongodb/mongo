// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/json.h"
#include "mongo/db/client.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/curop.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/exec/classic/cached_plan.h"
#include "mongo/db/exec/classic/mock_stage.h"
#include "mongo/db/exec/classic/plan_stage.h"
#include "mongo/db/exec/classic/working_set.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/exec/matcher/matcher.h"
#include "mongo/db/index_builds/index_build_test_helpers.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/pipeline/expression_context_builder.h"
#include "mongo/db/query/canonical_query.h"
#include "mongo/db/query/collection_query_info.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/query/mock_yield_policies.h"
#include "mongo/db/query/plan_cache/classic_plan_cache.h"
#include "mongo/db/query/plan_cache/plan_cache.h"
#include "mongo/db/query/plan_cache/plan_cache_key_factory.h"
#include "mongo/db/query/query_execution_knobs_gen.h"
#include "mongo/db/query/query_integration_knobs_gen.h"
#include "mongo/db/query/query_knobs/query_knob_configuration_test_util.h"
#include "mongo/db/query/query_optimization_knobs_gen.h"
#include "mongo/db/query/query_planner_params.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/shard_catalog/database_holder.h"
#include "mongo/db/storage/snapshot.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/dbtests/dbtests.h"  // IWYU pragma: keep
#include "mongo/platform/atomic.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/scopeguard.h"

#include <cmath>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo {

using unittest::assertGet;

namespace QueryStageCachedPlan {

static const NamespaceString nss =
    NamespaceString::createNamespaceString_forTest("unittests.QueryStageCachedPlan");

namespace {
std::unique_ptr<CanonicalQuery> canonicalQueryFromFilterObj(OperationContext* opCtx,
                                                            const NamespaceString& nss,
                                                            BSONObj filter) {
    auto findCommand = std::make_unique<FindCommandRequest>(nss);
    findCommand->setFilter(filter);
    return std::make_unique<CanonicalQuery>(CanonicalQueryParams{
        .expCtx = ExpressionContextBuilder{}.fromRequest(opCtx, *findCommand).build(),
        .parsedFind = ParsedFindCommandParams{std::move(findCommand)}});
}

using namespace std::literals::string_view_literals;

// Reads the process-wide metrics.query.multiPlanner.stoppingCondition.cachedPlanHitStashSizeLimit
// counter out of the serverStatus metric tree. Returns boost::none when the metric is absent.
boost::optional<long long> readCachedPlanHitStashSizeLimit() {
    const MetricTree::ChildMap* children = &globalMetricTreeSet()[ClusterRole::None].children();
    const MetricTree::TreeNode* leaf = nullptr;
    for (std::string_view component : {"metrics"sv,
                                       "query"sv,
                                       "multiPlanner"sv,
                                       "stoppingCondition"sv,
                                       "cachedPlanHitStashSizeLimit"sv}) {
        auto it = children->find(component);
        if (it == children->end()) {
            return boost::none;
        }
        if (component == "cachedPlanHitStashSizeLimit"sv) {
            leaf = &it->second;
            break;
        }
        if (!it->second.isSubtree()) {
            return boost::none;
        }
        children = &it->second.getSubtree()->children();
    }
    if (!leaf || leaf->isSubtree()) {
        return boost::none;
    }
    BSONObjBuilder bob;
    leaf->getMetric()->appendTo(bob, "cachedPlanHitStashSizeLimit");
    BSONObj obj = bob.obj();
    BSONElement el = obj.getField("cachedPlanHitStashSizeLimit");
    if (el.eoo()) {
        return boost::none;
    }
    return el.Long();
}
}  // namespace

class QueryStageCachedPlan : public unittest::Test {
public:
    QueryStageCachedPlan() : _client(&_opCtx) {}

    void setUp() override {
        // If collection exists already, we need to drop it.
        dropCollection();

        // Add indices.
        addIndex(BSON("a" << 1));
        addIndex(BSON("b" << 1));

        dbtests::WriteContextForTests ctx(&_opCtx, nss.ns_forTest());
        auto collection = ctx.getCollection();
        ASSERT(collection.exists());

        // Add data.
        for (int i = 0; i < 10; i++) {
            insertDocument(collection, BSON("_id" << i << "a" << i << "b" << 1));
        }
    }

    void addIndex(const BSONObj& obj) {
        ASSERT_OK(createIndex(&_opCtx, nss.ns_forTest(), obj));
    }

    void dropIndex(DBDirectClient& client, BSONObj keyPattern) {
        client.dropIndex(nss, std::move(keyPattern));
    }

    void dropCollection() {
        Lock::DBLock dbLock(&_opCtx, nss.dbName(), MODE_X);
        auto databaseHolder = DatabaseHolder::get(&_opCtx);
        auto database = databaseHolder->getDb(&_opCtx, nss.dbName());
        if (!database) {
            return;
        }

        WriteUnitOfWork wuow(&_opCtx);
        database->dropCollection(&_opCtx, nss).transitional_ignore();
        wuow.commit();
    }

    void insertDocument(const CollectionAcquisition& collection, BSONObj obj) {
        WriteUnitOfWork wuow(&_opCtx);
        ASSERT_OK(Helpers::insert(&_opCtx, collection.getCollectionPtr(), obj));
        wuow.commit();
    }

    OperationContext* opCtx() {
        return &_opCtx;
    }

    static size_t getNumResultsForStage(const WorkingSet& ws,
                                        CachedPlanStage* cachedPlanStage,
                                        CanonicalQuery* cq) {
        size_t numResults = 0;
        PlanStage::StageState state = PlanStage::NEED_TIME;
        while (state != PlanStage::IS_EOF) {
            WorkingSetID id = WorkingSet::INVALID_ID;
            state = cachedPlanStage->work(&id);

            if (state == PlanStage::ADVANCED) {
                auto member = ws.get(id);
                ASSERT(exec::matcher::matchesBSON(cq->getPrimaryMatchExpression(),
                                                  member->doc.value().toBson()));
                numResults++;
            }
        }

        return numResults;
    }

    QueryPlannerParams makePlannerParams(const CollectionAcquisition& collection,
                                         const CanonicalQuery& canonicalQuery) {
        MultipleCollectionAccessor collections(collection);
        return QueryPlannerParams{
            QueryPlannerParams::ArgsForSingleCollectionQuery{
                .opCtx = opCtx(),
                .canonicalQuery = canonicalQuery,
                .collections = collections,
                .plannerOptions = QueryPlannerParams::DEFAULT,
            },
        };
    }

    void forceReplanning(const CollectionAcquisition& collection, CanonicalQuery* cq) {
        // Get planner params.
        auto plannerParams = makePlannerParams(collection, *cq);
        const size_t decisionWorks = 10;
        const size_t mockWorks =
            1U + static_cast<size_t>(internalQueryCacheEvictionRatio.load() * decisionWorks);
        auto mockChild = std::make_unique<MockStage>(_expCtx.get(), &_ws);
        for (size_t i = 0; i < mockWorks; i++) {
            mockChild->enqueueStateCode(PlanStage::NEED_TIME);
        }

        CachedPlanStage cachedPlanStage(
            _expCtx.get(), collection, &_ws, cq, decisionWorks, std::move(mockChild));

        // This should trigger a replanning error.
        NoopYieldPolicy yieldPolicy(&_opCtx, _opCtx.getServiceContext()->getFastClockSource());
        ASSERT_NOT_OK(cachedPlanStage.pickBestPlan(plannerParams, &yieldPolicy));
    }

protected:
    const ServiceContext::UniqueOperationContext _opCtxPtr = cc().makeOperationContext();
    OperationContext& _opCtx = *_opCtxPtr;
    WorkingSet _ws;
    DBDirectClient _client{&_opCtx};

    boost::intrusive_ptr<ExpressionContext> _expCtx =
        ExpressionContextBuilder{}.opCtx(&_opCtx).ns(nss).build();
};

/**
 * Test that on a memory limit exceeded failure, the cached plan stage replans the query but does
 * not create a new cache entry.
 */
TEST_F(QueryStageCachedPlan, QueryStageCachedPlanFailureMemoryLimitExceeded) {
    auto collection =
        acquireCollection(&_opCtx,
                          CollectionAcquisitionRequest::fromOpCtx(
                              &_opCtx, nss, AcquisitionPrerequisites::OperationType::kRead),
                          MODE_IS);
    ASSERT(collection.exists());

    // Query can be answered by either index on "a" or index on "b".
    auto findCommand = std::make_unique<FindCommandRequest>(nss);
    findCommand->setFilter(fromjson("{a: {$gte: 8}, b: 1}"));
    auto cq = std::make_unique<CanonicalQuery>(CanonicalQueryParams{
        .expCtx = ExpressionContextBuilder{}.fromRequest(opCtx(), *findCommand).build(),
        .parsedFind = ParsedFindCommandParams{std::move(findCommand)}});
    auto key = plan_cache_key_factory::make<PlanCacheKey>(*cq, collection);

    // We shouldn't have anything in the plan cache for this shape yet.
    PlanCache* cache = CollectionQueryInfo::get(collection.getCollectionPtr()).getPlanCache();
    ASSERT(cache);
    ASSERT_EQ(cache->get(key).state, PlanCache::CacheEntryState::kNotPresent);

    // Mock stage will return a failure during the cached plan trial period.
    auto plannerParams = makePlannerParams(collection, *cq);
    auto mockChild = std::make_unique<MockStage>(_expCtx.get(), &_ws);
    mockChild->enqueueError(
        Status{ErrorCodes::QueryExceededMemoryLimitNoDiskUseAllowed, "mock error"});

    // High enough so that we shouldn't trigger a replan based on works.
    const size_t decisionWorks = 50;
    CachedPlanStage cachedPlanStage(
        _expCtx.get(), collection, &_ws, cq.get(), decisionWorks, std::move(mockChild));

    // This should trigger a replanning error.
    NoopYieldPolicy yieldPolicy(&_opCtx, _opCtx.getServiceContext()->getFastClockSource());
    ASSERT_NOT_OK(cachedPlanStage.pickBestPlan(plannerParams, &yieldPolicy));

    // Plan cache should still be empty, as we don't write to it when we replan a failed
    // query.
    ASSERT_EQ(cache->get(key).state, PlanCache::CacheEntryState::kNotPresent);
}

/**
 * Test that hitting the cached plan stage trial period's threshold for work cycles causes the
 * query to be replanned.
 */
TEST_F(QueryStageCachedPlan, QueryStageCachedPlanHitMaxWorks) {
    auto collection =
        acquireCollection(&_opCtx,
                          CollectionAcquisitionRequest::fromOpCtx(
                              &_opCtx, nss, AcquisitionPrerequisites::OperationType::kRead),
                          MODE_IS);
    ASSERT(collection.exists());

    // Query can be answered by either index on "a" or index on "b".
    auto findCommand = std::make_unique<FindCommandRequest>(nss);
    findCommand->setFilter(fromjson("{a: {$gte: 8}, b: 1}"));
    auto cq = std::make_unique<CanonicalQuery>(CanonicalQueryParams{
        .expCtx = ExpressionContextBuilder{}.fromRequest(opCtx(), *findCommand).build(),
        .parsedFind = ParsedFindCommandParams{std::move(findCommand)}});
    auto key = plan_cache_key_factory::make<PlanCacheKey>(*cq, collection);

    // We shouldn't have anything in the plan cache for this shape yet.
    PlanCache* cache = CollectionQueryInfo::get(collection.getCollectionPtr()).getPlanCache();
    ASSERT(cache);
    ASSERT_EQ(cache->get(key).state, PlanCache::CacheEntryState::kNotPresent);

    // Set up queued data stage to take a long time before returning EOF. Should be long
    // enough to trigger a replan.
    auto plannerParams = makePlannerParams(collection, *cq);
    const size_t decisionWorks = 10;
    const size_t mockWorks =
        1U + static_cast<size_t>(internalQueryCacheEvictionRatio.load() * decisionWorks);
    auto mockChild = std::make_unique<MockStage>(_expCtx.get(), &_ws);
    for (size_t i = 0; i < mockWorks; i++) {
        mockChild->enqueueStateCode(PlanStage::NEED_TIME);
    }

    CachedPlanStage cachedPlanStage(
        _expCtx.get(), collection, &_ws, cq.get(), decisionWorks, std::move(mockChild));

    // This should trigger a replanning error.
    NoopYieldPolicy yieldPolicy(&_opCtx, _opCtx.getServiceContext()->getFastClockSource());
    ASSERT_NOT_OK(cachedPlanStage.pickBestPlan(plannerParams, &yieldPolicy));

    // Since the actual replanning happens later, there is still no cache entry.
    ASSERT_EQ(cache->get(key).state, PlanCache::CacheEntryState::kNotPresent);
}

TEST_F(QueryStageCachedPlan, DeactivatesEntriesOnReplan) {
    auto collection =
        acquireCollection(&_opCtx,
                          CollectionAcquisitionRequest::fromOpCtx(
                              &_opCtx, nss, AcquisitionPrerequisites::OperationType::kRead),
                          MODE_IS);
    ASSERT(collection.exists());

    // Never run - just used as a key for the cache's get() functions, since all of the other
    // CanonicalQueries created in this test will have this shape.
    const auto shapeCq =
        canonicalQueryFromFilterObj(opCtx(), nss, fromjson("{a: {$gte: 123}, b: {$gte: 123}}"));
    auto planCacheKey = plan_cache_key_factory::make<PlanCacheKey>(*shapeCq, collection);

    // Query can be answered by either index on "a" or index on "b".
    const auto noResultsCq =
        canonicalQueryFromFilterObj(opCtx(), nss, fromjson("{a: {$gte: 11}, b: {$gte: 11}}"));

    // We shouldn't have anything in the plan cache for this shape yet.
    PlanCache* cache = CollectionQueryInfo::get(collection.getCollectionPtr()).getPlanCache();
    ASSERT(cache);
    ASSERT_EQ(cache->get(planCacheKey).state, PlanCache::CacheEntryState::kNotPresent);

    // Run the CachedPlanStage with a long-running child plan. Replanning should be
    // triggered.
    forceReplanning(collection, noResultsCq.get());

    // Check for no cache entry.
    ASSERT_EQ(cache->get(planCacheKey).state, PlanCache::CacheEntryState::kNotPresent);
}

TEST_F(QueryStageCachedPlan, ThrowsOnYieldRecoveryWhenIndexIsDroppedBeforePlanSelection) {
    // Create an index which we will drop later on.
    BSONObj keyPattern = BSON("c" << 1);
    addIndex(keyPattern);

    auto collection =
        acquireCollection(&_opCtx,
                          CollectionAcquisitionRequest::fromOpCtx(
                              &_opCtx, nss, AcquisitionPrerequisites::OperationType::kRead),
                          MODE_IS);
    ASSERT(collection.exists());

    // Query can be answered by either index on "a" or index on "b".
    auto findCommand = std::make_unique<FindCommandRequest>(nss);
    auto cq = std::make_unique<CanonicalQuery>(CanonicalQueryParams{
        .expCtx = ExpressionContextBuilder{}.fromRequest(opCtx(), *findCommand).build(),
        .parsedFind = ParsedFindCommandParams{std::move(findCommand)}});

    // We shouldn't have anything in the plan cache for this shape yet.
    PlanCache* cache = CollectionQueryInfo::get(collection.getCollectionPtr()).getPlanCache();
    ASSERT(cache);

    const size_t decisionWorks = 10;
    auto plannerParams = makePlannerParams(collection, *cq);
    CachedPlanStage cachedPlanStage(_expCtx.get(),
                                    collection,
                                    &_ws,
                                    cq.get(),
                                    decisionWorks,
                                    std::make_unique<MockStage>(_expCtx.get(), &_ws));

    // Drop an index while the CachedPlanStage is in a saved state. Restoring should fail, since we
    // may still need the dropped index for plan selection.
    cachedPlanStage.saveState();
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
        dropIndex(client, keyPattern);
    }

    restoreTransactionResourcesToOperationContext(opCtx(), std::move(yieldedTransactionResources));
    ASSERT_THROWS_CODE(cachedPlanStage.restoreState(RestoreContext(nullptr)),
                       DBException,
                       ErrorCodes::QueryPlanKilled);
}

TEST_F(QueryStageCachedPlan, DoesNotThrowOnYieldRecoveryWhenIndexIsDroppedAfterPlanSelection) {
    // Create an index which we will drop later on.
    BSONObj keyPattern = BSON("c" << 1);
    addIndex(keyPattern);

    auto collection =
        acquireCollection(&_opCtx,
                          CollectionAcquisitionRequest::fromOpCtx(
                              &_opCtx, nss, AcquisitionPrerequisites::OperationType::kRead),
                          MODE_IS);
    ASSERT(collection.exists());

    // Query can be answered by either index on "a" or index on "b".
    auto findCommand = std::make_unique<FindCommandRequest>(nss);
    auto cq = std::make_unique<CanonicalQuery>(CanonicalQueryParams{
        .expCtx = ExpressionContextBuilder{}.fromRequest(opCtx(), *findCommand).build(),
        .parsedFind = ParsedFindCommandParams{std::move(findCommand)}});

    // We shouldn't have anything in the plan cache for this shape yet.
    PlanCache* cache = CollectionQueryInfo::get(collection.getCollectionPtr()).getPlanCache();
    ASSERT(cache);

    const size_t decisionWorks = 10;
    auto plannerParams = makePlannerParams(collection, *cq);
    CachedPlanStage cachedPlanStage(_expCtx.get(),
                                    collection,
                                    &_ws,
                                    cq.get(),
                                    decisionWorks,
                                    std::make_unique<MockStage>(_expCtx.get(), &_ws));

    NoopYieldPolicy yieldPolicy(&_opCtx, _opCtx.getServiceContext()->getFastClockSource());
    ASSERT_OK(cachedPlanStage.pickBestPlan(plannerParams, &yieldPolicy));

    // Drop an index while the CachedPlanStage is in a saved state. We should be able to restore
    // successfully.
    cachedPlanStage.saveState();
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
        dropIndex(client, keyPattern);
    }

    restoreTransactionResourcesToOperationContext(opCtx(), std::move(yieldedTransactionResources));
    cachedPlanStage.restoreState(RestoreContext(nullptr));
}

TEST_F(QueryStageCachedPlan, CachedPlanStashBudgetVerifiesWithoutReplan) {
    auto collection =
        acquireCollection(&_opCtx,
                          CollectionAcquisitionRequest::fromOpCtx(
                              &_opCtx, nss, AcquisitionPrerequisites::OperationType::kRead),
                          MODE_IS);
    ASSERT(collection.exists());

    auto findCommand = std::make_unique<FindCommandRequest>(nss);
    findCommand->setFilter(fromjson("{a: {$gte: 0}}"));
    auto cq = std::make_unique<CanonicalQuery>(CanonicalQueryParams{
        .expCtx = ExpressionContextBuilder{}.fromRequest(opCtx(), *findCommand).build(),
        .parsedFind = ParsedFindCommandParams{std::move(findCommand)}});
    auto key = plan_cache_key_factory::make<PlanCacheKey>(*cq, collection);

    PlanCache* cache = CollectionQueryInfo::get(collection.getCollectionPtr()).getPlanCache();
    ASSERT(cache);
    ASSERT_EQ(cache->get(key).state, PlanCache::CacheEntryState::kNotPresent);

    constexpr int kNumDocs = 300;
    constexpr size_t kBudgetBytes = 1024 * 1024;
    QueryKnobGuardForTest budgetGuard{opCtx(),
                                      "internalQueryClassicPlanEvaluationMaxMemoryBytes",
                                      static_cast<int>(kBudgetBytes)};

    auto plannerParams = makePlannerParams(collection, *cq);
    // High enough that only the stash byte budget can end the trial early.
    const size_t decisionWorks = 1000;
    auto mockChild = std::make_unique<MockStage>(_expCtx.get(), &_ws);
    const std::string pad(64 * 1024, 'x');
    for (int i = 0; i < kNumDocs; ++i) {
        auto id = _ws.allocate();
        auto* member = _ws.get(id);
        member->doc.setValue(Document{BSON("_id" << i << "a" << i << "pad" << pad)});
        _ws.transitionToOwnedObj(id);
        mockChild->enqueueAdvanced(id);
    }

    CachedPlanStage cachedPlanStage(
        _expCtx.get(), collection, &_ws, cq.get(), decisionWorks, std::move(mockChild));

    const auto counterBefore = readCachedPlanHitStashSizeLimit();
    ASSERT(counterBefore.has_value()) << "cachedPlanHitStashSizeLimit metric is not registered";

    NoopYieldPolicy yieldPolicy(&_opCtx, _opCtx.getServiceContext()->getFastClockSource());
    // A non-OK status would mean the stage asked to replan; hitting the byte budget must instead
    // verify the cached plan with the partial results.
    ASSERT_OK(cachedPlanStage.pickBestPlan(plannerParams, &yieldPolicy));
    ASSERT_TRUE(cachedPlanStage.bestPlanChosen());

    const auto counterAfter = readCachedPlanHitStashSizeLimit();
    ASSERT(counterAfter.has_value());
    ASSERT_EQ(*counterAfter, *counterBefore + 1);

    // No replan happened, so the plan cache entry state is unchanged.
    ASSERT_EQ(cache->get(key).state, PlanCache::CacheEntryState::kNotPresent);

    // The verified plan still drains the trial's partial buffer and then serves every document.
    ASSERT_EQ(getNumResultsForStage(_ws, &cachedPlanStage, cq.get()), kNumDocs);
    ASSERT_TRUE(cachedPlanStage.isEOF());
}

}  // namespace QueryStageCachedPlan
}  // namespace mongo
