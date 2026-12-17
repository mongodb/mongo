// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/namespace_string.h"
#include "mongo/db/repl/internode_validation_hash_utils.h"
#include "mongo/db/repl/oplog_applier.h"
#include "mongo/db/repl/oplog_applier_impl.h"
#include "mongo/db/repl/oplog_applier_impl_test_fixture.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/oplog_entry_test_helpers.h"
#include "mongo/db/repl/repl_server_parameters_gen.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/replication_coordinator_mock.h"
#include "mongo/db/repl/transaction_oplog_application.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_init.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_test_helpers.h"
#include "mongo/db/server_options.h"
#include "mongo/db/session/logical_session_id_helpers.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/log_capture.h"
#include "mongo/unittest/log_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/scopeguard.h"

namespace mongo {
namespace repl {
namespace {

using replicated_fast_count::test_helpers::CheckpointWriteSpec;
using replicated_fast_count::test_helpers::expectValidatorMetrics;
using replicated_fast_count::test_helpers::makeCheckpointEntry;
using replicated_fast_count::test_helpers::makeCreateOplogEntry;
using replicated_fast_count::test_helpers::makeDropOplogEntry;
using replicated_fast_count::test_helpers::makeRepairNoopEntry;
using replicated_fast_count::test_helpers::makeWatermarkEntry;
using replicated_fast_count::test_helpers::NsAndUUID;

const Timestamp kT0{Seconds(100), 0};

class CheckpointValidationTest : public OplogApplierImplTest {
protected:
    Options makeServiceContextOptions() override {
        return OplogApplierImplTest::makeServiceContextOptions().setPersistenceProvider(
            std::make_unique<replicated_fast_count::test_helpers::
                                 ContinuousInternodeValidationTestPersistenceProvider>());
    }

    void setUp() override {
        OplogApplierImplTest::setUp();
        // We need to create the stores because the oplog applier actually writes the container ops
        // in the checkpoints, and it expects the stores to exist.
        ASSERT_OK(createInternalFastCountContainers(_opCtx.get(),
                                                    NamespaceString::kAdminCommandNamespace,
                                                    ident::kFastCountMetadataStore,
                                                    KeyFormat::String,
                                                    ident::kFastCountMetadataStoreTimestamps,
                                                    KeyFormat::Long,
                                                    /*writeToOplog=*/false));

        // The `SizeCountCheckpointValidator` needs to adopt one checkpoint before it can begin
        // performing validation, so we do that here.
        const Timestamp adoptWatermarkTs = nextOpTime().getTimestamp();
        std::vector<OplogEntry> adoptOplog;
        adoptOplog.push_back(makeWatermarkEntry(adoptWatermarkTs));
        adoptOplog.push_back(makeCheckpointEntry(
            adoptWatermarkTs,
            {{.uuid = adoptUuid,
              .metadata = CollectionReplicatedMetadata{
                  .sizeCount = CollectionSizeCount{.size = 5, .count = 1}, .hash = boost::none}}}));
        ASSERT_OK(runThroughApplyOplogBatch(std::move(adoptOplog)));
    }

    virtual boost::optional<size_t> workerCount() const {
        return boost::none;
    }

    Status runThroughApplyOplogBatch(std::vector<OplogEntry> oplog) {
        if (!oplogApplier) {
            _workerPool = workerCount() ? makeReplWorkerPool(*workerCount()) : makeReplWorkerPool();
            oplogApplier = std::make_unique<OplogApplierImpl>(
                /*executor=*/nullptr,
                /*oplogBuffer=*/nullptr,
                &noopOplogApplierObserver,
                ReplicationCoordinator::get(_opCtx.get()),
                getConsistencyMarkers(),
                getStorageInterface(),
                OplogApplier::Options(OplogApplication::Mode::kSecondary),
                _workerPool.get());
        }
        const StatusWith<OpTime> applyResult =
            oplogApplier->applyOplogBatch(_opCtx.get(), std::move(oplog));
        if (!applyResult.isOK()) {
            return applyResult.getStatus();
        }
        getStorageInterface()->oplogDiskLocRegister(
            _opCtx.get(), applyResult.getValue().getTimestamp(), /*orderedCommit=*/true);
        return Status::OK();
    }

    std::unique_ptr<OplogApplierImpl> oplogApplier;

private:
    const UUID adoptUuid = UUID::gen();
    std::unique_ptr<ThreadPool> _workerPool;
    unittest::ServerParameterGuard _recordIdsFlag{"featureFlagRecordIdsReplicated", true};
    unittest::ServerParameterGuard _fastCountFlag{"featureFlagReplicatedFastCount", true};
    unittest::ServerParameterGuard _containerWritesFlag{"featureFlagContainerWrites", true};
    unittest::ServerParameterGuard _perDocumentFlag{
        "featureFlagContinuousInternodeValidationPerDocument", true};
};

class SingleWorkerCheckpointValidationTest : public CheckpointValidationTest {
protected:
    boost::optional<size_t> workerCount() const override {
        return 1;
    }
};

using SingleWorkerCheckpointValidationDeathTest = SingleWorkerCheckpointValidationTest;

class CheckpointHashValidationTest : public CheckpointValidationTest {
protected:
    void setUp() override {
        CheckpointValidationTest::setUp();
        createCollection(_opCtx.get(), _nss, {});
        _uuid = getCollectionUUID(_opCtx.get(), _nss);
    }

    // Appends a watermark and a checkpoint valid as of that watermark's timestamp.
    void appendCheckpoint(std::vector<OplogEntry>& oplog,
                          CollectionReplicatedMetadata metadata,
                          boost::optional<UUID> uuid = boost::none) {
        const Timestamp watermarkTs = nextOpTime().getTimestamp();
        oplog.push_back(makeWatermarkEntry(watermarkTs));
        oplog.push_back(makeCheckpointEntry(
            watermarkTs, {{.uuid = uuid.value_or(_uuid), .metadata = metadata}}));
    }

    // Applies `oplog` and returns how many entries carried a hash with no size delta.
    int countHashWithoutSizeDeltaWarnings(std::vector<OplogEntry> oplog) {
        // The warning is throttled to debug level 2.
        unittest::MinimumLoggedSeverityGuard severityGuard{logv2::LogComponent::kReplication,
                                                           logv2::LogSeverity::Debug(2)};
        unittest::LogCaptureGuard logs;
        EXPECT_OK(runThroughApplyOplogBatch(std::move(oplog)));
        logs.stop();
        return logs.countBSONContainingSubset(BSON("id" << 13629800));
    }

    // Returns a copy of `op` with `ui` set to `_uuid` when `hasUuid` is true.
    // Otherwise, removes the `ui` field.
    OplogEntry withUuid(const OplogEntry& op, bool hasUuid = true) {
        BSONObjBuilder builder;
        for (auto&& elem : op.getEntry().toBSON()) {
            if (elem.fieldNameStringData() != "ui") {
                builder.append(elem);
            }
        }
        if (hasUuid) {
            _uuid.appendToBuilder(&builder, "ui");
        }
        return {DurableOplogEntry(builder.obj())};
    }
    OplogEntry withoutUuid(const OplogEntry& op) {
        return withUuid(op, /*hasUuid=*/false);
    }

    const BSONObj kDoc1 = BSON("_id" << 1 << "x" << 1);
    const BSONObj kDoc2 = BSON("_id" << 2 << "x" << 2);
    const BSONObj kSetX3 = BSON("$set" << BSON("x" << 3));
    const BSONObj kDoc1Updated = BSON("_id" << 1 << "x" << 3);
    const CollectionHash kDoc1Hash = computeDocValidationHash(kDoc1);
    const CollectionHash kDoc2Hash = computeDocValidationHash(kDoc2);
    // Also the hash of an image of kDoc1 that a diverged node does not hold.
    const CollectionHash kDoc1UpdatedHash = computeDocValidationHash(kDoc1Updated);
    const CollectionHash kUpdateHash = computeUpdateValidationHash(kDoc1, kDoc1Updated);

    const NamespaceString _nss =
        NamespaceString::createNamespaceString_forTest("test.checkpointHash");
    UUID _uuid = UUID::gen();

private:
    unittest::ServerParameterGuard _enablePerCollectionValidation{
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true};
    // Per-document verification only logs mismatches, so checkpoint validation must detect
    // divergence.
    unittest::ServerParameterGuard _perDocumentMismatchNotFatal{
        "continuousInternodeValidationFatalOnMismatch", false};
};

using CheckpointHashValidationDeathTest = CheckpointHashValidationTest;

// A single worker groups consecutive inserts.
class SingleWorkerCheckpointHashValidationTest : public CheckpointHashValidationTest {
protected:
    boost::optional<size_t> workerCount() const override {
        return 1;
    }
};

TEST_F(CheckpointValidationTest, CheckpointValidationLogsErrorsWhenInternodeValidationDisabled) {
    otel::metrics::OtelMetricsCapturer capturer;
    unittest::ServerParameterGuard fassertOnPerCollectionContinuousInternodeValidationFailure(
        "fassertOnPerCollectionContinuousInternodeValidationFailure", false);
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeWatermarkEntry(watermarkTs));
    oplog.push_back(
        makeCheckpointEntry(watermarkTs,
                            {{.uuid = UUID::gen(),
                              .metadata = CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 999, .count = 999}}}}));

    unittest::LogCaptureGuard logs;
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
    logs.stop();

    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << 13626001)), 1);
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 0, .failed = 1});
}

TEST_F(CheckpointValidationTest, NoMetricsOrValidationWhenPerCollectionValidationDisabled) {
    otel::metrics::OtelMetricsCapturer capturer;
    disableContinuousInternodeValidationPerCollection.store(true);
    ON_BLOCK_EXIT([] { disableContinuousInternodeValidationPerCollection.store(false); });

    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeWatermarkEntry(watermarkTs));
    oplog.push_back(makeCheckpointEntry(
        watermarkTs,
        {{.uuid = UUID::gen(),
          .metadata = CollectionReplicatedMetadata{
              .sizeCount = CollectionSizeCount{.size = 999, .count = 999}, .hash = boost::none}}}));

    unittest::LogCaptureGuard logs;
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
    logs.stop();

    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << 13626001)), 0);
    expectValidatorMetrics(
        capturer, {.recorded = 0, .evicted = 0, .skipped = 0, .succeeded = 0, .failed = 0});
}

