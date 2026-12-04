// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/s/range_deleter_service.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/bson/oid.h"
#include "mongo/bson/timestamp.h"
#include "mongo/bson/unordered_fields_bsonobj_comparator.h"
#include "mongo/db/commands/server_status/server_status.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/global_catalog/chunk_manager.h"
#include "mongo/db/global_catalog/type_collection_common_types_gen.h"
#include "mongo/db/persistent_task_store.h"
#include "mongo/db/query/collation/collator_interface.h"
#include "mongo/db/repl/wait_for_majority_service.h"
#include "mongo/db/s/range_deleter_service_test.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/db/shard_role/shard_catalog/collection_metadata.h"
#include "mongo/db/shard_role/shard_catalog/collection_sharding_runtime.h"
#include "mongo/db/shard_role/shard_catalog/create_collection.h"
#include "mongo/db/shard_role/shard_catalog/operation_sharding_state.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/db/sharding_environment/sharding_runtime_d_params_gen.h"
#include "mongo/db/sharding_environment/sharding_statistics.h"
#include "mongo/db/versioning_protocol/chunk_version.h"
#include "mongo/db/versioning_protocol/database_version.h"
#include "mongo/platform/atomic.h"
#include "mongo/platform/random.h"
#include "mongo/s/resharding/type_collection_fields_gen.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/clock_source_mock.h"
#include "mongo/util/duration.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/time_support.h"

#include <ostream>

#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>

namespace mongo {

namespace {
constexpr auto kStartingTerm = 0L;

void simulateStepup(OperationContext* opCtx, long long term) {
    RangeDeleterService::get(opCtx)->onStepUpBegin(opCtx, term);
    RangeDeleterService::get(opCtx)->onStepUpComplete(opCtx, term);
    RangeDeleterService::get(opCtx)->getServiceUpFuture().get(opCtx);
}

// Reads rangeDeleterReadyQueueSize the way serverStatus reports it, from the shard's
// shardingStatistics section.
long long getReadyQueueSizeFromServerStatus(OperationContext* opCtx) {
    auto registry = ServerStatusSectionRegistry::instance();
    const auto it = std::find_if(registry->begin(), registry->end(), [](const auto& entry) {
        return entry.second->getSectionName() == "shardingStatistics";
    });
    ASSERT(it != registry->end());

    const auto section = it->second->generateSection(opCtx, BSONElement{});
    ASSERT(section.hasField("rangeDeleterReadyQueueSize")) << section;
    return section["rangeDeleterReadyQueueSize"].safeNumberLong();
}

// Reads rangeDeleterMaxThreads the way serverStatus reports it, from the shard's
// shardingStatistics section.
long long getMaxThreadsFromServerStatus(OperationContext* opCtx) {
    auto registry = ServerStatusSectionRegistry::instance();
    const auto it = std::find_if(registry->begin(), registry->end(), [](const auto& entry) {
        return entry.second->getSectionName() == "shardingStatistics";
    });
    ASSERT(it != registry->end());

    const auto section = it->second->generateSection(opCtx, BSONElement{});
    ASSERT(section.hasField("rangeDeleterMaxThreads")) << section;
    return section["rangeDeleterMaxThreads"].safeNumberLong();
}

class RangeDeleterServiceTestWithMockClock : public RangeDeleterServiceTest {
public:
    RangeDeleterServiceTestWithMockClock()
        : RangeDeleterServiceTest(Options().useMockClock(true, Milliseconds{1})) {}

    ClockSourceMock* fastClock() const {
        return checked_cast<ClockSourceMock*>(getServiceContext()->getFastClockSource());
    }
};
}  // namespace

/**
 *  RangeDeleterServiceTest implementation
 */
void RangeDeleterServiceTest::setUp() {
    ShardServerTestFixture::setUp();
    WaitForMajorityService::get(getServiceContext()).startup(getServiceContext());
    opCtx = operationContext();
    RangeDeleterService::get(opCtx)->onStartup(opCtx);
    simulateStepup(opCtx, kStartingTerm);
    createTestCollection(opCtx, nsCollA);
    createTestCollection(opCtx, nsCollB);

    {
        AutoGetCollection autoColl(opCtx, nsCollA, MODE_X);
        uuidCollA = autoColl->uuid();
        nssWithUuid[uuidCollA] = nsCollA;
        _setFilteringMetadataByUUID(opCtx, uuidCollA);
    }
    {
        AutoGetCollection autoColl(opCtx, nsCollB, MODE_X);
        uuidCollB = autoColl->uuid();
        nssWithUuid[uuidCollB] = nsCollB;
        _setFilteringMetadataByUUID(opCtx, uuidCollB);
    }

    rangeDeletionTask0ForCollA = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10));
    rangeDeletionTask1ForCollA = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 10), BSON(kShardKey << 20));
    rangeDeletionTask0ForCollB = createRangeDeletionTaskWithOngoingQueries(
        uuidCollB, BSON(kShardKey << 0), BSON(kShardKey << 10));
}

void RangeDeleterServiceTest::tearDown() {
    RangeDeleterService::get(opCtx)->onStepDown();
    RangeDeleterService::get(opCtx)->onShutdown();
    WaitForMajorityService::get(opCtx->getServiceContext()).shutDown();
    ShardServerTestFixture::tearDown();
}

void RangeDeleterServiceTest::_setFilteringMetadataByUUID(OperationContext* opCtx,
                                                          const UUID& uuid) {
    const OID epoch = OID::gen();
    NamespaceString nss = nssWithUuid[uuid];

    const CollectionMetadata metadata = [&]() {
        auto chunk = ChunkType(uuid,
                               ChunkRange{BSON(kShardKey << MINKEY), BSON(kShardKey << MAXKEY)},
                               ChunkVersion({epoch, Timestamp(1, 1)}, {1, 0}),
                               ShardId("this"));
        CurrentChunkManager cm(makeStandaloneRoutingTableHistory(
            RoutingTableHistory::makeNew(nss,
                                         uuid,
                                         kShardKeyPattern,
                                         false, /* unsplittable */
                                         nullptr,
                                         false,
                                         epoch,
                                         Timestamp(1, 1),
                                         /*timeseriesFields=*/boost::none,
                                         /*reshardingFields=*/boost::none,
                                         true,
                                         {std::move(chunk)})));

        return CollectionMetadata(std::move(cm), ShardId("this"));
    }();

    CollectionShardingRuntime::acquireExclusive(opCtx, nss)->setCollectionMetadata(opCtx, metadata);
}

/**
** TESTS
*/

TEST_F(RangeDeleterServiceTest, RegisterAndProcessSingleTask) {
    auto rds = RangeDeleterService::get(opCtx);
    auto taskWithOngoingQueries = rangeDeletionTask0ForCollA;

    auto completionFuture =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries->getTask(),
                                        taskWithOngoingQueries->getOngoingQueriesFuture());
    // The task can't be processed (hence completed) before ongoing queries drain.
    ASSERT(!completionFuture.isReady());
    ASSERT_EQ(1, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

    // Pretend ongoing queries have drained and check task is processed.
    taskWithOngoingQueries->drainOngoingQueries();
    completionFuture.get(opCtx);
    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
}

TEST_F(RangeDeleterServiceTest, RegisterDuplicateTaskForSameRangeReturnsOriginalFuture) {
    auto rds = RangeDeleterService::get(opCtx);
    auto taskWithOngoingQueries = rangeDeletionTask0ForCollA;

    auto originalTaskCompletionFuture =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries->getTask(),
                                        taskWithOngoingQueries->getOngoingQueriesFuture());

    // Trying registering a duplicate task must return a future without throwing errors.
    auto duplicateTaskCompletionFuture =
        rds->registerTask(taskWithOngoingQueries->getTask(), SemiFuture<void>::makeReady());

    // Check that the state of the original task is not affected.
    ASSERT(!originalTaskCompletionFuture.isReady());

    // Check that no new task has been registered.
    ASSERT_EQ(1, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

    // Check that - upon range deletion completion - both original and "duplicate" futures are
    // ready.
    taskWithOngoingQueries->drainOngoingQueries();
    originalTaskCompletionFuture.get(opCtx);
    ASSERT(duplicateTaskCompletionFuture.isReady());
    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
}

TEST_F(RangeDeleterServiceTest, RegisterAndProcessMoreTasksForSameCollection) {
    auto rds = RangeDeleterService::get(opCtx);
    auto task0WithOngoingQueries = rangeDeletionTask0ForCollA;
    auto task1WithOngoingQueries = rangeDeletionTask1ForCollA;

    // Register 2 tasks for the same collection.
    auto completionFuture0 =
        registerAndCreatePersistentTask(opCtx,
                                        task0WithOngoingQueries->getTask(),
                                        task0WithOngoingQueries->getOngoingQueriesFuture());
    auto completionFuture1 =
        registerAndCreatePersistentTask(opCtx,
                                        task1WithOngoingQueries->getTask(),
                                        task1WithOngoingQueries->getOngoingQueriesFuture());

    // The tasks can't be processed (hence completed) before ongoing queries drain.
    ASSERT(!completionFuture0.isReady());
    ASSERT(!completionFuture1.isReady());
    ASSERT_EQ(2, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

    // Pretend ongoing queries have drained for task 1 and check it gets processed.
    task1WithOngoingQueries->drainOngoingQueries();
    completionFuture1.get(opCtx);
    ASSERT_EQ(1, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

    // Pretend ongoing queries have drained for task 0 and check it gets processed.
    task0WithOngoingQueries->drainOngoingQueries();
    completionFuture0.get(opCtx);
    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
}

TEST_F(RangeDeleterServiceTest, RegisterAndProcessTasksForDifferentCollections) {
    auto rds = RangeDeleterService::get(opCtx);
    auto taskWithOngoingQueriesCollA = rangeDeletionTask0ForCollA;
    auto taskWithOngoingQueriesCollB = rangeDeletionTask0ForCollB;

    // Register 1 tasks for `collA` and 1 task for `collB`.
    auto completionFutureCollA =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueriesCollA->getTask(),
                                        taskWithOngoingQueriesCollA->getOngoingQueriesFuture());
    auto completionFutureCollB =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueriesCollB->getTask(),
                                        taskWithOngoingQueriesCollB->getOngoingQueriesFuture());

    // The tasks can't be processed (hence completed) before ongoing queries drain.
    ASSERT(!completionFutureCollA.isReady());
    ASSERT(!completionFutureCollB.isReady());
    ASSERT_EQ(1, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
    ASSERT_EQ(1, rds->getNumRangeDeletionTasksForCollection(uuidCollB));

    // Pretend ongoing queries have drained for task on coll B and check that:
    // - Task for `collB` gets processed
    // - Task for `collA` is not affected.
    taskWithOngoingQueriesCollB->drainOngoingQueries();
    completionFutureCollB.get(opCtx);
    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollB));
    ASSERT_EQ(1, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

    // Pretend ongoing queries have drained for task on coll A and check it gets processed.
    taskWithOngoingQueriesCollA->drainOngoingQueries();
    completionFutureCollA.get(opCtx);
    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
}

