// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/replicated_fast_count/replicated_fast_count_metrics.h"

#include "mongo/db/replicated_fast_count/replicated_fast_count_init.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_manager.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_op_observer.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_streaming_oplog_delta_accumulator.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_test_helpers.h"
#include "mongo/db/replicated_fast_count/size_count_store.h"
#include "mongo/db/replicated_fast_count/size_count_timestamp_store.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/idl/server_parameter_test_util.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/observable_mutex_registry.h"
#include "mongo/util/time_support.h"

#include <string_view>

namespace mongo::replicated_fast_count {
namespace {

using otel::metrics::MetricNames;
using otel::metrics::OtelMetricsCapturer;

TEST(ReplicatedFastCountMetricsTest, MetricsInitialization) {
    otel::metrics::OtelMetricsCapturer capturer;

    for (const auto& gaugeName : {
             MetricNames::kReplicatedFastCountOplogLagSecs,
             MetricNames::kReplicatedFastCountTailerIsRunning,
             MetricNames::kReplicatedFastCountFlusherIsRunning,
             MetricNames::kReplicatedFastCountValidationPendingIntervals,
             MetricNames::kReplicatedFastCountValidationIntervalLagSecs,
         }) {
        EXPECT_EQ(capturer.readInt64Gauge(gaugeName), 0);
    }

    for (const auto& counterName : {
             MetricNames::kReplicatedFastCountFlushSuccessCount,
             MetricNames::kReplicatedFastCountFlushFailureCount,
             MetricNames::kReplicatedFastCountFlushTimeMsTotal,
             MetricNames::kReplicatedFastCountFlushedDocsTotal,
             MetricNames::kReplicatedFastCountInsertCount,
             MetricNames::kReplicatedFastCountUpdateCount,
             MetricNames::kReplicatedFastCountTailerFailureCount,
             MetricNames::kReplicatedFastCountFlushRetriedCount,
             MetricNames::kReplicatedFastCountTailerRetriedScanCount,
             MetricNames::kReplicatedFastCountWatermarksWritten,
             MetricNames::kReplicatedFastCountTailerWatermarksSeen,
             MetricNames::kReplicatedFastCountWatermarkAwaitTimeMsTotal,
             MetricNames::kReplicatedFastCountValidationSuccessCount,
             MetricNames::kReplicatedFastCountValidationFailureCount,
             MetricNames::kReplicatedFastCountWatermarksRecorded,
             MetricNames::kReplicatedFastCountWatermarksEvicted,
             MetricNames::kReplicatedFastCountCheckpointsSkipped,
             MetricNames::kReplicatedFastCountValidatorCallCount,
             MetricNames::kReplicatedFastCountValidatorTimeMsTotal,
         }) {
        EXPECT_EQ(capturer.readInt64Counter(counterName), 0);
    }
}

TEST(ReplicatedFastCountMetricsTest, FlushSuccessCounterIncrementsViaRecordFlush) {
    OtelMetricsCapturer capturer;
    const CheckpointWriteCounts writeCounts{
        .entryWriteCount = 1, .insertCount = 0, .updateCount = 0};
    recordFlush(Milliseconds{0}, writeCounts);
    recordFlush(Milliseconds{0}, writeCounts);

    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountFlushSuccessCount), 2);
}

TEST(ReplicatedFastCountMetricsTest, FlushFailureCounterIncrement) {
    OtelMetricsCapturer capturer;

    incrementFlushFailureCount();
    incrementFlushFailureCount();

    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountFlushFailureCount), 2);
}

TEST(ReplicatedFastCountMetricsTest, InsertAndUpdateCountersIncrement) {
    OtelMetricsCapturer capturer;

    incrementInsertCount();
    incrementInsertCount();

    incrementUpdateCount();
    incrementUpdateCount();

    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountInsertCount), 2);
    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountUpdateCount), 2);
}

TEST(ReplicatedFastCountMetricsTest, TailerIsRunningGaugeClearedBySetTailerIsRunning) {
    OtelMetricsCapturer capturer;
    setTailerIsRunning(false);

    EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountTailerIsRunning), 0);

    setTailerIsRunning(true);

    EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountTailerIsRunning), 1);

    setTailerIsRunning(false);

    EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountTailerIsRunning), 0);
}