TEST_F(CheckpointValidationTest, CheckpointValidatesCrudDeltas) {
    unittest::ServerParameterGuard fassertOnPerCollectionContinuousInternodeValidationFailure(
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true);

    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest("test.checkpointCrud");
    createCollection(_opCtx.get(), nss, {});
    const UUID uuid = getCollectionUUID(_opCtx.get(), nss);

    const BSONObj doc1 = BSON("_id" << 1);
    const BSONObj doc2 = BSON("_id" << 2 << "x" << 100);
    const int doc2AfterSize = doc2.objsize();

    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdAndSizeMetadata(
        nextOpTime(), nss, uuid, doc1, RecordId(1)));
    oplog.push_back(makeInsertOplogEntryWithRecordIdAndSizeMetadata(
        nextOpTime(), nss, uuid, doc2, RecordId(2)));
    oplog.push_back(makeDeleteOplogEntryWithRecordIdAndSizeMetadata(
        nextOpTime(), nss, uuid, doc1, RecordId(1), -doc1.objsize()));
    oplog.push_back(makeUpdateOplogEntryWithRecordIdAndSizeMetadata(
        nextOpTime(), nss, doc2, BSON("$set" << BSON("x" << 101)), RecordId(2), 0));
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    oplog.push_back(makeWatermarkEntry(watermarkTs));
    oplog.push_back(makeCheckpointEntry(
        watermarkTs,
        {{.uuid = uuid,
          .metadata = CollectionReplicatedMetadata{
              .sizeCount = CollectionSizeCount{.size = doc2AfterSize, .count = 1},
              .hash = boost::none}}}));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

TEST_F(CheckpointHashValidationTest, CheckpointValidatesCrudHashes) {
    otel::metrics::OtelMetricsCapturer capturer;
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc2, RecordId(2), kDoc2Hash));
    oplog.push_back(makeDeleteOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc2, RecordId(2), -kDoc2.objsize(), kDoc2Hash));
    oplog.push_back(makeUpdateOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, kDoc1, kSetX3, RecordId(1), 0, kUpdateHash));
    // The insert and delete of kDoc2 cancel, and the update swaps kDoc1's contribution for
    // kDoc1Updated's.
    appendCheckpoint(oplog,
                     {.sizeCount = CollectionSizeCount{.size = kDoc1Updated.objsize(), .count = 1},
                      .hash = kDoc1UpdatedHash});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

// While on the initial storage checkpoint, the applier adopts the first metadata checkpoint and
// validates subsequent metadata checkpoints in log-only mode; once the storage engine advances to a
// second WiredTiger checkpoint, a subsequent metadata checkpoint mismatch fasserts.
DEATH_TEST_F(CheckpointHashValidationDeathTest,
             MismatchLogsDuringFirstWiredTigerCheckpointThenFassertsAfterSecond,
             "13626005") {
    otel::metrics::OtelMetricsCapturer capturer;
    oplogApplier->resetCheckpointValidator();

    const Timestamp wt1Ts = nextOpTime().getTimestamp();
    static_cast<ReplicationCoordinatorMock*>(ReplicationCoordinator::get(_opCtx.get()))
        ->setRecoveryTimestamp(wt1Ts);
    auto* storageEngine = _opCtx->getServiceContext()->getStorageEngine();
    storageEngine->setInitialDataTimestamp(wt1Ts);
    storageEngine->setStableTimestamp(wt1Ts, /*force=*/true);
    storageEngine->checkpoint();
    ASSERT_TRUE(storageEngine->getLastStableRecoveryTimestamp());
    ASSERT_EQ(*storageEngine->getLastStableRecoveryTimestamp(), wt1Ts);

    std::vector<OplogEntry> firstBatch;
    firstBatch.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    appendCheckpoint(
        firstBatch,
        {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1}, .hash = kDoc1Hash});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(firstBatch)));
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 1, .succeeded = 0, .failed = 0});

    std::vector<OplogEntry> secondBatch;
    secondBatch.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc2, RecordId(2), kDoc2Hash));
    appendCheckpoint(
        secondBatch,
        {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize() + kDoc2.objsize(), .count = 2},
         .hash = kDoc1Hash ^ kDoc2Hash ^ CollectionHash{1}});
    unittest::LogCaptureGuard logs;
    ASSERT_OK(runThroughApplyOplogBatch(std::move(secondBatch)));
    logs.stop();
    ASSERT_EQ(logs.countBSONContainingSubset(BSON("id" << 13626005)), 1);
    expectValidatorMetrics(
        capturer, {.recorded = 2, .evicted = 2, .skipped = 1, .succeeded = 0, .failed = 1});

    const Timestamp wt2Ts = nextOpTime().getTimestamp();
    storageEngine->setStableTimestamp(wt2Ts, /*force=*/true);
    storageEngine->checkpoint();
    ASSERT_EQ(*storageEngine->getLastStableRecoveryTimestamp(), wt2Ts);

    const BSONObj kDoc3 = BSON("_id" << 3 << "x" << 3);
    const CollectionHash kDoc3Hash = computeDocValidationHash(kDoc3);
    std::vector<OplogEntry> thirdBatch;
    thirdBatch.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc3, RecordId(3), kDoc3Hash));
    appendCheckpoint(thirdBatch,
                     {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize() + kDoc2.objsize() +
                                                           kDoc3.objsize(),
                                                       .count = 3},
                      .hash = kDoc1Hash ^ kDoc2Hash ^ kDoc3Hash ^ CollectionHash{1}});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(thirdBatch)));
}

TEST_F(SingleWorkerCheckpointHashValidationTest, CheckpointValidatesGroupedInsertHashes) {
    otel::metrics::OtelMetricsCapturer capturer;
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc2, RecordId(2), kDoc2Hash));
    appendCheckpoint(
        oplog,
        {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize() + kDoc2.objsize(), .count = 2},
         .hash = kDoc1Hash ^ kDoc2Hash});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SingleWorkerCheckpointHashValidationTest, GroupedInsertWithHashOnlyOnFirstEntry) {
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(makeInsertOplogEntryWithRecordIdAndSizeMetadata(
        nextOpTime(), _nss, _uuid, kDoc2, RecordId(2)));
    appendCheckpoint(
        oplog,
        {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize() + kDoc2.objsize(), .count = 2},
         .hash = boost::none});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

TEST_F(SingleWorkerCheckpointHashValidationTest, GroupedInsertWithHashOnlyOnLastEntry) {
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdAndSizeMetadata(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1)));
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc2, RecordId(2), kDoc2Hash));
    appendCheckpoint(
        oplog,
        {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize() + kDoc2.objsize(), .count = 2},
         .hash = boost::none});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

TEST_F(SingleWorkerCheckpointHashValidationTest,
       GroupedInsertComputesHashesWhenPerDocumentVerificationDisabled) {
    otel::metrics::OtelMetricsCapturer capturer;
    unittest::ServerParameterGuard disableContinuousInternodeValidation(
        "disableContinuousInternodeValidation", true);
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1UpdatedHash));
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc2, RecordId(2), kDoc2Hash));
    appendCheckpoint(
        oplog,
        {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize() + kDoc2.objsize(), .count = 2},
         .hash = kDoc1Hash ^ kDoc2Hash});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

DEATH_TEST_F(CheckpointHashValidationDeathTest,
             CheckpointWithoutHashFailsWhenStandbyHasHash,
             "13626005") {
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    appendCheckpoint(oplog,
                     {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1},
                      .hash = boost::none});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

TEST_F(CheckpointHashValidationTest, HashWithoutSizeDeltaOnInsertFoldsAgainstZeroSizeAndCount) {
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    appendCheckpoint(oplog,
                     {.sizeCount = CollectionSizeCount{.size = 0, .count = 0}, .hash = kDoc1Hash});
    EXPECT_EQ(countHashWithoutSizeDeltaWarnings(std::move(oplog)), 1);
}

TEST_F(CheckpointHashValidationTest, HashWithoutSizeDeltaOnUpdateFoldsAgainstZeroSizeAndCount) {
    // Only the update lacks a size delta, so the insert must not warn.
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(withUuid(makeUpdateOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, kDoc1, kSetX3, RecordId(1), kUpdateHash)));
    appendCheckpoint(oplog,
                     {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1},
                      .hash = kDoc1UpdatedHash});
    EXPECT_EQ(countHashWithoutSizeDeltaWarnings(std::move(oplog)), 1);
}

TEST_F(CheckpointHashValidationTest, HashWithoutSizeDeltaOnDeleteFoldsAgainstZeroSizeAndCount) {
    // Only the delete lacks a size delta, so the insert must not warn.
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(withUuid(makeDeleteOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash)));
    // The delete removes the document's hash, but its size and count stay counted.
    appendCheckpoint(oplog,
                     {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1},
                      .hash = kEmptyCollectionValidationHash});
    EXPECT_EQ(countHashWithoutSizeDeltaWarnings(std::move(oplog)), 1);
}

TEST_F(SingleWorkerCheckpointHashValidationTest,
       HashWithoutSizeDeltaOnGroupedInsertFoldsAgainstZeroSizeAndCount) {
    // Only the second insert lacks a size delta, so only it warns.
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(makeInsertOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, kDoc2, RecordId(2), kDoc2Hash));
    appendCheckpoint(oplog,
                     {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1},
                      .hash = kDoc1Hash ^ kDoc2Hash});
    EXPECT_EQ(countHashWithoutSizeDeltaWarnings(std::move(oplog)), 1);
}

// The primary folds a hash without a size delta only into the collection the entry's UUID names, so
// without one the standby must not fold it in either.
TEST_F(CheckpointHashValidationTest, HashWithoutSizeDeltaOrUuidOnInsertIsSkipped) {
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(withoutUuid(makeInsertOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, kDoc2, RecordId(2), kDoc2Hash)));
    appendCheckpoint(
        oplog,
        {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1}, .hash = kDoc1Hash});
    EXPECT_EQ(countHashWithoutSizeDeltaWarnings(std::move(oplog)), 1);
}

TEST_F(CheckpointHashValidationTest, HashWithoutSizeDeltaOrUuidOnUpdateIsSkipped) {
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(makeUpdateOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, kDoc1, kSetX3, RecordId(1), kUpdateHash));
    appendCheckpoint(
        oplog,
        {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1}, .hash = kDoc1Hash});
    EXPECT_EQ(countHashWithoutSizeDeltaWarnings(std::move(oplog)), 1);
}

TEST_F(CheckpointHashValidationTest, HashWithoutSizeDeltaOrUuidOnDeleteIsSkipped) {
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(withoutUuid(makeDeleteOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash)));
    appendCheckpoint(
        oplog,
        {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1}, .hash = kDoc1Hash});
    EXPECT_EQ(countHashWithoutSizeDeltaWarnings(std::move(oplog)), 1);
}

TEST_F(SingleWorkerCheckpointHashValidationTest,
       HashWithoutSizeDeltaOrUuidOnGroupedInsertIsSkipped) {
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(withoutUuid(makeInsertOplogEntryWithRecordIdAndHash(
        nextOpTime(), _nss, _uuid, kDoc2, RecordId(2), kDoc2Hash)));
    appendCheckpoint(
        oplog,
        {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1}, .hash = kDoc1Hash});
    EXPECT_EQ(countHashWithoutSizeDeltaWarnings(std::move(oplog)), 1);
}

TEST_F(CheckpointHashValidationTest, EntryWithoutHashLeavesCollectionWithoutHash) {
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(makeInsertOplogEntryWithRecordIdAndSizeMetadata(
        nextOpTime(), _nss, _uuid, kDoc2, RecordId(2)));
    // The entry without a hash leaves the primary unable to account for the collection's hash.
    appendCheckpoint(
        oplog,
        {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize() + kDoc2.objsize(), .count = 2},
         .hash = boost::none});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