TEST_F(RangeDeleterServiceTest, DelayForSecondaryQueriesIsHonored) {
    int defaultOrphanCleanupDelaySecs = orphanCleanupDelaySecs.load();
    ScopeGuard reset([=] { orphanCleanupDelaySecs.store(defaultOrphanCleanupDelaySecs); });

    // Set delay for waiting secondary queries to 2 seconds.
    orphanCleanupDelaySecs.store(2);

    auto taskWithOngoingQueries = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10), CleanWhenEnum::kDelayed);

    auto completionFuture =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries->getTask(),
                                        taskWithOngoingQueries->getOngoingQueriesFuture());

    // Check that the task lasts at least 2 seconds from the moment ongoing queries drain.
    auto start = Date_t::now();
    taskWithOngoingQueries->drainOngoingQueries();
    completionFuture.get(opCtx);
    auto end = Date_t::now();

    auto elapsed = end.toDurationSinceEpoch() - start.toDurationSinceEpoch();
    ASSERT(elapsed >= Milliseconds(2000));
}

TEST_F(RangeDeleterServiceTest, ScheduledTaskInvalidatedOnStepDown) {
    auto rds = RangeDeleterService::get(opCtx);

    auto taskWithOngoingQueries = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10), CleanWhenEnum::kDelayed);
    // Mark ongoing queries as completed.
    taskWithOngoingQueries->drainOngoingQueries();

    auto completionFuture =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries->getTask(),
                                        taskWithOngoingQueries->getOngoingQueriesFuture());

    // Manually trigger disabling of the service.
    rds->onStepDown();
    try {
        completionFuture.get(opCtx);
    } catch (const ExceptionFor<ErrorCategory::Interruption>&) {
        // Expect an interruption error when the service gets disabled.
    }
}

TEST_F(RangeDeleterServiceTest, NoActionPossibleIfServiceIsDown) {
    auto rds = RangeDeleterService::get(opCtx);

    // Manually trigger disabling of the service.
    rds->onStepDown();
    auto taskWithOngoingQueries = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10), CleanWhenEnum::kDelayed);

    ASSERT_THROWS_CODE(
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries->getTask(),
                                        taskWithOngoingQueries->getOngoingQueriesFuture()),
        DBException,
        ErrorCodes::NotWritablePrimary);

    ASSERT_THROWS_CODE(rds->completeTask(taskWithOngoingQueries->getTask().getCollectionUuid(),
                                         taskWithOngoingQueries->getTask().getRange()),
                       DBException,
                       ErrorCodes::NotYetInitialized);

    ASSERT_THROWS_CODE(rds->getNumRangeDeletionTasksForCollection(
                           taskWithOngoingQueries->getTask().getCollectionUuid()),
                       DBException,
                       ErrorCodes::NotYetInitialized);
}

TEST_F(RangeDeleterServiceTest, NoOverlappingRangeDeletionsFuture) {
    auto rds = RangeDeleterService::get(opCtx);

    // No range deletion task registered.
    ChunkRange inputRange(BSON(kShardKey << 0), BSON(kShardKey << 10));
    auto fut = rds->getOverlappingRangeDeletionsFuture(uuidCollA, inputRange);
    ASSERT(fut.isReady());

    // Register a range deletion task.
    auto taskWithOngoingQueries = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10));
    auto completionFuture =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries->getTask(),
                                        taskWithOngoingQueries->getOngoingQueriesFuture());

    // Totally unrelated range.
    inputRange = ChunkRange(BSON(kShardKey << -10), BSON(kShardKey << -3));
    fut = rds->getOverlappingRangeDeletionsFuture(uuidCollA, inputRange);
    ASSERT(fut.isReady());

    // Range "touching" lower bound.
    inputRange = ChunkRange(BSON(kShardKey << -10), BSON(kShardKey << 0));
    fut = rds->getOverlappingRangeDeletionsFuture(uuidCollA, inputRange);
    ASSERT(fut.isReady());

    // Range "touching" upper bound.
    inputRange = ChunkRange(BSON(kShardKey << 10), BSON(kShardKey << 20));
    fut = rds->getOverlappingRangeDeletionsFuture(uuidCollA, inputRange);
    ASSERT(fut.isReady());
}

TEST_F(RangeDeleterServiceTest, OneOverlappingRangeDeletionFuture) {
    auto rds = RangeDeleterService::get(opCtx);
    auto taskWithOngoingQueries = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10));

    auto completionFuture =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries->getTask(),
                                        taskWithOngoingQueries->getOngoingQueriesFuture());

    std::vector<SharedSemiFuture<void>> waitForRangeToBeDeletedFutures;

    // Exact match.
    ChunkRange inputRange(BSON(kShardKey << 0), BSON(kShardKey << 10));
    auto fut = rds->getOverlappingRangeDeletionsFuture(uuidCollA, inputRange);
    ASSERT(!fut.isReady());
    waitForRangeToBeDeletedFutures.push_back(fut);

    // Super-range.
    inputRange = ChunkRange(BSON(kShardKey << -10), BSON(kShardKey << 20));
    fut = rds->getOverlappingRangeDeletionsFuture(uuidCollA, inputRange);
    ASSERT(!fut.isReady());
    waitForRangeToBeDeletedFutures.push_back(fut);

    // Super range touching upper bound.
    inputRange = ChunkRange(BSON(kShardKey << -10), BSON(kShardKey << 10));
    fut = rds->getOverlappingRangeDeletionsFuture(uuidCollA, inputRange);
    ASSERT(!fut.isReady());
    waitForRangeToBeDeletedFutures.push_back(fut);

    // Super range touching lower bound.
    inputRange = ChunkRange(BSON(kShardKey << 0), BSON(kShardKey << 20));
    fut = rds->getOverlappingRangeDeletionsFuture(uuidCollA, inputRange);
    ASSERT(!fut.isReady());
    waitForRangeToBeDeletedFutures.push_back(fut);

    // Sub-range.
    inputRange = ChunkRange(BSON(kShardKey << 3), BSON(kShardKey << 6));
    fut = rds->getOverlappingRangeDeletionsFuture(uuidCollA, inputRange);
    ASSERT(!fut.isReady());
    waitForRangeToBeDeletedFutures.push_back(fut);

    // Sub-range touching upper bound.
    inputRange = ChunkRange(BSON(kShardKey << 3), BSON(kShardKey << 10));
    fut = rds->getOverlappingRangeDeletionsFuture(uuidCollA, inputRange);
    ASSERT(!fut.isReady());
    waitForRangeToBeDeletedFutures.push_back(fut);

    // Sub-range touching lower bound.
    inputRange = ChunkRange(BSON(kShardKey << 0), BSON(kShardKey << 6));
    fut = rds->getOverlappingRangeDeletionsFuture(uuidCollA, inputRange);
    ASSERT(!fut.isReady());
    waitForRangeToBeDeletedFutures.push_back(fut);

    // Drain ongoing queries to start the task and check futures get marked as ready.
    taskWithOngoingQueries->drainOngoingQueries();
    for (const auto& future : waitForRangeToBeDeletedFutures) {
        future.get(opCtx);
    }
}

TEST_F(RangeDeleterServiceTest, MultipleOverlappingRangeDeletionsFuture) {
    auto rds = RangeDeleterService::get(opCtx);

    // Register range deletion tasks [0, 10) - [10, 20) - [20, 30).
    auto taskWithOngoingQueries0 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10));
    auto completionFuture0 =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries0->getTask(),
                                        taskWithOngoingQueries0->getOngoingQueriesFuture());
    auto taskWithOngoingQueries10 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 10), BSON(kShardKey << 20));
    auto completionFuture10 =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries10->getTask(),
                                        taskWithOngoingQueries10->getOngoingQueriesFuture());
    auto taskWithOngoingQueries30 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 30), BSON(kShardKey << 40));
    auto completionFuture30 =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries30->getTask(),
                                        taskWithOngoingQueries30->getOngoingQueriesFuture());

    // Exact match with [0, 10).
    ChunkRange inputRange(BSON(kShardKey << 0), BSON(kShardKey << 10));
    auto futureReadyWhenTask0Ready = rds->getOverlappingRangeDeletionsFuture(uuidCollA, inputRange);
    ASSERT(!futureReadyWhenTask0Ready.isReady());

    // Super-range spanning across [0, 10) and [10, 20).
    inputRange = ChunkRange(BSON(kShardKey << -10), BSON(kShardKey << 20));
    auto futureReadyWhenTasks0And10Ready =
        rds->getOverlappingRangeDeletionsFuture(uuidCollA, inputRange);
    ASSERT(!futureReadyWhenTasks0And10Ready.isReady());

    // Super-range spanning across [0, 10), [10, 20) and [30, 40).
    inputRange = ChunkRange(BSON(kShardKey << -10), BSON(kShardKey << 50));
    auto futureReadyWhenTasks0And10And30Ready =
        rds->getOverlappingRangeDeletionsFuture(uuidCollA, inputRange);
    ASSERT(!futureReadyWhenTasks0And10And30Ready.isReady());

    // Drain ongoing queries one task per time and check only expected futures get marked as ready.
    taskWithOngoingQueries0->drainOngoingQueries();
    futureReadyWhenTask0Ready.get(opCtx);
    ASSERT(!futureReadyWhenTasks0And10Ready.isReady());
    ASSERT(!futureReadyWhenTasks0And10And30Ready.isReady());

    taskWithOngoingQueries10->drainOngoingQueries();
    futureReadyWhenTasks0And10Ready.get(opCtx);
    ASSERT(!futureReadyWhenTasks0And10And30Ready.isReady());

    taskWithOngoingQueries30->drainOngoingQueries();
    futureReadyWhenTasks0And10And30Ready.get(opCtx);
}