TEST(ReplicatedFastCountMetricsTest, FlusherIsRunningGaugeClearedBySetFlusherIsRunning) {
    OtelMetricsCapturer capturer;
    setFlusherIsRunning(false);

    EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountFlusherIsRunning), 0);

    setFlusherIsRunning(true);

    EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountFlusherIsRunning), 1);

    setFlusherIsRunning(false);

    EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountFlusherIsRunning), 0);
}

TEST(ReplicatedFastCountMetricsTest, TailerExceptionCounterIncrement) {
    OtelMetricsCapturer capturer;

    incrementTailerFailureCount();
    incrementTailerFailureCount();
    incrementTailerFailureCount();

    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountTailerFailureCount), 3);
}

TEST(ReplicatedFastCountMetricsTest, RetriedFlushCounterIncrement) {
    OtelMetricsCapturer capturer;

    incrementRetriedFlushCount();
    incrementRetriedFlushCount();
    incrementRetriedFlushCount();

    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountFlushRetriedCount), 3);
}

TEST(ReplicatedFastCountMetricsTest, RetriedTailerScanCounterIncrement) {
    OtelMetricsCapturer capturer;

    incrementRetriedTailerScanCount();
    incrementRetriedTailerScanCount();

    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountTailerRetriedScanCount),
              2);
}

TEST(ReplicatedFastCountMetricsTest, WatermarkCountersIncrement) {
    OtelMetricsCapturer capturer;

    incrementWatermarksWrittenCount();
    incrementWatermarksWrittenCount();
    incrementWatermarksWrittenCount();
    incrementTailerWatermarksSeenCount();
    incrementTailerWatermarksSeenCount();

    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountWatermarksWritten), 3);
    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountTailerWatermarksSeen), 2);
}

TEST(ReplicatedFastCountMetricsTest, ValidatorWatermarkCountersIncrement) {
    OtelMetricsCapturer capturer;

    incrementWatermarksRecordedCount();
    incrementWatermarksRecordedCount();
    incrementWatermarksRecordedCount();
    incrementWatermarksEvictedCount(1);
    incrementCheckpointsSkippedCount(1);
    incrementCheckpointsSkippedCount(4);

    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountCheckpointsSkipped), 5);
    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountWatermarksRecorded), 3);
    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountWatermarksEvicted), 1);
}

TEST(ReplicatedFastCountMetricsTest, WatermarkAwaitTimeTotalAccumulates) {
    OtelMetricsCapturer capturer;

    recordWatermarkAwaitTime(Milliseconds(5));
    recordWatermarkAwaitTime(Milliseconds(7));

    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountWatermarkAwaitTimeMsTotal),
              12);
}

TEST(ReplicatedFastCountMetricsTest, ValidatorCallMetricsAccumulate) {
    OtelMetricsCapturer capturer;

    recordValidatorCall(Milliseconds(5));
    recordValidatorCall(Milliseconds(7));

    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountValidatorCallCount), 2);
    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountValidatorTimeMsTotal), 12);
}

TEST(ReplicatedFastCountMetricsTest, FlushedDocsTotalUpdatedAfterFlushes) {
    OtelMetricsCapturer capturer;
    recordFlush(Milliseconds{0},
                CheckpointWriteCounts{.entryWriteCount = 3, .insertCount = 0, .updateCount = 0});
    recordFlush(Milliseconds{0},
                CheckpointWriteCounts{.entryWriteCount = 7, .insertCount = 0, .updateCount = 0});
    recordFlush(Milliseconds{0},
                CheckpointWriteCounts{.entryWriteCount = 1, .insertCount = 0, .updateCount = 0});

    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountFlushedDocsTotal), 11);
}

TEST(ReplicatedFastCountMetricsTest, InsertAndUpdateCountersRecordedViaRecordFlush) {
    OtelMetricsCapturer capturer;

    recordFlush(Milliseconds{0},
                CheckpointWriteCounts{.entryWriteCount = 3, .insertCount = 1, .updateCount = 2});
    recordFlush(Milliseconds{0},
                CheckpointWriteCounts{.entryWriteCount = 2, .insertCount = 2, .updateCount = 0});

    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountInsertCount), 3);
    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountUpdateCount), 2);
}