TEST_F(CheckpointHashValidationTest, CheckpointCarriesPrimaryHashForReshardingCollection) {
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest(
        "test.system.resharding." + UUID::gen().toString());
    createCollection(_opCtx.get(), nss, {});
    const UUID uuid = getCollectionUUID(_opCtx.get(), nss);

    // This node's image differs from the one the primary hashed, but resharding's collections are
    // not verified, so the standby carries the primary's hash rather than its own.
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), nss, uuid, kDoc1, RecordId(1), kDoc1UpdatedHash));
    appendCheckpoint(oplog,
                     {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1},
                      .hash = kDoc1UpdatedHash},
                     uuid);
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

TEST_F(CheckpointHashValidationTest, RepairHashSetValidatesThroughOplogApplication) {
    otel::metrics::OtelMetricsCapturer capturer;
    const CollectionHash hash{0b1111};
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(makeRepairNoopEntry(
        nextOpTime().getTimestamp(), _uuid, BSON("sz" << 3 << "ct" << 1 << "hSet" << hash)));
    appendCheckpoint(
        oplog,
        {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize() + 3, .count = 2}, .hash = hash});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(CheckpointHashValidationTest, SizeCountOnlyRepairLeavesHashUnchanged) {
    otel::metrics::OtelMetricsCapturer capturer;
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(
        makeRepairNoopEntry(nextOpTime().getTimestamp(), _uuid, BSON("sz" << 7 << "ct" << 2)));
    appendCheckpoint(oplog,
                     {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize() + 7, .count = 3},
                      .hash = kDoc1Hash});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(CheckpointHashValidationTest, RepairHashTrackedInCheckpoint) {
    otel::metrics::OtelMetricsCapturer capturer;
    constexpr CollectionHash firstDiff{0b0010};
    constexpr CollectionHash setHash{0b1000};
    constexpr CollectionHash secondDiff{0b0111};
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(makeRepairNoopEntry(
        nextOpTime().getTimestamp(), _uuid, BSON("sz" << 1 << "hDiff" << firstDiff)));
    oplog.push_back(makeRepairNoopEntry(
        nextOpTime().getTimestamp(), _uuid, BSON("sz" << 2 << "ct" << 1 << "hSet" << setHash)));
    oplog.push_back(
        makeRepairNoopEntry(nextOpTime().getTimestamp(), _uuid, BSON("hDiff" << secondDiff)));
    appendCheckpoint(oplog,
                     {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize() + 3, .count = 2},
                      .hash = setHash ^ secondDiff});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(CheckpointValidationTest, RepairHashSetForUnknownUuidValidates) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID unknownUuid = UUID::gen();
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeRepairNoopEntry(nextOpTime().getTimestamp(),
                                        unknownUuid,
                                        BSON("sz" << 5 << "ct" << 2 << "hSet" << 0b1111LL)));
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    oplog.push_back(makeWatermarkEntry(watermarkTs));
    oplog.push_back(makeCheckpointEntry(
        watermarkTs,
        {{.uuid = unknownUuid,
          .metadata =
              CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 5, .count = 2},
                                           .hash = CollectionHash{0b1111}}}}));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(CheckpointHashValidationTest, InvalidRepairEntryIgnoredInOplogApplication) {
    otel::metrics::OtelMetricsCapturer capturer;
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(
        makeRepairNoopEntry(nextOpTime().getTimestamp(), _uuid, BSON("sz" << "notanumber")));
    appendCheckpoint(
        oplog,
        {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1}, .hash = kDoc1Hash});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(CheckpointHashValidationTest, RepairWithNonNumericHashFieldIgnored) {
    otel::metrics::OtelMetricsCapturer capturer;
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(makeRepairNoopEntry(nextOpTime().getTimestamp(),
                                        _uuid,
                                        BSON("sz" << 10 << "ct" << 2 << "hDiff" << "notanumber")));
    oplog.push_back(makeRepairNoopEntry(nextOpTime().getTimestamp(),
                                        _uuid,
                                        BSON("sz" << 10 << "ct" << 2 << "hSet" << "notanumber")));
    appendCheckpoint(
        oplog,
        {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1}, .hash = kDoc1Hash});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(CheckpointHashValidationTest, RepairWithBothHashFieldsIgnored) {
    otel::metrics::OtelMetricsCapturer capturer;
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(makeRepairNoopEntry(
        nextOpTime().getTimestamp(),
        _uuid,
        BSON("sz" << 10 << "ct" << 2 << "hDiff" << 0b0010 << "hSet" << 0b1111LL)));
    appendCheckpoint(
        oplog,
        {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1}, .hash = kDoc1Hash});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

DEATH_TEST_F(CheckpointHashValidationDeathTest,
             RepairAppliedOnStandbyButNotPrimaryFasserts,
             "13626005") {
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(makeRepairNoopEntry(
        nextOpTime().getTimestamp(), _uuid, BSON("sz" << 3 << "ct" << 1 << "hSet" << 0b1111LL)));
    appendCheckpoint(
        oplog,
        {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1}, .hash = kDoc1Hash});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

class PreparedTransactionHashValidationTest : public CheckpointValidationTest {
protected:
    void setUp() override {
        CheckpointValidationTest::setUp();
        createCollectionWithUuid(_opCtx.get(), NamespaceString::kSessionTransactionsTableNamespace);
        createCollection(_opCtx.get(), _nss, {});
        _uuid = getCollectionUUID(_opCtx.get(), _nss);
        createCollection(_opCtx.get(), _nss2, {});
        _uuid2 = getCollectionUUID(_opCtx.get(), _nss2);
        _lsid = makeLogicalSessionId(_opCtx.get());
    }

    // Returns a transaction operation on `nss` carrying a size delta and a document hash.
    ReplOperation makeTxnOp(const NamespaceString& nss,
                            UUID uuid,
                            OpTypeEnum opType,
                            const BSONObj& object,
                            boost::optional<BSONObj> object2,
                            const RecordId& rid,
                            CollectionReplicatedMetadata delta) {
        ReplOperation op;
        op.setOpType(opType);
        op.setNss(nss);
        op.setUuid(uuid);
        op.setObject(object);
        if (object2) {
            op.setObject2(*object2);
        }
        op.setRecordId(rid);
        SingleOpSizeMetadata sizeMetadata;
        sizeMetadata.setSz(delta.sizeCount.size);
        if (delta.hash) {
            sizeMetadata.setH(delta.hash);
        }
        op.setSizeMetadata(OplogEntrySizeMetadata{sizeMetadata});
        return op;
    }

    static MultiOpSizeMetadata makeCommitMetadata(
        UUID uuid,
        CollectionSizeCount sizeCount,
        boost::optional<CollectionHash> hash = boost::none) {
        MultiOpSizeMetadata meta;
        meta.setUuid(uuid);
        meta.setSz(sizeCount.size);
        meta.setCt(sizeCount.count);
        meta.setH(hash);
        return meta;
    }

    // Returns a commitTransaction oplog entry carrying `metadata` in its 'm' field.
    OplogEntry makePreparedCommitEntry(const OpTime& prepareOpTime,
                                       const std::vector<MultiOpSizeMetadata>& metadata) {
        const OplogEntry commit = makeCommandOplogEntryWithSessionInfoAndStmtIds(
            nextOpTime(),
            _nss,
            BSON("commitTransaction" << 1 << "commitTimestamp" << prepareOpTime.getTimestamp()),
            _lsid,
            _txnNum,
            {StmtId(1)},
            prepareOpTime);
        BSONArrayBuilder m;
        for (const auto& meta : metadata) {
            m.append(meta.toBSON());
        }
        BSONObjBuilder builder(commit.getEntry().toBSON());
        builder.append("m", m.arr());
        return OplogEntry(builder.obj());
    }

    OperationSessionInfo sessionInfo() const {
        OperationSessionInfo sessionInfo;
        sessionInfo.setSessionId(_lsid);
        sessionInfo.setTxnNumber(_txnNum);
        return sessionInfo;
    }

    const BSONObj kDoc1 = BSON("_id" << 1 << "x" << 1);
    const BSONObj kDoc2 = BSON("_id" << 2 << "x" << 2);
    const BSONObj kDoc1Updated = BSON("_id" << 1 << "x" << 3 << "y" << 1);
    const CollectionHash kDoc1Hash = computeDocValidationHash(kDoc1);
    const CollectionHash kDoc2Hash = computeDocValidationHash(kDoc2);
    const CollectionHash kUpdateHash = computeUpdateValidationHash(kDoc1, kDoc1Updated);

    const NamespaceString _nss =
        NamespaceString::createNamespaceString_forTest("test.preparedTxnHash");
    const NamespaceString _nss2 =
        NamespaceString::createNamespaceString_forTest("test.preparedTxnHash2");
    UUID _uuid = UUID::gen();
    UUID _uuid2 = UUID::gen();
    LogicalSessionId _lsid;
    const TxnNumber _txnNum = 1;

private:
    unittest::ServerParameterGuard _enablePerCollectionValidation{
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true};
    unittest::ServerParameterGuard _perDocumentMismatchNotFatal{
        "continuousInternodeValidationFatalOnMismatch", false};
};