TEST_F(RangeDeleterServiceTest, GetOverlappingRangeDeletionsResilientToRefineShardKey) {
    auto rds = RangeDeleterService::get(opCtx);

    // Register range deletion tasks [0, 10) - [10, 20) - [20, 30).
    auto taskWithOngoingQueries0 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10));
    auto completionFuture0 =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries0->getTask(),
                                        taskWithOngoingQueries0->getOngoingQueriesFuture());
    auto taskWithOngoingQueries10 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 10), BSON(kShardKey << 20));
    auto completionFuture10 =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries10->getTask(),
                                        taskWithOngoingQueries10->getOngoingQueriesFuture());
    auto taskWithOngoingQueries30 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 30), BSON(kShardKey << 40));
    auto completionFuture30 =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries30->getTask(),
                                        taskWithOngoingQueries30->getOngoingQueriesFuture());

    // Exact match with [0, 10).
    ChunkRange inputRange(BSON(kShardKey << 0 << "b"
                                         << "lol"),
                          BSON(kShardKey << 9 << "b"
                                         << "lol"));
    auto futureReadyWhenTask0Ready = rds->getOverlappingRangeDeletionsFuture(uuidCollA, inputRange);
    ASSERT(!futureReadyWhenTask0Ready.isReady());

    // Super-range spanning across [0, 10) and [10, 20).
    inputRange = ChunkRange(BSON(kShardKey << -10 << "b"
                                           << "lol"),
                            BSON(kShardKey << 15 << "b"
                                           << "lol"));
    auto futureReadyWhenTasks0And10Ready =
        rds->getOverlappingRangeDeletionsFuture(uuidCollA, inputRange);
    ASSERT(!futureReadyWhenTasks0And10Ready.isReady());

    // Super-range spanning across [0, 10), [10, 20) and [30, 40).
    inputRange = ChunkRange(BSON(kShardKey << -10 << "b"
                                           << "lol"),
                            BSON(kShardKey << 50 << "b"
                                           << "lol"));
    auto futureReadyWhenTasks0And10And30Ready =
        rds->getOverlappingRangeDeletionsFuture(uuidCollA, inputRange);
    ASSERT(!futureReadyWhenTasks0And10And30Ready.isReady());

    // Drain ongoing queries one task per time and check only expected futures get marked as ready.
    taskWithOngoingQueries0->drainOngoingQueries();
    futureReadyWhenTask0Ready.get(opCtx);
    ASSERT(!futureReadyWhenTasks0And10Ready.isReady());
    ASSERT(!futureReadyWhenTasks0And10And30Ready.isReady());

    taskWithOngoingQueries10->drainOngoingQueries();
    futureReadyWhenTasks0And10Ready.get(opCtx);
    ASSERT(!futureReadyWhenTasks0And10And30Ready.isReady());

    taskWithOngoingQueries30->drainOngoingQueries();
    futureReadyWhenTasks0And10And30Ready.get(opCtx);
}

TEST_F(RangeDeleterServiceTest, DumpState) {
    auto rds = RangeDeleterService::get(opCtx);
    auto task0WithOngoingQueriesCollA = rangeDeletionTask0ForCollA;
    auto task1WithOngoingQueriesCollA = rangeDeletionTask1ForCollA;
    auto taskWithOngoingQueriesCollB = rangeDeletionTask0ForCollB;

    // Register 2 tasks for `collA` and 1 task for `collB`.
    auto completionFuture0CollA =
        registerAndCreatePersistentTask(opCtx,
                                        task0WithOngoingQueriesCollA->getTask(),
                                        task0WithOngoingQueriesCollA->getOngoingQueriesFuture());
    auto completionFuture1CollA =
        registerAndCreatePersistentTask(opCtx,
                                        task1WithOngoingQueriesCollA->getTask(),
                                        task1WithOngoingQueriesCollA->getOngoingQueriesFuture());
    auto completionFutureCollB =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueriesCollB->getTask(),
                                        taskWithOngoingQueriesCollB->getOngoingQueriesFuture());

    // The tasks can't be processed (hence completed) before ongoing queries drain.
    ASSERT(!completionFuture0CollA.isReady());
    ASSERT(!completionFuture1CollA.isReady());
    ASSERT(!completionFutureCollB.isReady());
    ASSERT_EQ(2, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
    ASSERT_EQ(1, rds->getNumRangeDeletionTasksForCollection(uuidCollB));

    auto state = dumpStateAsMap(opCtx);
    const auto& task0A = task0WithOngoingQueriesCollA->getTask();
    const auto& task1A = task1WithOngoingQueriesCollA->getTask();
    const auto& taskB = taskWithOngoingQueriesCollB->getTask();
    const auto& collAId = task0A.getCollectionUuid();
    const auto& collBId = taskB.getCollectionUuid();
    ASSERT_EQ(state[collAId].size(), 2);
    ASSERT_TRUE(state[collAId].contains(task0A.getRange()));
    ASSERT_TRUE(state[collAId].contains(task1A.getRange()));
    ASSERT_EQ(state[collBId].size(), 1);
    ASSERT_TRUE(state[collBId].contains(taskB.getRange()));
}

TEST_F(RangeDeleterServiceTest, TotalNumOfRegisteredTasks) {
    auto rds = RangeDeleterService::get(opCtx);
    auto task0WithOngoingQueriesCollA = rangeDeletionTask0ForCollA;
    auto task1WithOngoingQueriesCollA = rangeDeletionTask1ForCollA;
    auto taskWithOngoingQueriesCollB = rangeDeletionTask0ForCollB;

    // Register 2 tasks for `collA` and 1 task for `collB`.
    auto completionFuture0CollA =
        registerAndCreatePersistentTask(opCtx,
                                        rangeDeletionTask0ForCollA->getTask(),
                                        rangeDeletionTask0ForCollA->getOngoingQueriesFuture());
    auto completionFuture1CollA =
        registerAndCreatePersistentTask(opCtx,
                                        rangeDeletionTask1ForCollA->getTask(),
                                        rangeDeletionTask1ForCollA->getOngoingQueriesFuture());
    auto completionFutureCollB =
        registerAndCreatePersistentTask(opCtx,
                                        rangeDeletionTask0ForCollB->getTask(),
                                        rangeDeletionTask0ForCollB->getOngoingQueriesFuture());

    ASSERT_EQ(3, rds->totalNumOfRegisteredTasks());
}

TEST_F(RangeDeleterServiceTest, RegisterTaskWithDisableResumableRangeDeleterFlagEnabled) {
    unittest::ServerParameterGuard disableRangeDeleter{"disableResumableRangeDeleter", true};

    auto rds = RangeDeleterService::get(opCtx);
    auto taskWithOngoingQueries = rangeDeletionTask0ForCollA;
    auto completionFuture =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries->getTask(),
                                        taskWithOngoingQueries->getOngoingQueriesFuture());
    ASSERT(completionFuture.isReady());
    ASSERT_THROWS_CODE(
        completionFuture.get(opCtx), DBException, ErrorCodes::ResumableRangeDeleterDisabled);
    ASSERT_EQ(1, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

    auto overlappingRangeFuture = rds->getOverlappingRangeDeletionsFuture(
        uuidCollA, taskWithOngoingQueries->getTask().getRange());
    ASSERT(overlappingRangeFuture.isReady());
    ASSERT_THROWS_CODE(
        overlappingRangeFuture.get(opCtx), DBException, ErrorCodes::ResumableRangeDeleterDisabled);
}

TEST_F(RangeDeleterServiceTest,
       GetOverlappingRangeDeletionsFutureWithDisableResumableRangeDeleterFlagEnabled) {
    auto rds = RangeDeleterService::get(opCtx);
    auto taskWithOngoingQueries = rangeDeletionTask0ForCollA;
    auto completionFuture =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries->getTask(),
                                        taskWithOngoingQueries->getOngoingQueriesFuture());
    ASSERT(!completionFuture.isReady());
    ASSERT_EQ(1, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

    auto overlappingRangeFuture = rds->getOverlappingRangeDeletionsFuture(
        uuidCollA, taskWithOngoingQueries->getTask().getRange());
    ASSERT(!overlappingRangeFuture.isReady());

    unittest::ServerParameterGuard disableRangeDeleter{"disableResumableRangeDeleter", true};
    auto overlappingRangeFutureWhenDisabled = rds->getOverlappingRangeDeletionsFuture(
        uuidCollA, taskWithOngoingQueries->getTask().getRange());
    ASSERT(overlappingRangeFutureWhenDisabled.isReady());
}