class ReplicatedFastCountManagerMetricsTest : public CatalogTestFixture {
public:
    Options makeServiceContextOptions() override {
        return CatalogTestFixture::makeServiceContextOptions().setPersistenceProvider(
            std::make_unique<test_helpers::ReplicatedFastCountTestPersistenceProvider>());
    }

protected:
    void setUp() override {
        CatalogTestFixture::setUp();
        _fastCountManager =
            &ReplicatedFastCountManager::get(operationContext()->getServiceContext());
        _fastCountManager->disablePeriodicWrites_ForTest();
        setUpReplicatedFastCount(operationContext());
    }

    void tearDown() override {
        _fastCountManager = nullptr;
        CatalogTestFixture::tearDown();
    }

    ReplicatedFastCountManager* _fastCountManager;
    OtelMetricsCapturer _capturer;
};

TEST(ReplicatedFastCountMetricsTest, CheckpointOplogEntriesProcessedCounterIncrements) {
    OtelMetricsCapturer capturer;

    recordCheckpointOplogEntryProcessed();
    recordCheckpointOplogEntryProcessed();
    recordCheckpointOplogEntryProcessed();

    EXPECT_EQ(
        capturer.readInt64Counter(MetricNames::kReplicatedFastCountCheckpointOplogEntriesProcessed),
        3);
}

TEST(ReplicatedFastCountMetricsTest, CheckpointOplogEntriesSkippedCounterIncrements) {
    OtelMetricsCapturer capturer;

    recordCheckpointOplogEntrySkipped();
    recordCheckpointOplogEntrySkipped();

    EXPECT_EQ(
        capturer.readInt64Counter(MetricNames::kReplicatedFastCountCheckpointOplogEntriesSkipped),
        2);
}

TEST(ReplicatedFastCountMetricsTest, CheckpointSizeCountEntriesProcessedCounterIncrements) {
    OtelMetricsCapturer capturer;

    recordCheckpointSizeCountEntryProcessed();
    recordCheckpointSizeCountEntryProcessed();
    recordCheckpointSizeCountEntryProcessed();
    recordCheckpointSizeCountEntryProcessed();

    EXPECT_EQ(capturer.readInt64Counter(
                  MetricNames::kReplicatedFastCountCheckpointSizeCountEntriesProcessed),
              4);
}

TEST(ReplicatedFastCountMetricsTest, CheckpointCountersInitializedToZero) {
    OtelMetricsCapturer capturer;

    EXPECT_EQ(
        capturer.readInt64Counter(MetricNames::kReplicatedFastCountCheckpointOplogEntriesProcessed),
        0);
    EXPECT_EQ(
        capturer.readInt64Counter(MetricNames::kReplicatedFastCountCheckpointOplogEntriesSkipped),
        0);
    EXPECT_EQ(capturer.readInt64Counter(
                  MetricNames::kReplicatedFastCountCheckpointSizeCountEntriesProcessed),
              0);
}

TEST(ReplicatedFastCountMetricsTest, OplogLagSecsStaysZeroWhenCheckpointNeverAdvances) {
    OtelMetricsCapturer capturer;
    resetOplogLagState_ForTest();

    // With fastcount disabled, the AppliedOpTime observer still fires (it's registered
    // unconditionally), but no writes ever land on `config.fast_count_metadata_store_timestamps`,
    // so `recordCheckpointAdvanced` never runs. The gauge must stay at 0 regardless of how many
    // applied opTimes flow through.
    recordAppliedOpTime(Timestamp{1000, 1});
    recordAppliedOpTime(Timestamp{2000, 5});
    recordAppliedOpTime(Timestamp{3000, 17});

    EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountOplogLagSecs), 0);
}