TEST_F(PreparedTransactionHashValidationTest, PreparedInsertSetsHashToNone) {
    otel::metrics::OtelMetricsCapturer capturer;

    const OplogEntry prepare = makeApplyOpsOplogEntry(
        nextOpTime(),
        {makeTxnOp(_nss,
                   _uuid,
                   OpTypeEnum::kInsert,
                   kDoc1,
                   boost::none,
                   RecordId(1),
                   {.sizeCount = {.size = kDoc1.objsize(), .count = 1}, .hash = kDoc1Hash})},
        sessionInfo(),
        Date_t::now(),
        {StmtId(0)},
        OpTime(),
        /*multiOpType=*/boost::none,
        ApplyOpsType::kPrepare);
    ASSERT_OK(runThroughApplyOplogBatch({prepare}));

    const OplogEntry commit = makePreparedCommitEntry(
        prepare.getOpTime(),
        {makeCommitMetadata(_uuid, CollectionSizeCount{.size = kDoc1.objsize(), .count = 1})});
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    ASSERT_OK(runThroughApplyOplogBatch(
        {commit,
         makeWatermarkEntry(watermarkTs),
         makeCheckpointEntry(
             watermarkTs,
             {{.uuid = _uuid,
               .metadata = CollectionReplicatedMetadata{
                   .sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1},
                   // TODO(SERVER-138784): Expect a real hash here.
                   .hash = boost::none}}})}));
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(PreparedTransactionHashValidationTest, PreparedUpdateSetsHashToNone) {
    std::vector<OplogEntry> baseline;
    baseline.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    baseline.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc2, RecordId(2), kDoc2Hash));
    const Timestamp knownHashWatermarkTs = nextOpTime().getTimestamp();
    baseline.push_back(makeWatermarkEntry(knownHashWatermarkTs));
    baseline.push_back(makeCheckpointEntry(
        knownHashWatermarkTs,
        {{.uuid = _uuid,
          .metadata = CollectionReplicatedMetadata{
              .sizeCount =
                  CollectionSizeCount{.size = kDoc1.objsize() + kDoc2.objsize(), .count = 2},
              .hash = kDoc1Hash ^ kDoc2Hash}}}));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(baseline)));

    otel::metrics::OtelMetricsCapturer capturer;

    const OplogEntry prepare = makeApplyOpsOplogEntry(
        nextOpTime(),
        {makeTxnOp(_nss,
                   _uuid,
                   OpTypeEnum::kUpdate,
                   kDoc1Updated,
                   BSON("_id" << 1),
                   RecordId(1),
                   {.sizeCount = {.size = kDoc1Updated.objsize() - kDoc1.objsize(), .count = 0},
                    .hash = kUpdateHash})},
        sessionInfo(),
        Date_t::now(),
        {StmtId(0)},
        OpTime(),
        /*multiOpType=*/boost::none,
        ApplyOpsType::kPrepare);
    ASSERT_OK(runThroughApplyOplogBatch({prepare}));

    const OplogEntry commit = makePreparedCommitEntry(
        prepare.getOpTime(),
        {makeCommitMetadata(
            _uuid,
            CollectionSizeCount{.size = kDoc1Updated.objsize() - kDoc1.objsize(), .count = 0})});
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    ASSERT_OK(runThroughApplyOplogBatch(
        {commit,
         makeWatermarkEntry(watermarkTs),
         makeCheckpointEntry(watermarkTs,
                             {{.uuid = _uuid,
                               .metadata = CollectionReplicatedMetadata{
                                   .sizeCount = CollectionSizeCount{.size = kDoc1Updated.objsize() +
                                                                        kDoc2.objsize(),
                                                                    .count = 2},
                                   // TODO(SERVER-138784): Expect a real hash here.
                                   .hash = boost::none}}})}));
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(PreparedTransactionHashValidationTest, PreparedDeleteSetsHashToNone) {
    std::vector<OplogEntry> baseline;
    baseline.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    baseline.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc2, RecordId(2), kDoc2Hash));
    const Timestamp knownHashWatermarkTs = nextOpTime().getTimestamp();
    baseline.push_back(makeWatermarkEntry(knownHashWatermarkTs));
    baseline.push_back(makeCheckpointEntry(
        knownHashWatermarkTs,
        {{.uuid = _uuid,
          .metadata = CollectionReplicatedMetadata{
              .sizeCount =
                  CollectionSizeCount{.size = kDoc1.objsize() + kDoc2.objsize(), .count = 2},
              .hash = kDoc1Hash ^ kDoc2Hash}}}));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(baseline)));

    otel::metrics::OtelMetricsCapturer capturer;

    const OplogEntry prepare = makeApplyOpsOplogEntry(
        nextOpTime(),
        {makeTxnOp(_nss,
                   _uuid,
                   OpTypeEnum::kDelete,
                   BSON("_id" << 2),
                   boost::none,
                   RecordId(2),
                   {.sizeCount = {.size = -kDoc2.objsize(), .count = -1}, .hash = kDoc2Hash})},
        sessionInfo(),
        Date_t::now(),
        {StmtId(0)},
        OpTime(),
        /*multiOpType=*/boost::none,
        ApplyOpsType::kPrepare);
    ASSERT_OK(runThroughApplyOplogBatch({prepare}));

    const OplogEntry commit = makePreparedCommitEntry(
        prepare.getOpTime(),
        {makeCommitMetadata(_uuid, CollectionSizeCount{.size = -kDoc2.objsize(), .count = -1})});
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    ASSERT_OK(runThroughApplyOplogBatch(
        {commit,
         makeWatermarkEntry(watermarkTs),
         makeCheckpointEntry(
             watermarkTs,
             {{.uuid = _uuid,
               .metadata = CollectionReplicatedMetadata{
                   .sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1},
                   // TODO(SERVER-138784): Expect a real hash here.
                   .hash = boost::none}}})}));
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(PreparedTransactionHashValidationTest, PreparedTxnOpDeltasNotCounted) {
    otel::metrics::OtelMetricsCapturer capturer;

    // We need a normal insert so the checkpoint is non-empty.
    const OplogEntry normalInsert = makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash);
    ASSERT_OK(runThroughApplyOplogBatch({normalInsert}));

    const OplogEntry prepare = makeApplyOpsOplogEntry(
        nextOpTime(),
        // This op is ignored by the validator entirely.
        {makeTxnOp(_nss,
                   _uuid,
                   OpTypeEnum::kInsert,
                   kDoc2,
                   boost::none,
                   RecordId(2),
                   {.sizeCount = {.size = kDoc2.objsize(), .count = 1}, .hash = kDoc2Hash})},
        sessionInfo(),
        Date_t::now(),
        {StmtId(0)},
        OpTime(),
        /*multiOpType=*/boost::none,
        ApplyOpsType::kPrepare);
    ASSERT_OK(runThroughApplyOplogBatch({prepare}));

    const Timestamp postPrepareWatermarkTs = nextOpTime().getTimestamp();
    ASSERT_OK(runThroughApplyOplogBatch(
        {makeWatermarkEntry(postPrepareWatermarkTs),
         makeCheckpointEntry(
             postPrepareWatermarkTs,
             {{.uuid = _uuid,
               .metadata = CollectionReplicatedMetadata{
                   .sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1},
                   .hash = kDoc1Hash}}})}));
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});

    const OplogEntry commit = makePreparedCommitEntry(
        prepare.getOpTime(),
        // The validator adopts this arbitrary size and count blindly.
        {makeCommitMetadata(_uuid, CollectionSizeCount{.size = 500, .count = 10})});
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    ASSERT_OK(runThroughApplyOplogBatch(
        {commit,
         makeWatermarkEntry(watermarkTs),
         makeCheckpointEntry(
             watermarkTs,
             {{.uuid = _uuid,
               .metadata = CollectionReplicatedMetadata{
                   // TODO(SERVER-138783): Expect a real size and count here.
                   .sizeCount = CollectionSizeCount{.size = kDoc1.objsize() + 500, .count = 11},
                   // TODO(SERVER-138784): Expect a real hash here.
                   .hash = boost::none}}})}));
    expectValidatorMetrics(
        capturer, {.recorded = 2, .evicted = 2, .skipped = 0, .succeeded = 2, .failed = 0});
}

TEST_F(PreparedTransactionHashValidationTest, PreparedTxnOpsAndCommitInSameBatch) {
    otel::metrics::OtelMetricsCapturer capturer;

    const OplogEntry prepare = makeApplyOpsOplogEntry(
        nextOpTime(),
        {makeTxnOp(_nss,
                   _uuid,
                   OpTypeEnum::kInsert,
                   kDoc1,
                   boost::none,
                   RecordId(1),
                   {.sizeCount = {.size = kDoc1.objsize(), .count = 1}, .hash = kDoc1Hash})},
        sessionInfo(),
        Date_t::now(),
        {StmtId(0)},
        OpTime(),
        /*multiOpType=*/boost::none,
        ApplyOpsType::kPrepare);
    const OplogEntry commit = makePreparedCommitEntry(
        prepare.getOpTime(),
        {makeCommitMetadata(_uuid, CollectionSizeCount{.size = kDoc1.objsize(), .count = 1})});
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    ASSERT_OK(runThroughApplyOplogBatch(
        {prepare,
         commit,
         makeWatermarkEntry(watermarkTs),
         makeCheckpointEntry(
             watermarkTs,
             {{.uuid = _uuid,
               .metadata = CollectionReplicatedMetadata{
                   .sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1},
                   // TODO(SERVER-138784): Expect a real hash here.
                   .hash = boost::none}}})}));
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(PreparedTransactionHashValidationTest, AbortedPreparedTxnChangesNothing) {
    otel::metrics::OtelMetricsCapturer capturer;
    const OplogEntry prepare =
        makeApplyOpsOplogEntry(nextOpTime(),
                               {makeTxnOp(_nss,
                                          _uuid,
                                          OpTypeEnum::kInsert,
                                          kDoc1,
                                          boost::none,
                                          RecordId(3),
                                          {.sizeCount = {.size = kDoc1.objsize(), .count = 1},
                                           .hash = computeDocValidationHash(kDoc1)})},
                               sessionInfo(),
                               Date_t::now(),
                               {StmtId(0)},
                               OpTime(),
                               /*multiOpType=*/boost::none,
                               ApplyOpsType::kPrepare);
    ASSERT_OK(runThroughApplyOplogBatch({prepare}));

    const auto readSessionRecord = [this] {
        BSONObjBuilder bob;
        bob.append("_id", _lsid.toBSON());
        const auto id = bob.obj();
        Lock::GlobalLock lk(_opCtx.get(), MODE_IS);
        return getStorageInterface()
            ->findById(_opCtx.get(),
                       NamespaceString::kSessionTransactionsTableNamespace,
                       id.firstElement())
            .getValue();
    };
    ASSERT_EQUALS(readSessionRecord().getField("state").str(), "prepared");

    const OplogEntry abort =
        makeCommandOplogEntryWithSessionInfoAndStmtIds(nextOpTime(),
                                                       _nss,
                                                       BSON("abortTransaction" << 1),
                                                       _lsid,
                                                       _txnNum,
                                                       {StmtId(1)},
                                                       prepare.getOpTime());
    const OplogEntry doc2Insert = makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss2, _uuid2, kDoc2, RecordId(1), computeDocValidationHash(kDoc2));
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    ASSERT_OK(runThroughApplyOplogBatch(
        {abort,
         doc2Insert,
         makeWatermarkEntry(watermarkTs),
         // _uuid is not present in the checkpoint.
         makeCheckpointEntry(
             watermarkTs,
             {{.uuid = _uuid2,
               .metadata = CollectionReplicatedMetadata{
                   .sizeCount = CollectionSizeCount{.size = kDoc2.objsize(), .count = 1},
                   .hash = computeDocValidationHash(kDoc2)}}})}));
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
    ASSERT_EQUALS(readSessionRecord().getField("state").str(), "aborted");
}