TEST_F(RangeDeleterServiceTest, RescheduleRangeDeletionTasksOnStepUp) {
    PseudoRandom random(SecureRandom().nextInt64());
    auto rds = RangeDeleterService::get(opCtx);

    // Trigger step-down.
    rds->onStepDown();

    // Random number of range deletion documents to generate (minimum 1, maximum 20).
    int nRangeDeletionTasks = random.nextInt32(20) + 1;

    PersistentTaskStore<RangeDeletionTask> store(NamespaceString::kRangeDeletionNamespace);

    // Generate and persist range deleter tasks (some pending, some non-pending, some non-pending &&
    // processing).
    int nNonPending = 0, nNonPendingAndProcessing = 0;
    int minBound = 0;
    for (int i = 0; i < nRangeDeletionTasks; i++) {
        auto rangeDeletionTask = createRangeDeletionTask(uuidCollA,
                                                         BSON(kShardKey << minBound),
                                                         BSON(kShardKey << minBound + 10),
                                                         CleanWhenEnum::kDelayed);
        minBound += 10;

        auto rand = random.nextInt32() % 3;
        if (rand == 0) {
            // Pending range deletion task.
            rangeDeletionTask.setPending(true);
        } else if (rand == 1) {
            // Non-pending range deletion task.
            rangeDeletionTask.setPending(false);
            nNonPending++;
        } else if (rand == 2) {
            // Non-pending and processing range deletion task.
            rangeDeletionTask.setPending(false);
            rangeDeletionTask.setProcessing(true);
            nNonPendingAndProcessing++;
        }

        store.add(opCtx, rangeDeletionTask);
    }

    // Trigger step-up.
    simulateStepup(opCtx, kStartingTerm + 1);

    // Check that all non-pending tasks are being rescheduled.
    ASSERT_EQ(nNonPending + nNonPendingAndProcessing,
              rds->getNumRangeDeletionTasksForCollection(uuidCollA));
}

TEST_F(RangeDeleterServiceTest, PerformActualRangeDeletion) {
    auto rds = RangeDeleterService::get(opCtx);
    auto taskWithOngoingQueries = rangeDeletionTask0ForCollA;
    auto nss = nssWithUuid[uuidCollA];
    DBDirectClient dbclient(opCtx);

    insertDocsWithinRange(opCtx, nss, 0, 10, 10);
    ASSERT_EQUALS(dbclient.count(nss, BSONObj()), 10);

    auto completionFuture =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries->getTask(),
                                        taskWithOngoingQueries->getOngoingQueriesFuture());

    // The task can't be processed (hence completed) before ongoing queries drain.
    ASSERT(!completionFuture.isReady());
    ASSERT_EQ(1, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
    ASSERT_EQUALS(dbclient.count(NamespaceString::kRangeDeletionNamespace), 1);
    verifyRangeDeletionTasks(opCtx, uuidCollA, {taskWithOngoingQueries->getTask().getRange()});

    // Pretend ongoing queries have drained and make sure the task completes.
    taskWithOngoingQueries->drainOngoingQueries();
    completionFuture.get(opCtx);
    ASSERT_EQUALS(dbclient.count(nss), 0);
}

TEST_F(RangeDeleterServiceTest, OnlyRemoveDocumentsInRangeToDelete) {
    auto rds = RangeDeleterService::get(opCtx);
    auto nss = nssWithUuid[uuidCollA];
    DBDirectClient dbclient(opCtx);

    for (const int workerCount : {1, 2}) {
        unittest::ServerParameterGuard threadCount{"rangeDeleterThreadsCount", workerCount};

        // Documents outside both ranges survive deletion, and _id is the shard key.
        dbclient.remove(nss, BSONObj{});

        auto taskWithOngoingQueries1 = createRangeDeletionTaskWithOngoingQueries(
            uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10));
        auto taskWithOngoingQueries2 = createRangeDeletionTaskWithOngoingQueries(
            uuidCollA, BSON(kShardKey << 10), BSON(kShardKey << 20));

        // Insert docs within the range targeted by the deletion task.
        int numDocsToDelete = insertDocsWithinRange(opCtx, nss, 0, 10, 10);
        numDocsToDelete += insertDocsWithinRange(opCtx, nss, 10, 20, 10);
        ASSERT_EQUALS(dbclient.count(nss), numDocsToDelete);

        // Insert docs in a different range.
        int numDocsToKeep = insertDocsWithinRange(opCtx, nss, 20, 25, 5);
        numDocsToKeep += insertDocsWithinRange(opCtx, nss, 100, 105, 5);
        ASSERT_EQUALS(dbclient.count(nss), numDocsToKeep + numDocsToDelete);

        auto completionFuture1 =
            registerAndCreatePersistentTask(opCtx,
                                            taskWithOngoingQueries1->getTask(),
                                            taskWithOngoingQueries1->getOngoingQueriesFuture());

        auto completionFuture2 =
            registerAndCreatePersistentTask(opCtx,
                                            taskWithOngoingQueries2->getTask(),
                                            taskWithOngoingQueries2->getOngoingQueriesFuture());
        // The task can't be processed (hence completed) before ongoing queries drain.
        ASSERT(!completionFuture1.isReady());
        ASSERT(!completionFuture2.isReady());

        ASSERT_EQ(2, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
        ASSERT_EQUALS(dbclient.count(NamespaceString::kRangeDeletionNamespace), 2);
        verifyRangeDeletionTasks(opCtx,
                                 uuidCollA,
                                 {taskWithOngoingQueries1->getTask().getRange(),
                                  taskWithOngoingQueries2->getTask().getRange()});

        // Pretend ongoing queries have drained and make sure only orphans were cleared up.
        taskWithOngoingQueries1->drainOngoingQueries();
        taskWithOngoingQueries2->drainOngoingQueries();

        completionFuture1.get(opCtx);
        completionFuture2.get(opCtx);
        ASSERT_EQUALS(dbclient.count(nss), numDocsToKeep);

        // completeTask() fulfills these futures before removePersistentTask(). Wait for the
        // persisted documents to disappear so the next iteration's exact count starts from zero.
        const auto cleanupDeadline = Date_t::now() + Seconds(30);
        while (dbclient.count(NamespaceString::kRangeDeletionNamespace) != 0 &&
               Date_t::now() < cleanupDeadline) {
            sleepmillis(10);
        }
        ASSERT_EQUALS(dbclient.count(NamespaceString::kRangeDeletionNamespace), 0);
    }
}

TEST_F(RangeDeleterServiceTest, RegisterAndProcessSingleTaskWithKeyPattern) {
    auto rds = RangeDeleterService::get(opCtx);
    auto taskWithOngoingQueries =
        createRangeDeletionTaskWithOngoingQueries(uuidCollA,
                                                  BSON(kShardKey << 0),
                                                  BSON(kShardKey << 10),
                                                  CleanWhenEnum::kNow,
                                                  false,
                                                  KeyPattern(kShardKeyPattern));

    auto completionFuture =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries->getTask(),
                                        taskWithOngoingQueries->getOngoingQueriesFuture());

    // The task can't be processed (hence completed) before ongoing queries drain.
    ASSERT(!completionFuture.isReady());
    ASSERT_EQ(1, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

    // Make sure deletion can proceed even without filtering metadata.
    _clearFilteringMetadataByUUID(opCtx, uuidCollA);

    // Pretend ongoing queries have drained and check task is processed.
    taskWithOngoingQueries->drainOngoingQueries();
    completionFuture.get(opCtx);
    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
}  // namespace mongo

TEST_F(RangeDeleterServiceTest, PerformActualRangeDeletionWithKeyPattern) {
    auto rds = RangeDeleterService::get(opCtx);
    auto taskWithOngoingQueries =
        createRangeDeletionTaskWithOngoingQueries(uuidCollA,
                                                  BSON(kShardKey << 0),
                                                  BSON(kShardKey << 10),
                                                  CleanWhenEnum::kNow,
                                                  false,
                                                  KeyPattern(kShardKeyPattern));
    auto nss = nssWithUuid[uuidCollA];
    DBDirectClient dbclient(opCtx);

    insertDocsWithinRange(opCtx, nss, 0, 10, 10);
    ASSERT_EQUALS(dbclient.count(nss, BSONObj()), 10);

    auto completionFuture =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries->getTask(),
                                        taskWithOngoingQueries->getOngoingQueriesFuture());

    // The task can't be processed (hence completed) before ongoing queries drain.
    ASSERT(!completionFuture.isReady());
    ASSERT_EQ(1, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
    ASSERT_EQUALS(dbclient.count(NamespaceString::kRangeDeletionNamespace), 1);
    verifyRangeDeletionTasks(opCtx, uuidCollA, {taskWithOngoingQueries->getTask().getRange()});

    // Make sure deletion can proceed even without filtering metadata.
    _clearFilteringMetadataByUUID(opCtx, uuidCollA);

    // Pretend ongoing queries have drained and check task is processed.
    taskWithOngoingQueries->drainOngoingQueries();
    completionFuture.get(opCtx);
    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
    ASSERT_EQUALS(dbclient.count(nss), 0);
}

TEST_F(RangeDeleterServiceTest, GetOverlappingRangeDeletionsWithNonContiguousTasks) {
    auto rds = RangeDeleterService::get(opCtx);

    // Register range deletion tasks [0, 10) - [10, 20) - [30, 40).
    auto taskWithOngoingQueries0 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10));
    auto completionFuture0 =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries0->getTask(),
                                        taskWithOngoingQueries0->getOngoingQueriesFuture());
    auto taskWithOngoingQueries10 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 10), BSON(kShardKey << 20));
    auto completionFuture10 =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries10->getTask(),
                                        taskWithOngoingQueries10->getOngoingQueriesFuture());
    auto taskWithOngoingQueries30 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 30), BSON(kShardKey << 40));
    auto completionFuture30 =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries30->getTask(),
                                        taskWithOngoingQueries30->getOngoingQueriesFuture());

    // Range overlapping with [10, 20) and [30, 40).
    auto inputRange = ChunkRange(BSON(kShardKey << 25), BSON(kShardKey << 35));
    auto futureReadyWhenTask30Ready =
        rds->getOverlappingRangeDeletionsFuture(uuidCollA, inputRange);
    ASSERT(!futureReadyWhenTask30Ready.isReady());

    // Drain ongoing queries one task per time and check only expected futures get marked as ready.
    taskWithOngoingQueries0->drainOngoingQueries();
    ASSERT(!futureReadyWhenTask30Ready.isReady());

    taskWithOngoingQueries10->drainOngoingQueries();
    ASSERT(!futureReadyWhenTask30Ready.isReady());

    taskWithOngoingQueries30->drainOngoingQueries();
    ASSERT_OK(futureReadyWhenTask30Ready.getNoThrow(opCtx));
}