TEST(ReplicatedFastCountMetricsTest, OplogLagSecsGoesNegativeWhenCheckpointAheadOfApplied) {
    OtelMetricsCapturer capturer;
    resetOplogLagState_ForTest();

    // The OpTimeObserver dispatcher is async, so the observed applied opTime (lastAppliedSecs)
    // can transiently lag a just-recorded checkpoint timestamp. The gauge reflects the raw
    // (negative) difference rather than clamping. A sustained negative value signals a real bug
    // (e.g., the AppliedOpTime observer not being registered) rather than the brief dispatcher
    // window, so it's worth surfacing.
    recordAppliedOpTime(Timestamp{100, 1});
    recordCheckpointAdvanced(Timestamp{150, 1});

    EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountOplogLagSecs), -50);
}

TEST(ReplicatedFastCountMetricsTest, OplogLagSecsComputesAppliedMinusCheckpoint) {
    OtelMetricsCapturer capturer;

    recordCheckpointAdvanced(Timestamp{100, 1});
    recordAppliedOpTime(Timestamp{130, 5});

    EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountOplogLagSecs), 30);
}

TEST(ReplicatedFastCountMetricsTest, OplogLagSecsUpdatesOnNewAppliedOpTime) {
    OtelMetricsCapturer capturer;

    recordCheckpointAdvanced(Timestamp{100, 1});
    recordAppliedOpTime(Timestamp{110, 1});
    EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountOplogLagSecs), 10);

    recordAppliedOpTime(Timestamp{145, 1});
    EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountOplogLagSecs), 45);
}

TEST(ReplicatedFastCountMetricsTest, OplogLagSecsUpdatesOnNewCheckpoint) {
    OtelMetricsCapturer capturer;

    recordAppliedOpTime(Timestamp{200, 1});
    recordCheckpointAdvanced(Timestamp{100, 1});
    EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountOplogLagSecs), 100);

    // A new checkpoint catches up; lag shrinks.
    recordCheckpointAdvanced(Timestamp{190, 1});
    EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountOplogLagSecs), 10);
}

// Exercises counters emitted while scanning the oplog with checkpoint semantics.
class CheckpointScanMetricsTest : public CatalogTestFixture {
public:
    Options makeServiceContextOptions() override {
        return CatalogTestFixture::makeServiceContextOptions().setPersistenceProvider(
            std::make_unique<test_helpers::ReplicatedFastCountTestPersistenceProvider>());
    }

protected:
    void setUp() override {
        CatalogTestFixture::setUp();
        opCtx = operationContext();
    }

    void scan(Timestamp startAfter = Timestamp::min()) {
        const auto oplog = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest::fromOpCtx(
                opCtx, NamespaceString::kRsOplogNamespace, AcquisitionPrerequisites::kRead),
            MODE_IS);
        invariant(oplog.exists());
        auto cursor = oplog.getCollectionPtr()->getRecordStore()->getCursor(
            opCtx, *shard_role_details::getRecoveryUnit(opCtx));
        aggregateReplicatedMetadataDeltasInOplog(
            *cursor, startAfter, oplog.uuid(), /*isCheckpoint=*/true);
    }

    OperationContext* opCtx;
    OtelMetricsCapturer capturer;
};

TEST_F(CheckpointScanMetricsTest, ProcessedAndSizeCountFireForUserEntries) {
    const test_helpers::NsAndUUID collA{
        .nss = NamespaceString::createNamespaceString_forTest("db", "collA"), .uuid = UUID::gen()};

    test_helpers::writeToOplog(
        opCtx,
        test_helpers::makeOplogEntry(
            Timestamp{1, 1}, collA, repl::OpTypeEnum::kInsert, /*sizeDelta=*/10));
    test_helpers::writeToOplog(
        opCtx,
        test_helpers::makeOplogEntry(
            Timestamp{1, 2}, collA, repl::OpTypeEnum::kInsert, /*sizeDelta=*/20));

    scan();

    EXPECT_EQ(
        capturer.readInt64Counter(MetricNames::kReplicatedFastCountCheckpointOplogEntriesProcessed),
        2);
    EXPECT_EQ(
        capturer.readInt64Counter(MetricNames::kReplicatedFastCountCheckpointOplogEntriesSkipped),
        0);
    EXPECT_EQ(capturer.readInt64Counter(
                  MetricNames::kReplicatedFastCountCheckpointSizeCountEntriesProcessed),
              2);
}