TEST_F(PreparedTransactionHashValidationTest, MultiNamespacePreparedTxnChangesEachCollection) {
    std::vector<OplogEntry> baseline;
    baseline.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    const Timestamp baselineWatermarkTs = nextOpTime().getTimestamp();
    baseline.push_back(makeWatermarkEntry(baselineWatermarkTs));
    baseline.push_back(makeCheckpointEntry(
        baselineWatermarkTs,
        {{.uuid = _uuid,
          .metadata = CollectionReplicatedMetadata{
              .sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1},
              .hash = kDoc1Hash}}}));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(baseline)));

    otel::metrics::OtelMetricsCapturer capturer;

    const BSONObj docY = BSON("_id" << 1 << "y" << 1);
    const BSONObj docYUpdated = BSON("_id" << 1 << "y" << 1 << "z" << 1);
    const OplogEntry prepare = makeApplyOpsOplogEntry(
        nextOpTime(),
        {makeTxnOp(_nss,
                   _uuid,
                   OpTypeEnum::kDelete,
                   BSON("_id" << 1),
                   boost::none,
                   RecordId(1),
                   {.sizeCount = {.size = -kDoc1.objsize(), .count = -1}, .hash = kDoc1Hash}),
         makeTxnOp(_nss,
                   _uuid,
                   OpTypeEnum::kInsert,
                   kDoc2,
                   boost::none,
                   RecordId(2),
                   {.sizeCount = {.size = kDoc2.objsize(), .count = 1}, .hash = kDoc2Hash}),
         makeTxnOp(_nss2,
                   _uuid2,
                   OpTypeEnum::kInsert,
                   docY,
                   boost::none,
                   RecordId(1),
                   {.sizeCount = {.size = docY.objsize(), .count = 1},
                    .hash = computeDocValidationHash(docY)}),
         makeTxnOp(_nss2,
                   _uuid2,
                   OpTypeEnum::kUpdate,
                   docYUpdated,
                   BSON("_id" << 1),
                   RecordId(1),
                   {.sizeCount = {.size = docYUpdated.objsize() - docY.objsize(), .count = 0},
                    .hash = computeUpdateValidationHash(docY, docYUpdated)})},
        sessionInfo(),
        Date_t::now(),
        {StmtId(0)},
        OpTime(),
        /*multiOpType=*/boost::none,
        ApplyOpsType::kPrepare);
    ASSERT_OK(runThroughApplyOplogBatch({prepare}));

    const OplogEntry commit = makePreparedCommitEntry(
        prepare.getOpTime(),
        {makeCommitMetadata(
             _uuid, CollectionSizeCount{.size = kDoc2.objsize() - kDoc1.objsize(), .count = 0}),
         makeCommitMetadata(_uuid2,
                            CollectionSizeCount{.size = docYUpdated.objsize(), .count = 1})});
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    ASSERT_OK(runThroughApplyOplogBatch(
        {commit,
         makeWatermarkEntry(watermarkTs),
         makeCheckpointEntry(
             watermarkTs,
             {{.uuid = _uuid,
               .metadata =
                   CollectionReplicatedMetadata{
                       .sizeCount = CollectionSizeCount{.size = kDoc2.objsize(), .count = 1},
                       // TODO(SERVER-138784): Expect a real hash here.
                       .hash = boost::none}},
              {.uuid = _uuid2,
               .metadata = CollectionReplicatedMetadata{
                   .sizeCount = CollectionSizeCount{.size = docYUpdated.objsize(), .count = 1},
                   // TODO(SERVER-138784): Expect a real hash here.
                   .hash = boost::none}}})}));
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(PreparedTransactionHashValidationTest, PreparedTxnCommitWithoutApplierPrepare) {
    otel::metrics::OtelMetricsCapturer capturer;

    const OplogEntry prepare = makeApplyOpsOplogEntry(
        nextOpTime(),
        {makeTxnOp(_nss,
                   _uuid,
                   OpTypeEnum::kInsert,
                   kDoc1,
                   boost::none,
                   RecordId(1),
                   {.sizeCount = {.size = kDoc1.objsize(), .count = 1}, .hash = kDoc1Hash})},
        sessionInfo(),
        Date_t::now(),
        {StmtId(0)},
        OpTime(),
        /*multiOpType=*/boost::none,
        ApplyOpsType::kPrepare);
    // Simulate the recovery path which initializes the prepared state of a transaction without
    // using an oplog applier worker thread. The validator does not see this entry.
    ASSERT_OK(
        applyPrepareTransaction(_opCtx.get(),
                                ApplierOperation{&prepare,
                                                 ApplicationInstruction::applyTopLevelPreparedTxnOp,
                                                 std::vector<OplogEntry>{}},
                                OplogApplication::Mode::kSecondary));

    // The validator does see this commit entry.
    const OplogEntry commit = makePreparedCommitEntry(
        prepare.getOpTime(),
        {makeCommitMetadata(_uuid, CollectionSizeCount{.size = kDoc1.objsize(), .count = 1})});
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    ASSERT_OK(runThroughApplyOplogBatch(
        {commit,
         makeWatermarkEntry(watermarkTs),
         makeCheckpointEntry(
             watermarkTs,
             {{.uuid = _uuid,
               .metadata = CollectionReplicatedMetadata{
                   .sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1},
                   .hash = boost::none}}})}));
    //...and successfuly validates it.
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(PreparedTransactionHashValidationTest, PreparedCommitWithHashFoldsIntoBaselineHash) {
    std::vector<OplogEntry> baseline;
    baseline.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    const Timestamp baselineWatermarkTs = nextOpTime().getTimestamp();
    baseline.push_back(makeWatermarkEntry(baselineWatermarkTs));
    baseline.push_back(makeCheckpointEntry(
        baselineWatermarkTs,
        {{.uuid = _uuid,
          .metadata = CollectionReplicatedMetadata{
              .sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1},
              .hash = kDoc1Hash}}}));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(baseline)));

    otel::metrics::OtelMetricsCapturer capturer;

    const OplogEntry prepare = makeApplyOpsOplogEntry(
        nextOpTime(),
        {makeTxnOp(_nss,
                   _uuid,
                   OpTypeEnum::kInsert,
                   kDoc2,
                   boost::none,
                   RecordId(2),
                   {.sizeCount = {.size = kDoc2.objsize(), .count = 1}, .hash = kDoc2Hash})},
        sessionInfo(),
        Date_t::now(),
        {StmtId(0)},
        OpTime(),
        /*multiOpType=*/boost::none,
        ApplyOpsType::kPrepare);
    ASSERT_OK(runThroughApplyOplogBatch({prepare}));

    const OplogEntry commit = makePreparedCommitEntry(
        prepare.getOpTime(),
        {makeCommitMetadata(
            _uuid, CollectionSizeCount{.size = kDoc2.objsize(), .count = 1}, kDoc2Hash)});
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    ASSERT_OK(runThroughApplyOplogBatch(
        {commit,
         makeWatermarkEntry(watermarkTs),
         makeCheckpointEntry(
             watermarkTs,
             {{.uuid = _uuid,
               .metadata = CollectionReplicatedMetadata{
                   .sizeCount =
                       CollectionSizeCount{.size = kDoc1.objsize() + kDoc2.objsize(), .count = 2},
                   .hash = kDoc1Hash ^ kDoc2Hash}}})}));
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(PreparedTransactionHashValidationTest, MultiNamespacePreparedCommitWithMixedHashPresence) {
    std::vector<OplogEntry> baseline;
    baseline.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    baseline.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss2, _uuid2, kDoc1, RecordId(1), kDoc1Hash));
    const Timestamp baselineWatermarkTs = nextOpTime().getTimestamp();
    baseline.push_back(makeWatermarkEntry(baselineWatermarkTs));
    baseline.push_back(makeCheckpointEntry(
        baselineWatermarkTs,
        {{.uuid = _uuid,
          .metadata =
              CollectionReplicatedMetadata{
                  .sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1},
                  .hash = kDoc1Hash}},
         {.uuid = _uuid2,
          .metadata = CollectionReplicatedMetadata{
              .sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1},
              .hash = kDoc1Hash}}}));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(baseline)));

    otel::metrics::OtelMetricsCapturer capturer;

    const OplogEntry prepare = makeApplyOpsOplogEntry(
        nextOpTime(),
        {makeTxnOp(_nss,
                   _uuid,
                   OpTypeEnum::kInsert,
                   kDoc2,
                   boost::none,
                   RecordId(2),
                   {.sizeCount = {.size = kDoc2.objsize(), .count = 1}, .hash = kDoc2Hash}),
         makeTxnOp(_nss2,
                   _uuid2,
                   OpTypeEnum::kInsert,
                   kDoc2,
                   boost::none,
                   RecordId(2),
                   {.sizeCount = {.size = kDoc2.objsize(), .count = 1}, .hash = kDoc2Hash})},
        sessionInfo(),
        Date_t::now(),
        {StmtId(0)},
        OpTime(),
        /*multiOpType=*/boost::none,
        ApplyOpsType::kPrepare);
    ASSERT_OK(runThroughApplyOplogBatch({prepare}));

    const OplogEntry commit = makePreparedCommitEntry(
        prepare.getOpTime(),
        {makeCommitMetadata(
             _uuid, CollectionSizeCount{.size = kDoc2.objsize(), .count = 1}, kDoc2Hash),
         makeCommitMetadata(_uuid2, CollectionSizeCount{.size = kDoc2.objsize(), .count = 1})});
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    ASSERT_OK(runThroughApplyOplogBatch(
        {commit,
         makeWatermarkEntry(watermarkTs),
         makeCheckpointEntry(
             watermarkTs,
             {{.uuid = _uuid,
               .metadata =
                   CollectionReplicatedMetadata{
                       .sizeCount = CollectionSizeCount{.size = kDoc1.objsize() + kDoc2.objsize(),
                                                        .count = 2},
                       .hash = kDoc1Hash ^ kDoc2Hash}},
              {.uuid = _uuid2,
               .metadata = CollectionReplicatedMetadata{
                   .sizeCount =
                       CollectionSizeCount{.size = kDoc1.objsize() + kDoc2.objsize(), .count = 2},
                   .hash = boost::none}}})}));
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}


TEST_F(SingleWorkerCheckpointValidationTest,
       CheckpointValidatesGroupedInsertsWithInterleavedWatermark) {
    unittest::ServerParameterGuard fassertOnPerCollectionContinuousInternodeValidationFailure(
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true);

    const NamespaceString nss = NamespaceString::createNamespaceString_forTest(
        "test.checkpointGroupedInsertsInterleavedWatermark");
    createCollection(_opCtx.get(), nss, {});
    const UUID uuid = getCollectionUUID(_opCtx.get(), nss);

    const BSONObj doc1 = BSON("_id" << 1 << "x" << 10);
    const BSONObj doc2 = BSON("_id" << 2 << "x" << 20);
    const BSONObj doc3 = BSON("_id" << 3 << "x" << 30);

    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdAndSizeMetadata(
        nextOpTime(), nss, uuid, doc1, RecordId(1)));
    oplog.push_back(makeInsertOplogEntryWithRecordIdAndSizeMetadata(
        nextOpTime(), nss, uuid, doc2, RecordId(2)));
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    oplog.push_back(makeWatermarkEntry(watermarkTs));
    oplog.push_back(makeInsertOplogEntryWithRecordIdAndSizeMetadata(
        nextOpTime(), nss, uuid, doc3, RecordId(3)));
    oplog.push_back(makeCheckpointEntry(
        watermarkTs,
        {{.uuid = uuid,
          .metadata = CollectionReplicatedMetadata{
              .sizeCount = CollectionSizeCount{.size = doc1.objsize() + doc2.objsize(), .count = 2},
              .hash = boost::none}}}));

    // By using exactly one worker thread, the first two inserts are grouped and the grouped insert
    // oplog application path is exercised. The watermark delimits the insert group, so the
    // checkpoint at the watermark must validate against only the first two inserts.
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