TEST_F(RangeDeleterServiceTest, RegisterPendingTaskAndMarkItNonPending) {
    // Set delay for waiting secondary queries to 0.
    int defaultOrphanCleanupDelaySecs = orphanCleanupDelaySecs.load();
    ScopeGuard reset([=] { orphanCleanupDelaySecs.store(defaultOrphanCleanupDelaySecs); });
    orphanCleanupDelaySecs.store(0);

    auto rds = RangeDeleterService::get(opCtx);
    auto taskWithOngoingQueries = rangeDeletionTask0ForCollA;

    // Drain queries since the beginning.
    taskWithOngoingQueries->drainOngoingQueries();

    // Register task as pending (will not be processed until someone registers it again as
    // !pending).
    auto completionFuture = rds->registerTask(taskWithOngoingQueries->getTask(),
                                              taskWithOngoingQueries->getOngoingQueriesFuture(),
                                              RangeDeleterService::TaskPending::kPending);

    ASSERT(!completionFuture.isReady());

    // Re-registering the task as non-pending must unblock the range deletion.
    registerAndCreatePersistentTask(
        opCtx, taskWithOngoingQueries->getTask(), taskWithOngoingQueries->getOngoingQueriesFuture())
        .get(opCtx);

    completionFuture.get();
    ASSERT(completionFuture.isReady());
}

TEST_F(RangeDeleterServiceTest, WaitForOngoingQueriesInvalidatedOnStepDown) {
    auto rds = RangeDeleterService::get(opCtx);

    auto taskWithOngoingQueries =
        createRangeDeletionTaskWithOngoingQueries(uuidCollA, BSON("a" << 0), BSON("a" << 10));

    auto completionFuture = rds->registerTask(taskWithOngoingQueries->getTask(),
                                              taskWithOngoingQueries->getOngoingQueriesFuture());

    // Manually trigger disabling of the service.
    rds->onStepDown();
    try {
        completionFuture.get(opCtx);
    } catch (const ExceptionFor<ErrorCategory::Interruption>&) {
        // Future must have been set to an interruption error because the service was disabled.
    }
}

TEST_F(RangeDeleterServiceTest, ProcessingFlagIsSetWhenRangeDeletionExecutionStarts) {
    auto rds = RangeDeleterService::get(opCtx);
    auto taskWithOngoingQueries = rangeDeletionTask0ForCollA;

    auto completionFuture =
        registerAndCreatePersistentTask(opCtx,
                                        taskWithOngoingQueries->getTask(),
                                        taskWithOngoingQueries->getOngoingQueriesFuture());

    // Check the `ongoing` flag is still not present since the range deletion hasn't started yet.
    verifyProcessingFlag(opCtx,
                         uuidCollA,
                         rangeDeletionTask0ForCollA->getTask().getRange(),
                         /*processingExpected=*/false);

    {
        // Add a failpoint to pause the range deletion execution after setting the `ongoing` flag.
        FailPointEnableBlock hangBeforeDoingDeletionFp("hangBeforeDoingDeletion");

        // Mark ongoing queries as drained and check the `ongoing` flag is present.
        taskWithOngoingQueries->drainOngoingQueries();

        hangBeforeDoingDeletionFp.wait();
        verifyProcessingFlag(opCtx,
                             uuidCollA,
                             rangeDeletionTask0ForCollA->getTask().getRange(),
                             /*processingExpected=*/true);
    }

    // Complete the range deletion execution.
    completionFuture.get(opCtx);
    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
}

TEST_F(RangeDeleterServiceTest, TermInitializationFutureThrowsWhenServiceDown) {
    auto rds = RangeDeleterService::get(opCtx);
    rds->onStepDown();

    ASSERT_THROWS_CODE(
        rds->getTermInitializationFuture(), DBException, ErrorCodes::NotWritablePrimary);
}

TEST_F(RangeDeleterServiceTest, ServiceUpFutureThrowsWhenServiceDown) {
    auto rds = RangeDeleterService::get(opCtx);
    rds->onStepDown();

    ASSERT_THROWS_CODE(rds->getServiceUpFuture(), DBException, ErrorCodes::NotWritablePrimary);
}

TEST_F(RangeDeleterServiceTest, ServiceUpFutureFulfilledOnStepdown) {
    auto rds = RangeDeleterService::get(opCtx);
    rds->onStepDown();
    const auto term = kStartingTerm + 1;
    rds->onStepUpBegin(opCtx, term);
    rds->registerRecoveryJob(term, RecoveryJob::kLegacyMigration);
    rds->onStepUpComplete(opCtx, term);

    auto future = rds->getServiceUpFuture();
    ASSERT(!future.isReady());

    rds->onStepDown();

    ASSERT_EQ(future.getNoThrow(opCtx).code(), ErrorCodes::PrimarySteppedDown);
}

TEST_F(RangeDeleterServiceTest, TermInitializationFutureFulfilledOnStepdown) {
    auto rds = RangeDeleterService::get(opCtx);
    rds->onStepDown();
    const auto term = kStartingTerm + 1;
    rds->onStepUpBegin(opCtx, term);

    auto future = rds->getTermInitializationFuture();
    ASSERT(!future.isReady());

    rds->onStepDown();

    ASSERT_EQ(future.getNoThrow(opCtx).code(), ErrorCodes::PrimarySteppedDown);
}

TEST_F(RangeDeleterServiceTest, TermInitializationReadyBeforeServiceUp) {
    auto rds = RangeDeleterService::get(opCtx);
    rds->onStepDown();
    const auto term = kStartingTerm + 1;
    rds->onStepUpBegin(opCtx, term);
    rds->registerRecoveryJob(term, RecoveryJob::kLegacyMigration);
    rds->onStepUpComplete(opCtx, term);

    auto termInitFuture = rds->getTermInitializationFuture();
    auto serviceUpFuture = rds->getServiceUpFuture();

    ASSERT_OK(termInitFuture.getNoThrow(opCtx));
    ASSERT(!serviceUpFuture.isReady());

    rds->notifyRecoveryJobComplete(term, RecoveryJob::kLegacyMigration);

    ASSERT_OK(serviceUpFuture.getNoThrow(opCtx));
}

TEST_F(RangeDeleterServiceTest, RegisterTaskSucceedsDuringRecoveryPhase) {
    auto rds = RangeDeleterService::get(opCtx);
    rds->onStepDown();
    const auto term = kStartingTerm + 1;
    rds->onStepUpBegin(opCtx, term);
    rds->registerRecoveryJob(term, RecoveryJob::kLegacyMigration);
    rds->onStepUpComplete(opCtx, term);

    ASSERT_OK(rds->getTermInitializationFuture().getNoThrow());
    ASSERT(!rds->getServiceUpFuture().isReady());

    auto task = createRangeDeletionTask(uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10));
    auto ignore = rds->registerTask(
        task, SemiFuture<void>::makeReady(), RangeDeleterService::TaskPending::kPending);

    rds->notifyRecoveryJobComplete(term, RecoveryJob::kLegacyMigration);
    ASSERT_OK(rds->getServiceUpFuture().getNoThrow(opCtx));

    ASSERT_EQ(1, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
}

TEST_F(RangeDeleterServiceTest, RangeDeleterThreadCountHonoredOnStepUp) {
    auto rds = RangeDeleterService::get(opCtx);
    rds->onStepDown();

    unittest::ServerParameterGuard threadCount{"rangeDeleterThreadsCount", 2};

    simulateStepup(opCtx, kStartingTerm + 1);

    ASSERT_EQUALS(2, rangeDeleterThreadsCount.load());

    // Register non-overlapping tasks
    // Task 0: [0, 10).
    auto task0 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10));
    auto completionFuture0 =
        registerAndCreatePersistentTask(opCtx, task0->getTask(), task0->getOngoingQueriesFuture());

    // Task 1: [20, 30) - does NOT overlap with task0.
    auto task1 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 20), BSON(kShardKey << 30));
    auto completionFuture1 =
        registerAndCreatePersistentTask(opCtx, task1->getTask(), task1->getOngoingQueriesFuture());

    ASSERT_EQ(2, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

    // Check that 2 tasks run concurrently.
    {
        FailPointEnableBlock hangBeforeDoingDeletionFp("hangBeforeDoingDeletion");
        task0->drainOngoingQueries();
        task1->drainOngoingQueries();

        hangBeforeDoingDeletionFp.wait(4);


        verifyProcessingFlag(opCtx, uuidCollA, task0->getTask().getRange(), true);
        verifyProcessingFlag(opCtx, uuidCollA, task1->getTask().getRange(), true);
    }

    completionFuture0.get(opCtx);
    completionFuture1.get(opCtx);

    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
}