TEST_F(CheckpointScanMetricsTest, SkippedFiresForFastCountInternalEntries) {
    const test_helpers::NsAndUUID collA{
        .nss = NamespaceString::createNamespaceString_forTest("db", "collA"), .uuid = UUID::gen()};

    // Write one user entry so the checkpoint has something to anchor on.
    test_helpers::writeToOplog(
        opCtx,
        test_helpers::makeOplogEntry(
            Timestamp{1, 1}, collA, repl::OpTypeEnum::kInsert, /*sizeDelta=*/10));

    scan();

    // Now write an applyOps that only touches the internal fast count containers. This entry
    // should be counted as skipped, not processed.
    BSONArrayBuilder innerOps;
    innerOps.append(BSON("op" << "cu"
                              << "container" << ident::kFastCountMetadataStore << "o"
                              << BSON("k" << 1)));
    const repl::OplogEntry internalEntry = repl::DurableOplogEntry{repl::DurableOplogEntryParams{
        .opTime = repl::OpTime(Timestamp{1, 2}, 1),
        .opType = repl::OpTypeEnum::kCommand,
        .nss = NamespaceString::createNamespaceString_forTest("admin", "$cmd"),
        .oField = BSON("applyOps" << innerOps.arr()),
        .wallClockTime = Date_t::now(),
    }};
    test_helpers::writeToOplog(opCtx, internalEntry);

    // Only scan the new entry; checkpoint persistence is not needed for scan counters.
    scan(Timestamp(1, 1));

    // The internal applyOps entry must have been skipped (not processed).
    EXPECT_EQ(
        capturer.readInt64Counter(MetricNames::kReplicatedFastCountCheckpointOplogEntriesSkipped),
        1);
    EXPECT_EQ(
        capturer.readInt64Counter(MetricNames::kReplicatedFastCountCheckpointOplogEntriesProcessed),
        1);
    EXPECT_EQ(capturer.readInt64Counter(
                  MetricNames::kReplicatedFastCountCheckpointSizeCountEntriesProcessed),
              1);
}

TEST_F(CheckpointScanMetricsTest, NoCountersFireWhenOplogIsEmpty) {
    scan();

    EXPECT_EQ(
        capturer.readInt64Counter(MetricNames::kReplicatedFastCountCheckpointOplogEntriesProcessed),
        0);
    EXPECT_EQ(
        capturer.readInt64Counter(MetricNames::kReplicatedFastCountCheckpointOplogEntriesSkipped),
        0);
    EXPECT_EQ(capturer.readInt64Counter(
                  MetricNames::kReplicatedFastCountCheckpointSizeCountEntriesProcessed),
              0);
}