TEST_F(CheckpointValidationTest, TwoWatermarksTwoCheckpointsValidateCumulativeDeltas) {
    unittest::ServerParameterGuard fassertOnPerCollectionContinuousInternodeValidationFailure(
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true);

    const NamespaceString nss = NamespaceString::createNamespaceString_forTest(
        "test.checkpointTwoWatermarksTwoCheckpoints");
    createCollection(_opCtx.get(), nss, {});
    const UUID uuid = getCollectionUUID(_opCtx.get(), nss);

    const BSONObj doc1 = BSON("_id" << 1);
    const BSONObj doc2 = BSON("_id" << 2 << "x" << 100);
    const BSONObj doc3 = BSON("_id" << 3 << "x" << 200);

    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdAndSizeMetadata(
        nextOpTime(), nss, uuid, doc1, RecordId(1)));
    oplog.push_back(makeInsertOplogEntryWithRecordIdAndSizeMetadata(
        nextOpTime(), nss, uuid, doc2, RecordId(2)));
    const Timestamp firstWatermarkTs = nextOpTime().getTimestamp();
    oplog.push_back(makeWatermarkEntry(firstWatermarkTs));
    oplog.push_back(makeCheckpointEntry(
        firstWatermarkTs,
        {{.uuid = uuid,
          .metadata = CollectionReplicatedMetadata{
              .sizeCount = CollectionSizeCount{.size = doc1.objsize() + doc2.objsize(), .count = 2},
              .hash = boost::none}}}));
    oplog.push_back(makeInsertOplogEntryWithRecordIdAndSizeMetadata(
        nextOpTime(), nss, uuid, doc3, RecordId(3)));
    const Timestamp secondWatermarkTs = nextOpTime().getTimestamp();
    oplog.push_back(makeWatermarkEntry(secondWatermarkTs));
    oplog.push_back(makeCheckpointEntry(
        secondWatermarkTs,
        {{.uuid = uuid,
          .metadata = CollectionReplicatedMetadata{
              .sizeCount =
                  CollectionSizeCount{.size = doc1.objsize() + doc2.objsize() + doc3.objsize(),
                                      .count = 3},
              .hash = boost::none}}}));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

TEST_F(CheckpointValidationTest, TwoWatermarksCheckpointForFirstOnly) {
    unittest::ServerParameterGuard fassertOnPerCollectionContinuousInternodeValidationFailure(
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true);

    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest("test.checkpointTwoWatermarksOneCheckpoint");
    createCollection(_opCtx.get(), nss, {});
    const UUID uuid = getCollectionUUID(_opCtx.get(), nss);

    const BSONObj doc1 = BSON("_id" << 1);

    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdAndSizeMetadata(
        nextOpTime(), nss, uuid, doc1, RecordId(1)));
    const Timestamp firstWatermarkTs = nextOpTime().getTimestamp();
    oplog.push_back(makeWatermarkEntry(firstWatermarkTs));
    oplog.push_back(makeCheckpointEntry(
        firstWatermarkTs,
        {{.uuid = uuid,
          .metadata = CollectionReplicatedMetadata{
              .sizeCount = CollectionSizeCount{.size = doc1.objsize(), .count = 1},
              .hash = boost::none}}}));
    const Timestamp secondWatermarkTs = nextOpTime().getTimestamp();
    // Second watermark is not validated yet because there is no corresponding checkpoint.
    oplog.push_back(makeWatermarkEntry(secondWatermarkTs));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

TEST_F(CheckpointValidationTest, TwoWatermarksNoCheckpointsPasses) {
    unittest::ServerParameterGuard fassertOnPerCollectionContinuousInternodeValidationFailure(
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true);

    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest("test.checkpointTwoWatermarksNoCheckpoints");
    createCollection(_opCtx.get(), nss, {});
    const UUID uuid = getCollectionUUID(_opCtx.get(), nss);

    const BSONObj doc1 = BSON("_id" << 1);

    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdAndSizeMetadata(
        nextOpTime(), nss, uuid, doc1, RecordId(1)));
    // We can see multiple consecutive watermarks if the primary faults after writing a watermark
    // but before writing the checkpoint, then restarts and is signalled to checkpoint again.
    oplog.push_back(makeWatermarkEntry(nextOpTime().getTimestamp()));
    oplog.push_back(makeWatermarkEntry(nextOpTime().getTimestamp()));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

TEST_F(CheckpointValidationTest, CheckpointValidatesDroppedCollection) {
    unittest::ServerParameterGuard fassertOnPerCollectionContinuousInternodeValidationFailure(
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true);

    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest("test.checkpointDropped");
    const NsAndUUID coll{.nss = nss, .uuid = UUID::gen()};

    {
        std::vector<OplogEntry> createOplog;
        createOplog.push_back(makeCreateOplogEntry(nextOpTime().getTimestamp(), coll));
        ASSERT_OK(runThroughApplyOplogBatch(std::move(createOplog)));
        const Timestamp watermarkTs = nextOpTime().getTimestamp();
        createOplog.push_back(makeWatermarkEntry(watermarkTs));
        createOplog.push_back(
            makeCheckpointEntry(watermarkTs,
                                {{.uuid = coll.uuid,
                                  .metadata = CollectionReplicatedMetadata{
                                      .sizeCount = CollectionSizeCount{.size = 0, .count = 0},
                                      .hash = kEmptyCollectionValidationHash}}}));
        ASSERT_OK(runThroughApplyOplogBatch(std::move(createOplog)));
    }

    {
        std::vector<OplogEntry> dropOplog;
        dropOplog.push_back(makeDropOplogEntry(nextOpTime().getTimestamp(), coll));
        const Timestamp watermarkTs = nextOpTime().getTimestamp();
        dropOplog.push_back(makeWatermarkEntry(watermarkTs));
        dropOplog.push_back(
            makeCheckpointEntry(watermarkTs, {{.uuid = coll.uuid, .metadata = boost::none}}));
        ASSERT_OK(runThroughApplyOplogBatch(std::move(dropOplog)));
    }
}

class CheckpointRenameValidationTest : public CheckpointValidationTest {
protected:
    // Applies the creation of `colls` and a checkpoint covering them.
    void createCollections(const std::vector<NsAndUUID>& colls) {
        std::vector<OplogEntry> oplog;
        for (const auto& coll : colls) {
            oplog.push_back(makeCreateOplogEntry(nextOpTime().getTimestamp(), coll));
        }
        const Timestamp watermarkTs = nextOpTime().getTimestamp();
        oplog.push_back(makeWatermarkEntry(watermarkTs));
        std::vector<CheckpointWriteSpec> writes;
        for (const auto& coll : colls) {
            writes.push_back({.uuid = coll.uuid, .metadata = kEmpty});
        }
        oplog.push_back(makeCheckpointEntry(watermarkTs, writes));
        ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
    }

    // Applies `rename` followed by a checkpoint in which the primary marks `_target` dropped.
    void applyRenameDroppingTarget(OplogEntry rename) {
        std::vector<OplogEntry> oplog;
        oplog.push_back(std::move(rename));
        const Timestamp watermarkTs = nextOpTime().getTimestamp();
        oplog.push_back(makeWatermarkEntry(watermarkTs));
        // The source keeps its UUID, so the primary only writes the dropped target.
        oplog.push_back(
            makeCheckpointEntry(watermarkTs, {{.uuid = _target.uuid, .metadata = boost::none}}));
        ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
    }

    inline static const CollectionReplicatedMetadata kEmpty{
        .sizeCount = CollectionSizeCount{.size = 0, .count = 0},
        .hash = kEmptyCollectionValidationHash};

    const NsAndUUID _source{
        .nss = NamespaceString::createNamespaceString_forTest("test.checkpointRenameSource"),
        .uuid = UUID::gen()};
    const NsAndUUID _target{
        .nss = NamespaceString::createNamespaceString_forTest("test.checkpointRenameTarget"),
        .uuid = UUID::gen()};

private:
    unittest::ServerParameterGuard _enableValidation{
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true};
};

TEST_F(CheckpointRenameValidationTest, CheckpointValidatesCollectionDroppedByRenameDropTarget) {
    createCollections({_source, _target});
    applyRenameDroppingTarget(makeCommandOplogEntry(
        nextOpTime(),
        _source.nss,
        BSON("renameCollection" << _source.nss.ns_forTest() << "to" << _target.nss.ns_forTest()
                                << "stayTemp" << false << "dropTarget" << _target.uuid),
        /*object2=*/boost::none,
        _source.uuid));
}

TEST_F(CheckpointRenameValidationTest,
       CheckpointValidatesCollectionDroppedByRenameDropTargetInApplyOps) {
    createCollections({_source, _target});
    ReplOperation rename;
    rename.setOpType(OpTypeEnum::kCommand);
    rename.setNss(_source.nss.getCommandNS());
    rename.setUuid(_source.uuid);
    rename.setObject(BSON("renameCollection" << _source.nss.ns_forTest() << "to"
                                             << _target.nss.ns_forTest() << "stayTemp" << false
                                             << "dropTarget" << _target.uuid));
    applyRenameDroppingTarget(makeApplyOpsOplogEntry(nextOpTime(),
                                                     {rename},
                                                     OperationSessionInfo{},
                                                     Date_t::now(),
                                                     /*stmtIds=*/{},
                                                     /*prevWriteOpTimeInTransaction=*/boost::none));
}

TEST_F(CheckpointRenameValidationTest, RenameWithoutDropTargetRecordsNoDelta) {
    createCollections({_source});

    // A checkpoint needs a write, so it carries a collection created in the same interval. A delta
    // recorded for the rename would be missing from the checkpoint.
    const NsAndUUID other{
        .nss = NamespaceString::createNamespaceString_forTest("test.checkpointRenameOther"),
        .uuid = UUID::gen()};
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeCommandOplogEntry(nextOpTime(),
                                          _source.nss,
                                          BSON("renameCollection"
                                               << _source.nss.ns_forTest() << "to"
                                               << _target.nss.ns_forTest() << "stayTemp" << false),
                                          /*object2=*/boost::none,
                                          _source.uuid));
    oplog.push_back(makeCreateOplogEntry(nextOpTime().getTimestamp(), other));
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    oplog.push_back(makeWatermarkEntry(watermarkTs));
    oplog.push_back(makeCheckpointEntry(watermarkTs, {{.uuid = other.uuid, .metadata = kEmpty}}));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

using CheckpointValidationDeathTest = CheckpointValidationTest;