TEST_F(RangeDeleterServiceTest, RegisterOverlappingTaskWaitsForOlderTask) {
    auto rds = RangeDeleterService::get(opCtx);
    for (const int workerCount : {1, 2}) {
        unittest::ServerParameterGuard threadCount{"rangeDeleterThreadsCount", workerCount};

        // Register task [0, 10) - this will be the "older" task.
        auto task0 = createRangeDeletionTaskWithOngoingQueries(
            uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10));
        auto completionFuture0 = registerAndCreatePersistentTask(
            opCtx, task0->getTask(), task0->getOngoingQueriesFuture());
        ASSERT_FALSE(completionFuture0.isReady());
        ASSERT_EQ(1, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

        // Register overlapping task [5, 15) - this should be allowed and wait for task0.
        auto task1 = createRangeDeletionTaskWithOngoingQueries(
            uuidCollA, BSON(kShardKey << 5), BSON(kShardKey << 15));
        auto completionFuture1 = registerAndCreatePersistentTask(
            opCtx, task1->getTask(), task1->getOngoingQueriesFuture());
        ASSERT_FALSE(completionFuture1.isReady());
        // Both tasks should be registered.
        ASSERT_EQ(2, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

        // Drain ongoing queries for task1 first - it should NOT complete yet because it's waiting
        // for the older overlapping task0 to complete.
        task1->drainOngoingQueries();
        ASSERT_FALSE(completionFuture1.isReady());

        // Now drain ongoing queries for task0 - this should allow task0 to complete.
        task0->drainOngoingQueries();
        completionFuture0.get(opCtx);

        // Now task1 should be able to complete (after task0 finished).
        completionFuture1.get(opCtx);
        ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
    }
}

TEST_F(RangeDeleterServiceTestWithMockClock,
       RegisterOverlappingTasksWithEqualDefaultRegistrationTimeDoesNotDeadlock) {
    auto rds = RangeDeleterService::get(opCtx);

    // Force stable UUID ordering so that, when registration times are equal, the first task will
    // wait on the second task.
    auto id0 = UUID::gen();
    auto id1 = UUID::gen();
    if (id1 < id0) {
        std::swap(id0, id1);
    }

    // Task0: [10, 30) and Task1: [5, 15) overlap. Do not provide an explicit registration timestamp
    // so that during registration, they compute a default time from the fastClock.
    auto rdt0 = createRangeDeletionTask(uuidCollA,
                                        BSON(RangeDeleterServiceTest::kShardKey << 10),
                                        BSON(RangeDeleterServiceTest::kShardKey << 30));
    auto rdt1 = createRangeDeletionTask(uuidCollA,
                                        BSON(RangeDeleterServiceTest::kShardKey << 5),
                                        BSON(RangeDeleterServiceTest::kShardKey << 15));

    rdt0.setId(id0);
    rdt1.setId(id1);

    auto completionFuture0 = rds->registerTask(
        rdt0, SemiFuture<void>::makeReady(), RangeDeleterService::TaskPending::kPending);

    // The fast clock auto-advances on every read; by rewinding it by 1ms here, we force the next
    // task's registration time to equal the prior task's registration time.
    fastClock()->advance(Milliseconds{-1});

    auto completionFuture1 = rds->registerTask(
        rdt1, SemiFuture<void>::makeReady(), RangeDeleterService::TaskPending::kPending);

    insertRangeDeletionTaskDocument(opCtx, rdt0);
    insertRangeDeletionTaskDocument(opCtx, rdt1);

    removePendingField(opCtx, rdt0.getId());
    removePendingField(opCtx, rdt1.getId());

    completionFuture0.get(opCtx);
    completionFuture1.get(opCtx);
}

TEST_F(RangeDeleterServiceTest, RegisterOverlappingTasksNoDeadlock) {
    auto rds = RangeDeleterService::get(opCtx);

    // Register multiple overlapping tasks that could potentially deadlock
    // Task 0: [0, 20).
    auto task0 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 20));
    auto completionFuture0 =
        registerAndCreatePersistentTask(opCtx, task0->getTask(), task0->getOngoingQueriesFuture());

    // Task 1: [10, 30) - overlaps with task0.
    auto task1 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 10), BSON(kShardKey << 30));
    auto completionFuture1 =
        registerAndCreatePersistentTask(opCtx, task1->getTask(), task1->getOngoingQueriesFuture());

    // Task 2: [5, 15) - overlaps with both task0 and task1.
    auto task2 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 5), BSON(kShardKey << 15));
    auto completionFuture2 =
        registerAndCreatePersistentTask(opCtx, task2->getTask(), task2->getOngoingQueriesFuture());

    ASSERT_EQ(3, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

    // Drain all ongoing queries - if there's a deadlock this would hang.
    task0->drainOngoingQueries();
    task1->drainOngoingQueries();
    task2->drainOngoingQueries();

    // All tasks should complete without deadlock.
    completionFuture0.get(opCtx);
    completionFuture1.get(opCtx);
    completionFuture2.get(opCtx);

    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
}

TEST_F(RangeDeleterServiceTest, NonOverlappingTasksRunConcurrently) {
    auto rds = RangeDeleterService::get(opCtx);

    // Register non-overlapping tasks
    // Task 0: [0, 10).
    auto task0 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10));
    auto completionFuture0 =
        registerAndCreatePersistentTask(opCtx, task0->getTask(), task0->getOngoingQueriesFuture());

    // Task 1: [20, 30) - does NOT overlap with task0.
    auto task1 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 20), BSON(kShardKey << 30));
    auto completionFuture1 =
        registerAndCreatePersistentTask(opCtx, task1->getTask(), task1->getOngoingQueriesFuture());

    ASSERT_EQ(2, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

    // Drain task1 first - it should complete independently without waiting for task0.
    task1->drainOngoingQueries();
    completionFuture1.get(opCtx);
    ASSERT_EQ(1, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

    // Task0 should still be running.
    ASSERT_FALSE(completionFuture0.isReady());

    // Now drain task0.
    task0->drainOngoingQueries();
    completionFuture0.get(opCtx);
    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
}

TEST_F(RangeDeleterServiceTest, RecoveryWithOverlappingTasksNoDeadlock) {
    auto rds = RangeDeleterService::get(opCtx);

    // Trigger step-down.
    rds->onStepDown();

    PersistentTaskStore<RangeDeletionTask> store(NamespaceString::kRangeDeletionNamespace);

    // Persist overlapping range deletion tasks to disk
    // Task 0: [0, 20) with earlier timestamp.
    auto task0 = createRangeDeletionTask(uuidCollA,
                                         BSON(kShardKey << 0),
                                         BSON(kShardKey << 20),
                                         CleanWhenEnum::kNow,
                                         /*pending=*/false);
    task0.setTimestamp(Timestamp(100, 1));
    store.add(opCtx, task0);

    // Task 1: [10, 30) with later timestamp - overlaps with task0.
    auto task1 = createRangeDeletionTask(uuidCollA,
                                         BSON(kShardKey << 10),
                                         BSON(kShardKey << 30),
                                         CleanWhenEnum::kNow,
                                         /*pending=*/false);
    task1.setTimestamp(Timestamp(200, 1));
    store.add(opCtx, task1);

    // Task 2: [5, 15) with latest timestamp - overlaps with both.
    auto task2 = createRangeDeletionTask(uuidCollA,
                                         BSON(kShardKey << 5),
                                         BSON(kShardKey << 15),
                                         CleanWhenEnum::kNow,
                                         /*pending=*/false);
    task2.setTimestamp(Timestamp(300, 1));
    store.add(opCtx, task2);

    // Verify tasks were persisted before step-up.
    ASSERT_EQ(3, store.count(opCtx, BSONObj{}));

    // Trigger step-up - this should recover all tasks and they should complete without deadlock.
    simulateStepup(opCtx, kStartingTerm + 1);

    // Wait for all tasks to complete - if there's a deadlock this would hang.
    auto overlappingFuture = rds->getOverlappingRangeDeletionsFuture(
        uuidCollA, ChunkRange(BSON(kShardKey << 0), BSON(kShardKey << 30)));
    overlappingFuture.get(opCtx);

    // Verify tasks completed (removed from in-memory tracker).
    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
}

TEST_F(RangeDeleterServiceTest, OverlappingTasksRegisteredDuringRecoveryWaitForStepUpComplete) {
    auto rds = RangeDeleterService::get(opCtx);

    // Trigger step-down.
    rds->onStepDown();

    PersistentTaskStore<RangeDeletionTask> store(NamespaceString::kRangeDeletionNamespace);

    // Persist overlapping tasks to disk - they will be registered during recovery.
    auto task0 = createRangeDeletionTask(uuidCollA,
                                         BSON(kShardKey << 0),
                                         BSON(kShardKey << 10),
                                         CleanWhenEnum::kNow,
                                         /*pending=*/false);
    task0.setTimestamp(Timestamp(100, 1));
    store.add(opCtx, task0);

    auto task1 = createRangeDeletionTask(uuidCollA,
                                         BSON(kShardKey << 5),
                                         BSON(kShardKey << 15),
                                         CleanWhenEnum::kNow,
                                         /*pending=*/false);
    task1.setTimestamp(Timestamp(200, 1));
    store.add(opCtx, task1);

    // Verify tasks were persisted before step-up.
    ASSERT_EQ(2, store.count(opCtx, BSONObj{}));

    // Trigger step-up - both tasks should be recovered and wait for step-up to complete
    // before checking for overlaps.
    simulateStepup(opCtx, kStartingTerm + 1);

    // Both tasks should complete without deadlock - step-up completion ensures
    // all recovery tasks are registered before overlap checks begin.
    auto overlappingFuture = rds->getOverlappingRangeDeletionsFuture(
        uuidCollA, ChunkRange(BSON(kShardKey << 0), BSON(kShardKey << 15)));
    overlappingFuture.get(opCtx);

    // Verify tasks completed (removed from in-memory tracker).
    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
}

TEST_F(RangeDeleterServiceTest, OverlappingTasksWithSameTimestampOneWaitsForOther) {
    auto rds = RangeDeleterService::get(opCtx);

    // Create two overlapping tasks with the SAME timestamp.
    auto sameTimestamp = Timestamp(100, 1);

    auto rdt0 = createRangeDeletionTask(uuidCollA,
                                        BSON(kShardKey << 0),
                                        BSON(kShardKey << 10),
                                        CleanWhenEnum::kNow,
                                        /*pending=*/true);
    rdt0.setTimestamp(sameTimestamp);
    auto task0 = std::make_shared<RangeDeletionWithOngoingQueries>(rdt0);

    auto rdt1 = createRangeDeletionTask(uuidCollA,
                                        BSON(kShardKey << 5),
                                        BSON(kShardKey << 15),
                                        CleanWhenEnum::kNow,
                                        /*pending=*/true);
    rdt1.setTimestamp(sameTimestamp);
    auto task1 = std::make_shared<RangeDeletionWithOngoingQueries>(rdt1);

    // Register both tasks as pending before starting either of them. Registering and starting task0
    // in one step would let it run its overlap check before task1 has been registered, so
    // it would find nothing to wait for and the overlap ordering under test would go unexercised.
    auto completionFuture0 = registerAndCreatePersistentTask(
        opCtx, task0->getTask(), task0->getOngoingQueriesFuture(), /*ready=*/false);
    auto completionFuture1 = registerAndCreatePersistentTask(
        opCtx, task1->getTask(), task1->getOngoingQueriesFuture(), /*ready=*/false);

    ASSERT_EQ(2, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

    // When timestamps are equal, the task with smaller UUID goes first (tie-breaker).
    // Determine which task should go first based on UUID comparison.
    bool task0GoesFirst = rdt0.getId() < rdt1.getId();
    auto& firstTask = task0GoesFirst ? task0 : task1;
    auto& secondTask = task0GoesFirst ? task1 : task0;
    auto& firstFuture = task0GoesFirst ? completionFuture0 : completionFuture1;
    auto& secondFuture = task0GoesFirst ? completionFuture1 : completionFuture0;

    // Start both tasks now that they are both registered.
    removePendingField(opCtx, rdt0.getId());
    removePendingField(opCtx, rdt1.getId());

    // Drain the SECOND task's ongoing queries first.
    // It should still be blocked waiting for the first task to complete.
    //
    // Draining only hands the task off to the service's executor, so sleep to give a task that is
    // not actually blocked the time to complete.
    secondTask->drainOngoingQueries();
    sleepmillis(100);
    ASSERT_FALSE(secondFuture.isReady());

    // Now drain the first task's ongoing queries - it should complete.
    firstTask->drainOngoingQueries();
    firstFuture.get(opCtx);

    // Now the second task should be unblocked and complete.
    secondFuture.get(opCtx);

    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
}

TEST_F(RangeDeleterServiceTest, OverlappingTaskWithNoTimestampGetsCurrentTime) {
    auto rds = RangeDeleterService::get(opCtx);

    // Register task0 first - it will get an auto-generated timestamp.
    auto task0 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10));
    auto completionFuture0 =
        registerAndCreatePersistentTask(opCtx, task0->getTask(), task0->getOngoingQueriesFuture());
    ASSERT_FALSE(completionFuture0.isReady());

    // Small delay to ensure task1 gets a later timestamp.
    sleepmillis(10);

    // Register task1 - it should also get an auto-generated timestamp (later than task0).
    auto task1 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 5), BSON(kShardKey << 15));
    auto completionFuture1 =
        registerAndCreatePersistentTask(opCtx, task1->getTask(), task1->getOngoingQueriesFuture());
    ASSERT_FALSE(completionFuture1.isReady());

    ASSERT_EQ(2, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

    // Drain task1 first - it should wait for task0 since task0 is older.
    task1->drainOngoingQueries();
    ASSERT_FALSE(completionFuture1.isReady());

    // Drain task0 - now both can complete.
    task0->drainOngoingQueries();
    completionFuture0.get(opCtx);
    completionFuture1.get(opCtx);

    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
}