// Exercises all three checkpoint scan metrics in a single checkpoint pass:
//
// - One applyOps entry whose inner ops are all on user collections and carry size metadata.
//   This entry is counted as processed (1) and each inner op increments sizeCount.
//
// - One applyOps entry whose inner ops are all on fast-count-internal containers.
//   Because every inner op is internal, the entire entry is skipped (1).
//
// Expected: processed=1, skipped=1, sizeCount=3.
TEST_F(CheckpointScanMetricsTest, ApplyOpsWithUserAndInternalEntriesExercisesAllMetrics) {
    const test_helpers::NsAndUUID collA{
        .nss = NamespaceString::createNamespaceString_forTest("db", "collA"), .uuid = UUID::gen()};
    const NamespaceString adminCmdNss =
        NamespaceString::createNamespaceString_forTest("admin", "$cmd");

    // -- Entry 1: applyOps with 3 user inserts, each carrying size metadata.
    // isContainerOpOnFastCountIdent() returns false (user ops present), so this entry is
    // counted as processed. extractReplicatedMetadataDeltasForApplyOps sees 3 inner ops with
    // "m.sz", so sizeCount is incremented 3 times.
    const BSONObj userInsert1 = BSON("op" << "i"
                                          << "ns" << collA.nss.ns_forTest() << "ui" << collA.uuid
                                          << "o" << BSON("_id" << 1) << "m" << BSON("sz" << 10));
    const BSONObj userInsert2 = BSON("op" << "i"
                                          << "ns" << collA.nss.ns_forTest() << "ui" << collA.uuid
                                          << "o" << BSON("_id" << 2) << "m" << BSON("sz" << 20));
    const BSONObj userInsert3 = BSON("op" << "i"
                                          << "ns" << collA.nss.ns_forTest() << "ui" << collA.uuid
                                          << "o" << BSON("_id" << 3) << "m" << BSON("sz" << 30));
    test_helpers::writeToOplog(
        opCtx,
        repl::OplogEntry{repl::DurableOplogEntry{repl::DurableOplogEntryParams{
            .opTime = repl::OpTime(Timestamp{1, 1}, 1),
            .opType = repl::OpTypeEnum::kCommand,
            .nss = adminCmdNss,
            .oField = BSON("applyOps" << BSON_ARRAY(userInsert1 << userInsert2 << userInsert3)),
            .wallClockTime = Date_t::now(),
        }}});

    // -- Entry 2: applyOps with 2 ops that only touch internal fast-count containers.
    // isContainerOpOnFastCountIdent() returns true, so the entire entry is skipped.
    const BSONObj internalOp1 =
        BSON("op" << "cu"
                  << "container" << ident::kFastCountMetadataStore << "o" << BSON("k" << 1));
    const BSONObj internalOp2 =
        BSON("op" << "cu"
                  << "container" << ident::kFastCountMetadataStore << "o" << BSON("k" << 2));
    test_helpers::writeToOplog(
        opCtx,
        repl::OplogEntry{repl::DurableOplogEntry{repl::DurableOplogEntryParams{
            .opTime = repl::OpTime(Timestamp{1, 2}, 1),
            .opType = repl::OpTypeEnum::kCommand,
            .nss = adminCmdNss,
            .oField = BSON("applyOps" << BSON_ARRAY(internalOp1 << internalOp2)),
            .wallClockTime = Date_t::now(),
        }}});

    scan();

    EXPECT_EQ(
        capturer.readInt64Counter(MetricNames::kReplicatedFastCountCheckpointOplogEntriesProcessed),
        1);
    EXPECT_EQ(
        capturer.readInt64Counter(MetricNames::kReplicatedFastCountCheckpointOplogEntriesSkipped),
        1);
    EXPECT_EQ(capturer.readInt64Counter(
                  MetricNames::kReplicatedFastCountCheckpointSizeCountEntriesProcessed),
              3);
}

// Tests that writes through `SizeCountTimestampStore::insert` advance `oplog_lag_secs` via the
// `ReplicatedFastCountOpObserver` hooks — container writes fire `onContainerInsert`/
// `onContainerUpdate`.
class TimestampStoreMetricsTest : public CatalogTestFixture {
public:
    Options makeServiceContextOptions() override {
        return CatalogTestFixture::makeServiceContextOptions().setPersistenceProvider(
            std::make_unique<test_helpers::ReplicatedFastCountTestPersistenceProvider>());
    }

protected:
    void setUp() override {
        CatalogTestFixture::setUp();
        opCtx = operationContext();
        resetOplogLagState_ForTest();
        registerReplicatedFastCountOpObserver(opCtx->getServiceContext());

        store = test_helpers::createContainerFastCountStores(opCtx).timestampStore;
    }

    OperationContext* opCtx;
    std::unique_ptr<SizeCountTimestampStore> store;
    OtelMetricsCapturer capturer;
};

TEST_F(TimestampStoreMetricsTest, WriteAdvancesOplogLagSecsOnCommit) {
    // applied=1000, checkpoint=400 -> expect lag=600.
    recordAppliedOpTime(Timestamp(1000, 1));

    {
        Lock::GlobalLock writeLock(opCtx, MODE_IX);
        WriteUnitOfWork wuow(opCtx);
        store->insert(opCtx, Timestamp(400, 1));
        // Pre-commit the gauge must remain at its prior value; the on-commit hook hasn't fired.
        EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountOplogLagSecs), 0);
        wuow.commit();
    }

    EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountOplogLagSecs), 600);
}