TEST_F(CheckpointValidationTest,
       DroppedCollectionRecreatedWithSameUuidDoesNotFailInShardedCluster) {
    unittest::ServerParameterGuard fassertOnPerCollectionContinuousInternodeValidationFailure(
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true);

    serverGlobalParams.clusterRole = {ClusterRole::ShardServer};
    ON_BLOCK_EXIT([] { serverGlobalParams.clusterRole = ClusterRole::None; });

    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest("test.checkpointDroppedRecreatedSharded");
    const NsAndUUID coll{.nss = nss, .uuid = UUID::gen()};

    std::vector<OplogEntry> oplog;
    oplog.push_back(makeCreateOplogEntry(nextOpTime().getTimestamp(), coll));
    oplog.push_back(makeWatermarkEntry(nextOpTime().getTimestamp()));
    oplog.push_back(makeDropOplogEntry(nextOpTime().getTimestamp(), coll));
    oplog.push_back(makeCreateOplogEntry(nextOpTime().getTimestamp(), coll));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

DEATH_TEST_F(CheckpointValidationDeathTest,
             CheckpointValidationFailsWhenStandbyMissingEntry,
             "13626001") {
    unittest::ServerParameterGuard fassertOnPerCollectionContinuousInternodeValidationFailure(
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true);
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    // Oplog contains no replicated metadata deltas, so the standby missed an entry the primary
    // applied.
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeWatermarkEntry(watermarkTs));
    oplog.push_back(makeCheckpointEntry(
        watermarkTs,
        {{.uuid = UUID::gen(),
          .metadata = CollectionReplicatedMetadata{
              .sizeCount = CollectionSizeCount{.size = 999, .count = 999}, .hash = boost::none}}}));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

DEATH_TEST_F(CheckpointValidationDeathTest,
             CheckpointValidationFailsWhenPrimaryMissingEntry,
             "13626006") {
    unittest::ServerParameterGuard fassertOnPerCollectionContinuousInternodeValidationFailure(
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true);

    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest("test.checkpointCrud");
    createCollection(_opCtx.get(), nss, {});
    const UUID uuidA = getCollectionUUID(_opCtx.get(), nss);
    const NamespaceString missingNss =
        NamespaceString::createNamespaceString_forTest("test.checkpointCrudMissing");
    createCollection(_opCtx.get(), missingNss, {});
    const UUID uuidB = getCollectionUUID(_opCtx.get(), missingNss);

    const BSONObj docA = BSON("_id" << 1);
    const BSONObj docB = BSON("_id" << 2);
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdAndSizeMetadata(
        nextOpTime(), nss, uuidA, docA, RecordId(1)));
    oplog.push_back(makeInsertOplogEntryWithRecordIdAndSizeMetadata(
        nextOpTime(), missingNss, uuidB, docB, RecordId(2)));
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    oplog.push_back(makeWatermarkEntry(watermarkTs));
    // Checkpoint is missing an entry for uuidB, so the standby applied an oplog entry the primary
    // did not.
    oplog.push_back(makeCheckpointEntry(
        watermarkTs,
        {{.uuid = uuidA,
          .metadata = CollectionReplicatedMetadata{
              .sizeCount = CollectionSizeCount{.size = docA.objsize(), .count = 1},
              .hash = boost::none}}}));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}


DEATH_TEST_F(CheckpointValidationDeathTest,
             CheckpointValidationFailsOnCrudSizeMismatch,
             "13626005") {
    unittest::ServerParameterGuard fassertOnPerCollectionContinuousInternodeValidationFailure(
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true);

    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest("test.checkpointCrud");
    createCollection(_opCtx.get(), nss, {});
    const UUID uuid = getCollectionUUID(_opCtx.get(), nss);

    const BSONObj doc = BSON("_id" << 1);
    std::vector<OplogEntry> oplog;
    oplog.push_back(
        makeInsertOplogEntryWithRecordIdAndSizeMetadata(nextOpTime(), nss, uuid, doc, RecordId(1)));
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    oplog.push_back(makeWatermarkEntry(watermarkTs));
    // The standby and primary disagree on the size of the collection.
    oplog.push_back(makeCheckpointEntry(
        watermarkTs,
        {{.uuid = uuid,
          .metadata = CollectionReplicatedMetadata{
              .sizeCount = CollectionSizeCount{.size = 999, .count = 1}, .hash = boost::none}}}));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

DEATH_TEST_F(CheckpointValidationDeathTest,
             CheckpointValidationFailsOnCrudCountMismatch,
             "13626005") {
    unittest::ServerParameterGuard fassertOnPerCollectionContinuousInternodeValidationFailure(
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true);

    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest("test.checkpointCrud");
    createCollection(_opCtx.get(), nss, {});
    const UUID uuid = getCollectionUUID(_opCtx.get(), nss);

    const BSONObj doc = BSON("_id" << 1);
    std::vector<OplogEntry> oplog;
    oplog.push_back(
        makeInsertOplogEntryWithRecordIdAndSizeMetadata(nextOpTime(), nss, uuid, doc, RecordId(1)));
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    oplog.push_back(makeWatermarkEntry(watermarkTs));
    // The standby and primary disagree on the count of the collection.
    oplog.push_back(makeCheckpointEntry(
        watermarkTs,
        {{.uuid = uuid,
          .metadata = CollectionReplicatedMetadata{
              .sizeCount = CollectionSizeCount{.size = doc.objsize(), .count = 2},
              .hash = boost::none}}}));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

DEATH_TEST_F(CheckpointHashValidationDeathTest,
             CheckpointValidationFailsOnCrudHashMismatch,
             "13626005") {
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    // The standby and primary agree on size and count but disagree on the hash of the collection.
    appendCheckpoint(oplog,
                     {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1},
                      .hash = kDoc1Hash ^ CollectionHash{1}});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

DEATH_TEST_F(SingleWorkerCheckpointValidationDeathTest,
             CheckpointValidationFailsOnGroupedInsertSizeMismatch,
             "13626005") {
    unittest::ServerParameterGuard fassertOnPerCollectionContinuousInternodeValidationFailure(
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true);

    const NamespaceString nss = NamespaceString::createNamespaceString_forTest(
        "test.checkpointGroupedInsertsInterleavedWatermark");
    createCollection(_opCtx.get(), nss, {});
    const UUID uuid = getCollectionUUID(_opCtx.get(), nss);

    const BSONObj doc1 = BSON("_id" << 1 << "x" << 10);
    const BSONObj doc2 = BSON("_id" << 2 << "x" << 20);
    const BSONObj doc3 = BSON("_id" << 3 << "x" << 30);

    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdAndSizeMetadata(
        nextOpTime(), nss, uuid, doc1, RecordId(1)));
    oplog.push_back(makeInsertOplogEntryWithRecordIdAndSizeMetadata(
        nextOpTime(), nss, uuid, doc2, RecordId(2)));
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    oplog.push_back(makeWatermarkEntry(watermarkTs));
    // The checkpoint is missing the size of the first grouped insert, so the standby and primary
    // disagree on the size of the collection.
    oplog.push_back(makeCheckpointEntry(
        watermarkTs,
        {{.uuid = uuid,
          .metadata = CollectionReplicatedMetadata{
              .sizeCount = CollectionSizeCount{.size = doc2.objsize(), .count = 2},
              .hash = boost::none}}}));
    oplog.push_back(makeInsertOplogEntryWithRecordIdAndSizeMetadata(
        nextOpTime(), nss, uuid, doc3, RecordId(3)));

    // By using exactly one worker thread, the first two inserts are grouped and the grouped insert
    // oplog application path is exercised.
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

DEATH_TEST_F(CheckpointHashValidationDeathTest,
             CheckpointValidationCatchesDivergenceMissedByPerDocumentVerification,
             "13626005") {
    // The primary hashed a document other than the one this node applies. Per-document
    // verification only logs the mismatch, so the checkpoint has to catch it from this node's own
    // hash.
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1UpdatedHash));
    appendCheckpoint(oplog,
                     {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1},
                      .hash = kDoc1UpdatedHash});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

DEATH_TEST_F(CheckpointHashValidationDeathTest,
             CheckpointValidationCatchesUpdateDivergenceMissedByPerDocumentVerification,
             "13626005") {
    // This node applies the update to x: 2, but the primary hashed a post-image with x: 3.
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(makeUpdateOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, kDoc1, BSON("$set" << BSON("x" << 2)), RecordId(1), 0, kUpdateHash));
    appendCheckpoint(oplog,
                     {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1},
                      .hash = kDoc1UpdatedHash});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

DEATH_TEST_F(CheckpointHashValidationDeathTest,
             CheckpointValidationCatchesDeleteDivergenceMissedByPerDocumentVerification,
             "13626005") {
    // This node deletes the document it stored, but the primary hashed a different one.
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(makeDeleteOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), -kDoc1.objsize(), kDoc1UpdatedHash));
    appendCheckpoint(oplog,
                     {.sizeCount = CollectionSizeCount{.size = 0, .count = 0},
                      .hash = kDoc1Hash ^ kDoc1UpdatedHash});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

DEATH_TEST_F(CheckpointHashValidationDeathTest,
             CheckpointValidationCatchesGroupedInsertDivergenceMissedByPerDocumentVerification,
             "13626005") {
    // Only the second of the grouped inserts diverges.
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc2, RecordId(2), kDoc1UpdatedHash));
    appendCheckpoint(
        oplog,
        {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize() + kDoc2.objsize(), .count = 2},
         .hash = kDoc1Hash ^ kDoc1UpdatedHash});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

DEATH_TEST_F(CheckpointHashValidationDeathTest,
             CheckpointValidatesHashWhilePerDocumentVerificationIsDisabled,
             "13626005") {
    unittest::ServerParameterGuard disableContinuousInternodeValidation(
        "disableContinuousInternodeValidation", true);

    // Per-document verification is skipped, but the checkpoint still compares this node's hash.
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1UpdatedHash));
    appendCheckpoint(oplog,
                     {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1},
                      .hash = kDoc1UpdatedHash});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

DEATH_TEST_F(CheckpointHashValidationDeathTest,
             CheckpointValidationFailsWhenEntryWithoutHashLeavesStandbyWithoutHash,
             "13626005") {
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1Hash));
    oplog.push_back(makeInsertOplogEntryWithRecordIdAndSizeMetadata(
        nextOpTime(), _nss, _uuid, kDoc2, RecordId(2)));
    appendCheckpoint(
        oplog,
        {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize() + kDoc2.objsize(), .count = 2},
         .hash = kDoc1Hash});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

DEATH_TEST_F(CheckpointHashValidationDeathTest,
             CheckpointValidationCatchesApplyOpsDivergenceMissedByPerDocumentVerification,
             "13626005") {
    // An applyOps inner op is applied through the same path as a top-level insert, so this node's
    // own hash is recorded for it too.
    const OplogEntry innerInsert = makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        OpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1UpdatedHash);
    std::vector<OplogEntry> oplog;
    oplog.push_back(makeCommandOplogEntry(
        nextOpTime(),
        NamespaceString::kAdminCommandNamespace,
        BSON("applyOps" << BSON_ARRAY(innerInsert.getDurableReplOperation().toBSON())),
        boost::none,
        boost::none));
    appendCheckpoint(oplog,
                     {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1},
                      .hash = kDoc1UpdatedHash});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

DEATH_TEST_F(CheckpointHashValidationDeathTest,
             CheckpointValidationCatchesDivergenceDuringStartup,
             "13626005") {
    // Per-document verification only logs a mismatch during startup, even when fatal.
    unittest::ServerParameterGuard continuousInternodeValidationFatalOnMismatch(
        "continuousInternodeValidationFatalOnMismatch", true);
    ASSERT_OK(ReplicationCoordinator::get(_opCtx.get())->setFollowerMode(MemberState::RS_STARTUP2));

    std::vector<OplogEntry> oplog;
    oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
        nextOpTime(), _nss, _uuid, kDoc1, RecordId(1), kDoc1UpdatedHash));
    appendCheckpoint(oplog,
                     {.sizeCount = CollectionSizeCount{.size = kDoc1.objsize(), .count = 1},
                      .hash = kDoc1UpdatedHash});
    ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
}