TEST_F(RangeDeleterServiceTest, MultipleWorkersWorkOnNonOverlappingTasksOnTheSameCollection) {
    auto rds = RangeDeleterService::get(opCtx);

    // Register non-overlapping tasks
    // Task 0: [0, 10).
    auto task0 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10));
    auto completionFuture0 =
        registerAndCreatePersistentTask(opCtx, task0->getTask(), task0->getOngoingQueriesFuture());

    // Task 1: [20, 30) - does NOT overlap with task0.
    auto task1 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 20), BSON(kShardKey << 30));
    auto completionFuture1 =
        registerAndCreatePersistentTask(opCtx, task1->getTask(), task1->getOngoingQueriesFuture());

    ASSERT_EQ(2, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

    {
        FailPointEnableBlock hangBeforeDoingDeletionFp("hangBeforeDoingDeletion");
        task0->drainOngoingQueries();
        hangBeforeDoingDeletionFp.wait(2);

        task1->drainOngoingQueries();

        // Change the number of worker threads to 2.
        unittest::ServerParameterGuard threadCount{"rangeDeleterThreadsCount", 2};

        hangBeforeDoingDeletionFp.wait(4);


        verifyProcessingFlag(opCtx, uuidCollA, task0->getTask().getRange(), true);
        verifyProcessingFlag(opCtx, uuidCollA, task1->getTask().getRange(), true);
    }

    completionFuture0.get(opCtx);
    completionFuture1.get(opCtx);

    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
}

TEST_F(RangeDeleterServiceTest, MultipleWorkersWorkOnNonOverlappingTasksOnDifferentCollections) {
    auto rds = RangeDeleterService::get(opCtx);

    // Register non-overlapping tasks
    // Task 0: [0, 10).
    auto task0 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10));
    auto completionFuture0 =
        registerAndCreatePersistentTask(opCtx, task0->getTask(), task0->getOngoingQueriesFuture());

    // Task 1: [20, 30) - does NOT overlap with task0.
    auto task1 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollB, BSON(kShardKey << 20), BSON(kShardKey << 30));
    auto completionFuture1 =
        registerAndCreatePersistentTask(opCtx, task1->getTask(), task1->getOngoingQueriesFuture());

    ASSERT_EQ(1, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
    ASSERT_EQ(1, rds->getNumRangeDeletionTasksForCollection(uuidCollB));

    {
        FailPointEnableBlock hangBeforeDoingDeletionFp("hangBeforeDoingDeletion");
        task0->drainOngoingQueries();
        hangBeforeDoingDeletionFp.wait(2);

        task1->drainOngoingQueries();

        // Change the number of worker threads to 2.
        unittest::ServerParameterGuard threadCount{"rangeDeleterThreadsCount", 2};

        hangBeforeDoingDeletionFp.wait(4);


        verifyProcessingFlag(opCtx, uuidCollA, task0->getTask().getRange(), true);
        verifyProcessingFlag(opCtx, uuidCollB, task1->getTask().getRange(), true);
    }

    completionFuture0.get(opCtx);
    completionFuture1.get(opCtx);

    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollB));
}

TEST_F(RangeDeleterServiceTest, RangeDeletionConcurrencyDoesNotExceedConfiguredLimit) {
    auto rds = RangeDeleterService::get(opCtx);

    // Set the number of worker threads to 2.
    unittest::ServerParameterGuard threadCount{"rangeDeleterThreadsCount", 2};

    // Register non-overlapping tasks
    // Task 0: [0, 10).
    auto task0 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10));
    auto completionFuture0 =
        registerAndCreatePersistentTask(opCtx, task0->getTask(), task0->getOngoingQueriesFuture());

    // Task 1: [20, 30) - does NOT overlap with task0.
    auto task1 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 20), BSON(kShardKey << 30));
    auto completionFuture1 =
        registerAndCreatePersistentTask(opCtx, task1->getTask(), task1->getOngoingQueriesFuture());

    // Task 2: [40, 50) - does NOT overlap with any other task.
    auto task2 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 40), BSON(kShardKey << 50));
    auto completionFuture2 =
        registerAndCreatePersistentTask(opCtx, task2->getTask(), task2->getOngoingQueriesFuture());

    ASSERT_EQ(3, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

    {
        FailPointEnableBlock hangBeforeDoingDeletionFp("hangBeforeDoingDeletion");
        // Drain the 2 tasks and hang before deletion.
        task0->drainOngoingQueries();
        task1->drainOngoingQueries();

        hangBeforeDoingDeletionFp.wait(4);

        verifyProcessingFlag(opCtx, uuidCollA, task0->getTask().getRange(), true);
        verifyProcessingFlag(opCtx, uuidCollA, task1->getTask().getRange(), true);

        FailPointEnableBlock rangeDeleterWaitingForWorkerCapacityFp(
            "rangeDeleterWaitingForWorkerCapacity");
        // Drain the third task.
        task2->drainOngoingQueries();
        // Check that the dispatcher is waiting for worker to be available.
        rangeDeleterWaitingForWorkerCapacityFp.wait();
        verifyProcessingFlag(opCtx, uuidCollA, task2->getTask().getRange(), false);
    }

    completionFuture0.get(opCtx);
    completionFuture1.get(opCtx);
    completionFuture2.get(opCtx);

    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
}