TEST_F(TimestampStoreMetricsTest, RolledBackWriteDoesNotAdvanceOplogLagSecs) {
    recordAppliedOpTime(Timestamp(1000, 1));

    {
        Lock::GlobalLock writeLock(opCtx, MODE_IX);
        WriteUnitOfWork wuow(opCtx);
        store->insert(opCtx, Timestamp(400, 1));
        // No commit; WUOW destructor rolls back.
    }

    EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountOplogLagSecs), 0);
}

TEST_F(TimestampStoreMetricsTest, RepeatedWritesAdvanceOplogLagSecs) {
    recordAppliedOpTime(Timestamp(1000, 1));

    {
        Lock::GlobalLock writeLock(opCtx, MODE_IX);
        WriteUnitOfWork wuow(opCtx);
        store->insert(opCtx, Timestamp(200, 1));
        wuow.commit();
    }
    EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountOplogLagSecs), 800);

    // Second write should overwrite the existing record (update path) and update the gauge.
    {
        Lock::GlobalLock writeLock(opCtx, MODE_IX);
        WriteUnitOfWork wuow(opCtx);
        store->insert(opCtx, Timestamp(900, 1));
        wuow.commit();
    }
    EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountOplogLagSecs), 100);
}

// Tests for `recordContainerWriteForFastCountTimestamp`, the helper called both by the
// `ReplicatedFastCountOpObserver` container hooks and by `applyContainerOperations` on the
// secondary apply path. The helper must filter on ident and only update the gauge when the op
// targets the fast-count timestamps container.
class ContainerApplyHookTest : public CatalogTestFixture {
public:
    Options makeServiceContextOptions() override {
        return CatalogTestFixture::makeServiceContextOptions().setPersistenceProvider(
            std::make_unique<test_helpers::ReplicatedFastCountTestPersistenceProvider>());
    }

protected:
    void setUp() override {
        CatalogTestFixture::setUp();
        opCtx = operationContext();
        resetOplogLagState_ForTest();
        recordAppliedOpTime(Timestamp{1000, 1});
    }

    void scheduleAndCommit(std::string_view identArg, std::span<const char> valueBytes) {
        WriteUnitOfWork wuow(opCtx);
        recordContainerWriteForFastCountTimestamp(opCtx, identArg, valueBytes);
        wuow.commit();
    }

    OperationContext* opCtx;
    OtelMetricsCapturer capturer;
};

TEST_F(ContainerApplyHookTest, FiresForTimestampsIdent) {
    const auto value = BSON(kValidAsOfKey << Timestamp(300, 1));
    scheduleAndCommit(ident::kFastCountMetadataStoreTimestamps,
                      std::span<const char>(value.objdata(), static_cast<size_t>(value.objsize())));

    EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountOplogLagSecs), 700);
}

TEST_F(ContainerApplyHookTest, NoOpForOtherIdent) {
    const auto value = BSON(kValidAsOfKey << Timestamp(300, 1));
    scheduleAndCommit(ident::kFastCountMetadataStore,
                      std::span<const char>(value.objdata(), static_cast<size_t>(value.objsize())));

    EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountOplogLagSecs), 0);
}

TEST_F(ContainerApplyHookTest, NoOpForEmptyValue) {
    // Mirrors what `applyContainerOperations` passes for kContainerDelete: an empty span. The
    // helper must not crash and must not register an on-commit hook.
    scheduleAndCommit(ident::kFastCountMetadataStoreTimestamps, std::span<const char>{});

    EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountOplogLagSecs), 0);
}

TEST_F(ContainerApplyHookTest, NoOpForRolledBackWuow) {
    const auto value = BSON(kValidAsOfKey << Timestamp(300, 1));
    {
        WriteUnitOfWork wuow(opCtx);
        recordContainerWriteForFastCountTimestamp(
            opCtx,
            ident::kFastCountMetadataStoreTimestamps,
            std::span<const char>(value.objdata(), static_cast<size_t>(value.objsize())));
        // No commit; on-commit hook must not fire.
    }

    EXPECT_EQ(capturer.readInt64Gauge(MetricNames::kReplicatedFastCountOplogLagSecs), 0);
}
}  // namespace
}  // namespace mongo::replicated_fast_count