DEATH_TEST_F(CheckpointValidationDeathTest,
             CheckpointValidationFailsWhenPrimaryWritesCreatedAndDroppedCollection,
             "13626001") {
    unittest::ServerParameterGuard fassertOnPerCollectionContinuousInternodeValidationFailure(
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true);

    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest("test.checkpointCreatedDroppedWrites");
    const NsAndUUID coll{.nss = nss, .uuid = UUID::gen()};

    std::vector<OplogEntry> createOplog;
    createOplog.push_back(makeCreateOplogEntry(nextOpTime().getTimestamp(), coll));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(createOplog)));

    std::vector<OplogEntry> dropOplog;
    dropOplog.push_back(makeDropOplogEntry(nextOpTime().getTimestamp(), coll));
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    dropOplog.push_back(makeWatermarkEntry(watermarkTs));
    // There should be no entry for `uuid` because the collection was created and dropped in the
    // same checkpoint interval.
    dropOplog.push_back(makeCheckpointEntry(
        watermarkTs,
        {{.uuid = coll.uuid,
          .metadata = CollectionReplicatedMetadata{
              .sizeCount = CollectionSizeCount{.size = 0, .count = 0}, .hash = boost::none}}}));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(dropOplog)));
}

DEATH_TEST_F(CheckpointValidationDeathTest,
             CheckpointValidationFailsWhenPrimaryDeletesCreatedAndDroppedCollection,
             "13626002") {
    unittest::ServerParameterGuard fassertOnPerCollectionContinuousInternodeValidationFailure(
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true);

    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest("test.checkpointCreatedDroppedDeletes");
    const NsAndUUID coll{.nss = nss, .uuid = UUID::gen()};

    std::vector<OplogEntry> createOplog;
    createOplog.push_back(makeCreateOplogEntry(nextOpTime().getTimestamp(), coll));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(createOplog)));

    std::vector<OplogEntry> dropOplog;
    dropOplog.push_back(makeDropOplogEntry(nextOpTime().getTimestamp(), coll));
    const Timestamp watermarkTs = nextOpTime().getTimestamp();
    dropOplog.push_back(makeWatermarkEntry(watermarkTs));
    // There should be no entry for `uuid` because the collection was created and dropped in the
    // same checkpoint interval.
    dropOplog.push_back(
        makeCheckpointEntry(watermarkTs, {{.uuid = coll.uuid, .metadata = boost::none}}));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(dropOplog)));
}

DEATH_TEST_F(CheckpointValidationDeathTest,
             CheckpointValidationFailsWhenPrimaryWritesDroppedCollection,
             "13626004") {
    unittest::ServerParameterGuard fassertOnPerCollectionContinuousInternodeValidationFailure(
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true);

    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest("test.checkpointDroppedWrites");
    const NsAndUUID coll{.nss = nss, .uuid = UUID::gen()};

    std::vector<OplogEntry> createOplog;
    createOplog.push_back(makeCreateOplogEntry(nextOpTime().getTimestamp(), coll));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(createOplog)));

    {
        std::vector<OplogEntry> checkpointOplog;
        const Timestamp watermarkTs = nextOpTime().getTimestamp();
        checkpointOplog.push_back(makeWatermarkEntry(watermarkTs));
        checkpointOplog.push_back(
            makeCheckpointEntry(watermarkTs,
                                {{.uuid = coll.uuid,
                                  .metadata = CollectionReplicatedMetadata{
                                      .sizeCount = CollectionSizeCount{.size = 0, .count = 0},
                                      .hash = kEmptyCollectionValidationHash}}}));
        ASSERT_OK(runThroughApplyOplogBatch(std::move(checkpointOplog)));
    }

    {
        std::vector<OplogEntry> dropOplog;
        dropOplog.push_back(makeDropOplogEntry(nextOpTime().getTimestamp(), coll));
        const Timestamp watermarkTs = nextOpTime().getTimestamp();
        dropOplog.push_back(makeWatermarkEntry(watermarkTs));
        // The `.metadata` entry should be boost::none because the collection was dropped across two
        // checkpoints.
        dropOplog.push_back(makeCheckpointEntry(
            watermarkTs,
            {{.uuid = coll.uuid,
              .metadata = CollectionReplicatedMetadata{
                  .sizeCount = CollectionSizeCount{.size = 0, .count = 0}, .hash = boost::none}}}));
        ASSERT_OK(runThroughApplyOplogBatch(std::move(dropOplog)));
    }
}

DEATH_TEST_F(CheckpointValidationDeathTest,
             CheckpointValidationFailsWhenPrimaryOmitsDroppedCollection,
             "13626006") {
    unittest::ServerParameterGuard fassertOnPerCollectionContinuousInternodeValidationFailure(
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true);

    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest("test.checkpointDroppedOmitted");
    const NsAndUUID coll{.nss = nss, .uuid = UUID::gen()};
    // We need two collections so the second checkpoint includes one or more container writes while
    // `coll` is omitted.
    const NamespaceString otherNss =
        NamespaceString::createNamespaceString_forTest("test.checkpointDroppedOmittedOther");
    const NsAndUUID otherColl{.nss = otherNss, .uuid = UUID::gen()};

    std::vector<OplogEntry> createOplog;
    createOplog.push_back(makeCreateOplogEntry(nextOpTime().getTimestamp(), coll));
    createOplog.push_back(makeCreateOplogEntry(nextOpTime().getTimestamp(), otherColl));
    ASSERT_OK(runThroughApplyOplogBatch(std::move(createOplog)));

    {
        std::vector<OplogEntry> checkpointOplog;
        const Timestamp watermarkTs = nextOpTime().getTimestamp();
        checkpointOplog.push_back(makeWatermarkEntry(watermarkTs));
        checkpointOplog.push_back(makeCheckpointEntry(
            watermarkTs,
            {{.uuid = coll.uuid,
              .metadata = CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 0,
                                                                                        .count = 0},
                                                       .hash = kEmptyCollectionValidationHash}},
             {.uuid = otherColl.uuid,
              .metadata = CollectionReplicatedMetadata{
                  .sizeCount = CollectionSizeCount{.size = 0, .count = 0},
                  .hash = kEmptyCollectionValidationHash}}}));
        ASSERT_OK(runThroughApplyOplogBatch(std::move(checkpointOplog)));
    }

    {
        const BSONObj docB = BSON("_id" << 2);
        std::vector<OplogEntry> dropOplog;
        dropOplog.push_back(makeDropOplogEntry(nextOpTime().getTimestamp(), coll));
        dropOplog.push_back(makeInsertOplogEntryWithRecordIdAndSizeMetadata(
            nextOpTime(), otherNss, otherColl.uuid, docB, RecordId(1)));
        const Timestamp watermarkTs = nextOpTime().getTimestamp();
        dropOplog.push_back(makeWatermarkEntry(watermarkTs));
        dropOplog.push_back(makeCheckpointEntry(
            watermarkTs,
            {{.uuid = otherColl.uuid,
              .metadata = CollectionReplicatedMetadata{
                  .sizeCount = CollectionSizeCount{.size = docB.objsize(), .count = 1},
                  .hash = boost::none}}}));
        ASSERT_OK(runThroughApplyOplogBatch(std::move(dropOplog)));
    }
}

TEST_F(CheckpointValidationTest, CheckpointValidationAfterStepdownResetAdoptsCheckpoint) {
    otel::metrics::OtelMetricsCapturer capturer;
    unittest::ServerParameterGuard fassertOnPerCollectionContinuousInternodeValidationFailure(
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true);

    const NamespaceString nss =
        NamespaceString::createNamespaceString_forTest("test.checkpointAfterStepdownReset");
    createCollection(_opCtx.get(), nss, {});
    const UUID uuid = getCollectionUUID(_opCtx.get(), nss);

    const BSONObj doc1 = BSON("_id" << 1);
    const CollectionHash doc1Hash = computeDocValidationHash(doc1);
    {
        std::vector<OplogEntry> oplog;
        oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
            nextOpTime(), nss, uuid, doc1, RecordId(1), doc1Hash));
        const Timestamp watermarkTs = nextOpTime().getTimestamp();
        oplog.push_back(makeWatermarkEntry(watermarkTs));
        oplog.push_back(makeCheckpointEntry(
            watermarkTs,
            {{.uuid = uuid,
              .metadata = CollectionReplicatedMetadata{
                  .sizeCount = CollectionSizeCount{.size = doc1.objsize(), .count = 1},
                  .hash = doc1Hash}}}));
        ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
    }
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});

    oplogApplier->resetCheckpointValidator();

    const BSONObj doc2 = BSON("_id" << 2);
    // Deliberately skew the adopted hash as well as the size. The next checkpoint must use this
    // new baseline rather than retain the pre-reset hash.
    const CollectionHash adoptedHash =
        doc1Hash ^ computeDocValidationHash(doc2) ^ CollectionHash { 1 };
    {
        std::vector<OplogEntry> oplog;
        oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
            nextOpTime(), nss, uuid, doc2, RecordId(2), computeDocValidationHash(doc2)));
        const Timestamp watermarkTs = nextOpTime().getTimestamp();
        oplog.push_back(makeWatermarkEntry(watermarkTs));
        // The validator adopts this checkpoint without validating it.
        oplog.push_back(makeCheckpointEntry(
            watermarkTs,
            {{.uuid = uuid,
              .metadata = CollectionReplicatedMetadata{
                  .sizeCount = CollectionSizeCount{.size = doc1.objsize() + doc2.objsize() + 100,
                                                   .count = 2},
                  .hash = adoptedHash}}}));
        ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
    }
    expectValidatorMetrics(
        capturer, {.recorded = 2, .evicted = 2, .skipped = 1, .succeeded = 1, .failed = 0});

    const BSONObj doc3 = BSON("_id" << 3);
    const CollectionHash doc3Hash = computeDocValidationHash(doc3);
    {
        std::vector<OplogEntry> oplog;
        oplog.push_back(makeInsertOplogEntryWithRecordIdSizeMetadataAndHash(
            nextOpTime(), nss, uuid, doc3, RecordId(3), doc3Hash));
        const Timestamp watermarkTs = nextOpTime().getTimestamp();
        oplog.push_back(makeWatermarkEntry(watermarkTs));
        oplog.push_back(makeCheckpointEntry(
            watermarkTs,
            {{.uuid = uuid,
              .metadata = CollectionReplicatedMetadata{
                  .sizeCount = CollectionSizeCount{.size = doc1.objsize() + doc2.objsize() +
                                                       doc3.objsize() + 100,
                                                   .count = 3},
                  .hash = adoptedHash ^ doc3Hash}}}));
        ASSERT_OK(runThroughApplyOplogBatch(std::move(oplog)));
    }
    expectValidatorMetrics(
        capturer, {.recorded = 3, .evicted = 3, .skipped = 1, .succeeded = 2, .failed = 0});
}

}  // namespace
}  // namespace repl
}  // namespace mongo