TEST_F(RangeDeleterServiceTest, ReadyQueueSizeCountsAllTasksWaitingForWorkerCapacity) {
    auto rds = RangeDeleterService::get(opCtx);

    // With a single worker, only one task can be processed at a time.
    unittest::ServerParameterGuard threadCount{"rangeDeleterThreadsCount", 1};

    // Register non-overlapping tasks.
    // Task 0: [0, 10).
    auto task0 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10));
    auto completionFuture0 =
        registerAndCreatePersistentTask(opCtx, task0->getTask(), task0->getOngoingQueriesFuture());

    // Task 1: [20, 30) - does NOT overlap with task0.
    auto task1 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 20), BSON(kShardKey << 30));
    auto completionFuture1 =
        registerAndCreatePersistentTask(opCtx, task1->getTask(), task1->getOngoingQueriesFuture());

    // Task 2: [40, 50) - does NOT overlap with any other task.
    auto task2 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 40), BSON(kShardKey << 50));
    auto completionFuture2 =
        registerAndCreatePersistentTask(opCtx, task2->getTask(), task2->getOngoingQueriesFuture());

    ASSERT_EQ(3, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
    // No task has drained its ongoing queries yet, so none is ready.
    ASSERT_EQ(0, getReadyQueueSizeFromServerStatus(opCtx));

    {
        FailPointEnableBlock hangBeforeDoingDeletionFp("hangBeforeDoingDeletion");
        // The only worker takes task 0 and hangs before deleting.
        task0->drainOngoingQueries();
        hangBeforeDoingDeletionFp.wait(2);
        ASSERT_EQ(0, getReadyQueueSizeFromServerStatus(opCtx));

        // Tasks 1 and 2 become ready while the only worker is busy, so both stay queued.
        task1->drainOngoingQueries();
        task2->drainOngoingQueries();

        const auto deadline = Date_t::now() + Seconds(30);
        while (getReadyQueueSizeFromServerStatus(opCtx) != 2 && Date_t::now() < deadline) {
            sleepmillis(10);
        }
        ASSERT_EQ(2, getReadyQueueSizeFromServerStatus(opCtx));
    }

    completionFuture0.get(opCtx);
    completionFuture1.get(opCtx);
    completionFuture2.get(opCtx);

    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
    ASSERT_EQ(0, getReadyQueueSizeFromServerStatus(opCtx));
}

TEST_F(RangeDeleterServiceTest,
       IncreasingTheRangeDeleterThreadCountCorrectlyAdjustsConcurrencyCap) {
    auto rds = RangeDeleterService::get(opCtx);

    // Set the number of worker threads to 2.
    unittest::ServerParameterGuard threadCount{"rangeDeleterThreadsCount", 2};

    // Register non-overlapping tasks.
    // Task 0: [0, 10).
    auto task0 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10));
    auto completionFuture0 =
        registerAndCreatePersistentTask(opCtx, task0->getTask(), task0->getOngoingQueriesFuture());

    // Task 1: [20, 30) - does NOT overlap with task0.
    auto task1 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 20), BSON(kShardKey << 30));
    auto completionFuture1 =
        registerAndCreatePersistentTask(opCtx, task1->getTask(), task1->getOngoingQueriesFuture());

    // Task 2: [40, 50) - does NOT overlap with any other task.
    auto task2 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 40), BSON(kShardKey << 50));
    auto completionFuture2 =
        registerAndCreatePersistentTask(opCtx, task2->getTask(), task2->getOngoingQueriesFuture());

    ASSERT_EQ(3, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

    {
        FailPointEnableBlock hangBeforeDoingDeletionFp("hangBeforeDoingDeletion");
        // Drain the 2 tasks and hang before deletion.
        task0->drainOngoingQueries();
        task1->drainOngoingQueries();

        hangBeforeDoingDeletionFp.wait(4);

        verifyProcessingFlag(opCtx, uuidCollA, task0->getTask().getRange(), true);
        verifyProcessingFlag(opCtx, uuidCollA, task1->getTask().getRange(), true);

        FailPointEnableBlock rangeDeleterWaitingForWorkerCapacityFp(
            "rangeDeleterWaitingForWorkerCapacity");
        // Drain the third task.
        task2->drainOngoingQueries();
        // Check that the dispatcher is waiting for worker to be available.
        rangeDeleterWaitingForWorkerCapacityFp.wait();
        verifyProcessingFlag(opCtx, uuidCollA, task2->getTask().getRange(), false);

        // Change the number of worker threads to 3.
        unittest::ServerParameterGuard threadCount{"rangeDeleterThreadsCount", 3};

        hangBeforeDoingDeletionFp.wait(6);
        verifyProcessingFlag(opCtx, uuidCollA, task2->getTask().getRange(), true);
    }

    completionFuture0.get(opCtx);
    completionFuture1.get(opCtx);
    completionFuture2.get(opCtx);

    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
}

TEST_F(RangeDeleterServiceTest,
       DecreasingTheRangeDeleterThreadCountCorrectlyAdjustsConcurrencyCap) {
    auto rds = RangeDeleterService::get(opCtx);

    // Set the number of worker threads to 2.
    unittest::ServerParameterGuard threadCount{"rangeDeleterThreadsCount", 2};

    // Register non-overlapping tasks.
    // Task 0: [0, 10).
    auto task0 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10));
    auto completionFuture0 =
        registerAndCreatePersistentTask(opCtx, task0->getTask(), task0->getOngoingQueriesFuture());

    // Task 1: [20, 30) - does NOT overlap with task0.
    auto task1 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 20), BSON(kShardKey << 30));
    auto completionFuture1 =
        registerAndCreatePersistentTask(opCtx, task1->getTask(), task1->getOngoingQueriesFuture());

    ASSERT_EQ(2, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

    {
        FailPointEnableBlock hangBeforeDoingDeletionFp("hangBeforeDoingDeletion");
        // Drain the one of the tasks and hang before deletion.
        task0->drainOngoingQueries();

        hangBeforeDoingDeletionFp.wait(2);

        verifyProcessingFlag(opCtx, uuidCollA, task0->getTask().getRange(), true);

        // Change the number of worker threads to 1.
        unittest::ServerParameterGuard threadCount{"rangeDeleterThreadsCount", 1};
        ASSERT_EQ(1, getMaxThreadsFromServerStatus(opCtx));

        FailPointEnableBlock rangeDeleterWaitingForWorkerCapacityFp(
            "rangeDeleterWaitingForWorkerCapacity");
        task1->drainOngoingQueries();
        // Check that the dispatcher is waiting for worker to be available.
        rangeDeleterWaitingForWorkerCapacityFp.wait();
        verifyProcessingFlag(opCtx, uuidCollA, task1->getTask().getRange(), false);
    }

    completionFuture0.get(opCtx);
    completionFuture1.get(opCtx);

    ASSERT_EQ(0, rds->getNumRangeDeletionTasksForCollection(uuidCollA));
}

TEST_F(RangeDeleterServiceTest, StepDownKillsAllWorkers) {
    auto rds = RangeDeleterService::get(opCtx);

    // Set the number of worker threads to 2.
    unittest::ServerParameterGuard threadCount{"rangeDeleterThreadsCount", 2};

    // Register non-overlapping tasks.
    // Task 0: [0, 10).
    auto task0 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10));
    auto completionFuture0 =
        registerAndCreatePersistentTask(opCtx, task0->getTask(), task0->getOngoingQueriesFuture());

    // Task 1: [20, 30) - does NOT overlap with task0.
    auto task1 = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 20), BSON(kShardKey << 30));
    auto completionFuture1 =
        registerAndCreatePersistentTask(opCtx, task1->getTask(), task1->getOngoingQueriesFuture());

    ASSERT_EQ(2, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

    {
        FailPointEnableBlock hangBeforeDoingDeletionFp("hangBeforeDoingDeletion");
        task0->drainOngoingQueries();
        task1->drainOngoingQueries();

        hangBeforeDoingDeletionFp.wait(4);

        verifyProcessingFlag(opCtx, uuidCollA, task0->getTask().getRange(), true);
        verifyProcessingFlag(opCtx, uuidCollA, task1->getTask().getRange(), true);

        // Both deletions are in progress. Check that onStepDown makes both threads return from the
        // deletion.
        ASSERT_EQ(2, ShardingStatistics::get(opCtx).rangeDeleterRunningWorkers.load());
        rds->onStepDown();
        const auto deadline = Date_t::now() + Seconds(30);
        while (ShardingStatistics::get(opCtx).rangeDeleterRunningWorkers.load() != 0 &&
               Date_t::now() < deadline) {
            sleepmillis(10);
        }
        ASSERT_EQ(0, ShardingStatistics::get(opCtx).rangeDeleterRunningWorkers.load());
    }

    ASSERT_THROWS_CODE(completionFuture0.get(opCtx), DBException, ErrorCodes::Interrupted);
    ASSERT_THROWS_CODE(completionFuture1.get(opCtx), DBException, ErrorCodes::Interrupted);
}

TEST_F(RangeDeleterServiceTest, StepDownKillsWorkerThatAdoptsContextAfterInterrupt) {
    auto rds = RangeDeleterService::get(opCtx);

    unittest::ServerParameterGuard threadCount{"rangeDeleterThreadsCount", 1};

    auto task = createRangeDeletionTaskWithOngoingQueries(
        uuidCollA, BSON(kShardKey << 0), BSON(kShardKey << 10));
    auto completionFuture =
        registerAndCreatePersistentTask(opCtx, task->getTask(), task->getOngoingQueriesFuture());

    ASSERT_EQ(1, rds->getNumRangeDeletionTasksForCollection(uuidCollA));

    {
        // Kept enabled so a worker that misses the manual kill blocks in the deletion instead of
        // finishing.
        FailPointEnableBlock hangBeforeDoingDeletionFp("hangBeforeDoingDeletion");
        {
            FailPointEnableBlock hangBeforeAdoptionFp("hangBeforeAdoptingRangeDeletionOpCtx");
            task->drainOngoingQueries();

            // The worker has taken the task but has not created its operation context yet.
            hangBeforeAdoptionFp.wait();
            ASSERT_EQ(1, ShardingStatistics::get(opCtx).rangeDeleterRunningWorkers.load());

            rds->onStepDown();
        }

        // interrupt() has already returned. The worker now adopts a context the group did not
        // kill, and must stop without reaching the deletion.
        const auto deadline = Date_t::now() + Seconds(30);
        while (ShardingStatistics::get(opCtx).rangeDeleterRunningWorkers.load() != 0 &&
               Date_t::now() < deadline) {
            sleepmillis(10);
        }
        ASSERT_EQ(0, ShardingStatistics::get(opCtx).rangeDeleterRunningWorkers.load());
        ASSERT_EQ(hangBeforeDoingDeletionFp.wait(0), 0);
    }

    ASSERT_THROWS_CODE(completionFuture.get(opCtx), DBException, ErrorCodes::Interrupted);
}
}  // namespace mongo
