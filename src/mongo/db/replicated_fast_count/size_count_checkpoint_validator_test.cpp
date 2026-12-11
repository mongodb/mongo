// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/replicated_fast_count/size_count_checkpoint_validator.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/repl/apply_ops_command_info.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/oplog_entry_test_helpers.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/replication_coordinator_mock.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_test_helpers.h"
#include "mongo/db/replicated_fast_count/size_count_checkpoint_flusher.h"
#include "mongo/db/replicated_fast_count/size_count_store.h"
#include "mongo/db/replicated_fast_count/size_count_timestamp_store.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/db/shard_role/shard_catalog/create_collection.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/stdx/thread.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/log_capture.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/concurrency/notification.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/uuid.h"

#include <algorithm>

namespace mongo {
namespace replicated_fast_count {
namespace {

TEST(ValidateCheckpointTest, MatchingCheckpointContentsPass) {
    const UUID uuidA = UUID::gen();
    const UUID uuidB = UUID::gen();
    CheckpointContents expected;
    expected[uuidA] =
        CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 10, .count = 1}};
    expected[uuidB] = boost::none;
    CheckpointContents actual;
    actual[uuidA] =
        CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 10, .count = 1}};
    actual[uuidB] = boost::none;
    validateCheckpoint(expected, actual, ReportingStrategy::kFassert);

    unittest::LogCaptureGuard logs;
    validateCheckpoint(expected, actual, ReportingStrategy::kLogError);
    logs.stop();

    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << 136260)), 0);
}

DEATH_TEST(ValidateCheckpointDeathTest, UnobservedWriteFasserts, "13626001") {
    CheckpointContents expected;
    CheckpointContents actual;
    actual[UUID::gen()] =
        CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 5, .count = 1}};
    validateCheckpoint(expected, actual, ReportingStrategy::kFassert);
}

TEST(ValidateCheckpointTest, UnobservedWriteLogsError) {
    otel::metrics::OtelMetricsCapturer capturer;
    CheckpointContents expected;
    CheckpointContents actual;
    actual[UUID::gen()] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 5, .count = 1}, .hash = CollectionHash{42}};

    unittest::LogCaptureGuard logs;
    validateCheckpoint(expected, actual, ReportingStrategy::kLogError);
    logs.stop();

    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << 13626001)), 1);
    if (capturer.canReadMetrics()) {
        EXPECT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationEntriesValidated),
                  1);
        EXPECT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationHashesValidated),
                  1);
    }
}

DEATH_TEST(ValidateCheckpointDeathTest, UnobservedRemovalFasserts, "13626002") {
    CheckpointContents expected;
    CheckpointContents actual;
    actual[UUID::gen()] = boost::none;
    validateCheckpoint(expected, actual, ReportingStrategy::kFassert);
}

TEST(ValidateCheckpointTest, UnobservedRemovalLogsError) {
    otel::metrics::OtelMetricsCapturer capturer;
    CheckpointContents expected;
    CheckpointContents actual;
    actual[UUID::gen()] = boost::none;

    unittest::LogCaptureGuard logs;
    validateCheckpoint(expected, actual, ReportingStrategy::kLogError);
    logs.stop();

    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << 13626002)), 1);
    if (capturer.canReadMetrics()) {
        EXPECT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationEntriesValidated),
                  1);
        EXPECT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationHashesValidated),
                  0);
    }
}

DEATH_TEST(ValidateCheckpointDeathTest, RemovalForLiveCollectionFasserts, "13626003") {
    const UUID uuid = UUID::gen();
    CheckpointContents expected;
    expected[uuid] =
        CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 5, .count = 1}};
    CheckpointContents actual;
    actual[uuid] = boost::none;
    validateCheckpoint(expected, actual, ReportingStrategy::kFassert);
}

TEST(ValidateCheckpointTest, RemovalForLiveCollectionLogsError) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    CheckpointContents expected;
    expected[uuid] =
        CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 5, .count = 1}};
    CheckpointContents actual;
    actual[uuid] = boost::none;

    unittest::LogCaptureGuard logs;
    validateCheckpoint(expected, actual, ReportingStrategy::kLogError);
    logs.stop();

    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << 13626003)), 1);
    if (capturer.canReadMetrics()) {
        EXPECT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationEntriesValidated),
                  1);
        EXPECT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationHashesValidated),
                  0);
    }
}

DEATH_TEST(ValidateCheckpointDeathTest, WriteForObservedDropFasserts, "13626004") {
    const UUID uuid = UUID::gen();
    CheckpointContents expected;
    expected[uuid] = boost::none;
    CheckpointContents actual;
    actual[uuid] =
        CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 5, .count = 1}};
    validateCheckpoint(expected, actual, ReportingStrategy::kFassert);
}

TEST(ValidateCheckpointTest, WriteForObservedDropLogsError) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    CheckpointContents expected;
    expected[uuid] = boost::none;
    CheckpointContents actual;
    actual[uuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 5, .count = 1}, .hash = CollectionHash{42}};

    unittest::LogCaptureGuard logs;
    validateCheckpoint(expected, actual, ReportingStrategy::kLogError);
    logs.stop();

    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << 13626004)), 1);
    if (capturer.canReadMetrics()) {
        EXPECT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationEntriesValidated),
                  1);
        EXPECT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationHashesValidated),
                  1);
    }
}

DEATH_TEST(ValidateCheckpointDeathTest, SizeMismatchFasserts, "13626005") {
    const UUID uuid = UUID::gen();
    CheckpointContents expected;
    expected[uuid] =
        CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 10, .count = 1}};
    CheckpointContents actual;
    actual[uuid] =
        CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 999, .count = 1}};
    validateCheckpoint(expected, actual, ReportingStrategy::kFassert);
}

TEST(ValidateCheckpointTest, SizeMismatchLogsError) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    CheckpointContents expected;
    expected[uuid] =
        CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 10, .count = 1}};
    CheckpointContents actual;
    actual[uuid] =
        CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 999, .count = 1}};

    unittest::LogCaptureGuard logs;
    validateCheckpoint(expected, actual, ReportingStrategy::kLogError);
    logs.stop();

    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << 13626005)), 1);
    if (capturer.canReadMetrics()) {
        EXPECT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationSuccessCount),
                  0);
        EXPECT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationFailureCount),
                  1);
    }
}

DEATH_TEST(ValidateCheckpointDeathTest, CountMismatchFasserts, "13626005") {
    const UUID uuid = UUID::gen();
    CheckpointContents expected;
    expected[uuid] =
        CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 10, .count = 1}};
    CheckpointContents actual;
    actual[uuid] =
        CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 10, .count = 9}};
    validateCheckpoint(expected, actual, ReportingStrategy::kFassert);
}

TEST(ValidateCheckpointTest, CountMismatchLogsError) {
    const UUID uuid = UUID::gen();
    CheckpointContents expected;
    expected[uuid] =
        CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 10, .count = 1}};
    CheckpointContents actual;
    actual[uuid] =
        CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 10, .count = 9}};

    unittest::LogCaptureGuard logs;
    validateCheckpoint(expected, actual, ReportingStrategy::kLogError);
    logs.stop();

    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << 13626005)), 1);
}

TEST(ValidateCheckpointTest, MatchingHashPasses) {
    const UUID uuid = UUID::gen();
    CheckpointContents expected;
    expected[uuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 10, .count = 1}, .hash = CollectionHash{42}};
    CheckpointContents actual;
    actual[uuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 10, .count = 1}, .hash = CollectionHash{42}};
    validateCheckpoint(expected, actual, ReportingStrategy::kFassert);
}

DEATH_TEST(ValidateCheckpointDeathTest, HashMismatchFasserts, "13626005") {
    const UUID uuid = UUID::gen();
    CheckpointContents expected;
    expected[uuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 10, .count = 1}, .hash = CollectionHash{42}};
    CheckpointContents actual;
    actual[uuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 10, .count = 1}, .hash = CollectionHash{43}};
    validateCheckpoint(expected, actual, ReportingStrategy::kFassert);
}

TEST(ValidateCheckpointTest, HashMismatchLogsError) {
    const UUID uuid = UUID::gen();
    CheckpointContents expected;
    expected[uuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 10, .count = 1}, .hash = CollectionHash{42}};
    CheckpointContents actual;
    actual[uuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 10, .count = 1}, .hash = CollectionHash{43}};

    unittest::LogCaptureGuard logs;
    validateCheckpoint(expected, actual, ReportingStrategy::kLogError);
    logs.stop();

    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << 13626005)), 1);
}

DEATH_TEST(ValidateCheckpointDeathTest, HashAbsentOnStandbyFasserts, "13626005") {
    const UUID uuid = UUID::gen();
    CheckpointContents expected;
    expected[uuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 10, .count = 1}, .hash = boost::none};
    CheckpointContents actual;
    actual[uuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 10, .count = 1}, .hash = CollectionHash{42}};
    validateCheckpoint(expected, actual, ReportingStrategy::kFassert);
}

TEST(ValidateCheckpointTest, HashAbsentOnStandbyLogsError) {
    const UUID uuid = UUID::gen();
    CheckpointContents expected;
    expected[uuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 10, .count = 1}, .hash = boost::none};
    CheckpointContents actual;
    actual[uuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 10, .count = 1}, .hash = CollectionHash{42}};

    unittest::LogCaptureGuard logs;
    validateCheckpoint(expected, actual, ReportingStrategy::kLogError);
    logs.stop();

    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << 13626005)), 1);
}

DEATH_TEST(ValidateCheckpointDeathTest, HashAbsentOnPrimaryFasserts, "13626005") {
    const UUID uuid = UUID::gen();
    CheckpointContents expected;
    expected[uuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 10, .count = 1}, .hash = CollectionHash{42}};
    CheckpointContents actual;
    actual[uuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 10, .count = 1}, .hash = boost::none};
    validateCheckpoint(expected, actual, ReportingStrategy::kFassert);
}

TEST(ValidateCheckpointTest, HashAbsentOnPrimaryLogsError) {
    const UUID uuid = UUID::gen();
    CheckpointContents expected;
    expected[uuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 10, .count = 1}, .hash = CollectionHash{42}};
    CheckpointContents actual;
    actual[uuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 10, .count = 1}, .hash = boost::none};

    unittest::LogCaptureGuard logs;
    validateCheckpoint(expected, actual, ReportingStrategy::kLogError);
    logs.stop();

    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << 13626005)), 1);
}

TEST(ValidateCheckpointTest, HashAbsentOnBothPasses) {
    const UUID uuid = UUID::gen();
    CheckpointContents expected;
    expected[uuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 10, .count = 1}, .hash = boost::none};
    CheckpointContents actual = expected;
    validateCheckpoint(expected, actual, ReportingStrategy::kFassert);
}

TEST(ValidateCheckpointTest, ValidationCountsMetrics) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID hashedUuid = UUID::gen();
    const UUID plainUuid = UUID::gen();
    const UUID droppedUuid = UUID::gen();

    CheckpointContents expected;
    expected[hashedUuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 10, .count = 1}, .hash = CollectionHash{42}};
    expected[plainUuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 20, .count = 2}, .hash = boost::none};
    expected[droppedUuid] = boost::none;

    CheckpointContents actual;
    actual[hashedUuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 10, .count = 1}, .hash = CollectionHash{42}};
    actual[plainUuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 20, .count = 2}, .hash = boost::none};
    actual[droppedUuid] = boost::none;

    validateCheckpoint(expected, actual, ReportingStrategy::kFassert);

    if (capturer.canReadMetrics()) {
        EXPECT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationEntriesValidated),
                  3);
        EXPECT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationHashesValidated),
                  1);
    }
}

TEST(ValidateCheckpointTest, HashMismatchCountsHashComparisons) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID mismatchedHashUuid = UUID::gen();
    const UUID absentHashUuid = UUID::gen();

    CheckpointContents expected;
    expected[mismatchedHashUuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 10, .count = 1}, .hash = CollectionHash{42}};
    // This expected hash does not increment the number of hashes validated because the hash is not
    // present in the actual checkpoint, i.e., the primary's checkpoint.
    expected[absentHashUuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 20, .count = 2}, .hash = CollectionHash{43}};

    CheckpointContents actual;
    actual[mismatchedHashUuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 10, .count = 1}, .hash = CollectionHash{43}};
    actual[absentHashUuid] = CollectionReplicatedMetadata{
        .sizeCount = CollectionSizeCount{.size = 20, .count = 2}, .hash = boost::none};

    unittest::LogCaptureGuard logs;
    validateCheckpoint(expected, actual, ReportingStrategy::kLogError);
    logs.stop();

    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << 13626005)), 2);
    if (capturer.canReadMetrics()) {
        // The number of entries validated is incremented regardless of validation passing.
        EXPECT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationEntriesValidated),
                  2);
        EXPECT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationHashesValidated),
                  1);
    }
}

DEATH_TEST(ValidateCheckpointDeathTest, MissingWriteFasserts, "13626006") {
    const UUID uuid = UUID::gen();
    CheckpointContents expected;
    expected[uuid] =
        CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 10, .count = 1}};
    CheckpointContents actual;
    validateCheckpoint(expected, actual, ReportingStrategy::kFassert);
}

TEST(ValidateCheckpointTest, MissingWriteLogsError) {
    const UUID uuid = UUID::gen();
    CheckpointContents expected;
    expected[uuid] =
        CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 10, .count = 1}};
    CheckpointContents actual;

    unittest::LogCaptureGuard logs;
    validateCheckpoint(expected, actual, ReportingStrategy::kLogError);
    logs.stop();

    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << 13626006)), 1);
}

DEATH_TEST(ValidateCheckpointDeathTest, MissingRemovalFasserts, "13626006") {
    const UUID uuid = UUID::gen();
    CheckpointContents expected;
    expected[uuid] = boost::none;
    CheckpointContents actual;
    validateCheckpoint(expected, actual, ReportingStrategy::kFassert);
}

TEST(ValidateCheckpointTest, MissingRemovalLogsError) {
    const UUID uuid = UUID::gen();
    CheckpointContents expected;
    expected[uuid] = boost::none;
    CheckpointContents actual;

    unittest::LogCaptureGuard logs;
    validateCheckpoint(expected, actual, ReportingStrategy::kLogError);
    logs.stop();

    EXPECT_EQ(logs.countBSONContainingSubset(BSON("id" << 13626006)), 1);
}

using test_helpers::getLatestApplyOpsForFastCountStore;
using test_helpers::getOplogEntriesMatching;
using test_helpers::makeCheckpointEntry;
using test_helpers::makeWatermarkEntry;

class CheckpointOplogParsingTest : public CatalogTestFixture {
public:
    Options makeServiceContextOptions() override {
        return CatalogTestFixture::makeServiceContextOptions().setPersistenceProvider(
            std::make_unique<test_helpers::ReplicatedFastCountTestPersistenceProvider>());
    }

protected:
    void setUp() override {
        CatalogTestFixture::setUp();

        test_helpers::registerOpObserverForTest(getServiceContext());

        auto stores = test_helpers::createContainerFastCountStores(operationContext());
        sizeCountStore = std::move(stores.sizeCountStore);
        timestampStore = std::move(stores.timestampStore);

        ASSERT_OK(createCollection(
            operationContext(), userNss.dbName(), BSON("create" << userNss.coll())));
    }

    void insertUserDoc(const BSONObj& doc) {
        auto coll =
            acquireCollection(operationContext(),
                              CollectionAcquisitionRequest::fromOpCtx(
                                  operationContext(), userNss, AcquisitionPrerequisites::kWrite),
                              MODE_IX);
        WriteUnitOfWork wuow(operationContext(), WriteUnitOfWork::nonAtomicGroup);
        ASSERT_OK(Helpers::insert(operationContext(), coll.getCollectionPtr(), doc));
        wuow.commit();
    }

    std::unique_ptr<SizeCountStore> sizeCountStore;
    std::unique_ptr<SizeCountTimestampStore> timestampStore;

    const NamespaceString userNss =
        NamespaceString::createNamespaceString_forTest("checkpoint_validator_test", "userColl");
};

TEST_F(CheckpointOplogParsingTest, ClassifiesEntriesOnRealOplog) {
    // Write a user write, a checkpoint, and a watermark to the oplog.
    insertUserDoc(BSON("_id" << 0 << "x" << 0));
    const OplogScanResult batch{
        .deltas = {{UUID::gen(),
                    ReplicatedMetadataDelta{
                        .metadata = {.sizeCount = CollectionSizeCount{.size = 30, .count = 2}}}}},
        .lastTimestamp = Timestamp(1, 2)};
    ASSERT_TRUE(
        flusher::flush(operationContext(), *sizeCountStore, *timestampStore, batch).has_value());
    flusher::writeWatermark(operationContext());

    const std::vector<repl::OplogEntry> checkpointEntries =
        getOplogEntriesMatching(operationContext(), [](const repl::OplogEntry& entry) {
            return tryParseCheckpoint(entry).has_value();
        });
    ASSERT_EQ(checkpointEntries.size(), 1);
    EXPECT_EQ(checkpointEntries.front().getOpType(), repl::OpTypeEnum::kCommand);
    EXPECT_EQ(checkpointEntries.front().getCommandType(), repl::CommandTypeEnum::kApplyOps);

    const std::vector<repl::OplogEntry> watermarkEntries =
        getOplogEntriesMatching(operationContext(), [](const repl::OplogEntry& entry) {
            return entry.getOpType() == repl::OpTypeEnum::kNoop &&
                entry.getObject()["msg"].valueStringData() == kWatermarkMsg;
        });
    ASSERT_EQ(watermarkEntries.size(), 1);
    EXPECT_FALSE(tryParseCheckpoint(watermarkEntries.front()).has_value());

    const std::vector<repl::OplogEntry> insertEntries =
        getOplogEntriesMatching(operationContext(), [](const repl::OplogEntry& entry) {
            return entry.getOpType() == repl::OpTypeEnum::kInsert;
        });
    ASSERT_EQ(insertEntries.size(), 1);
    EXPECT_FALSE(tryParseCheckpoint(insertEntries.front()).has_value());

    const Timestamp watermarkTs = watermarkEntries.front().getTimestamp();
    BSONArrayBuilder innerOpsBuilder;
    innerOpsBuilder.append(BSON("op" << "i"
                                     << "ns" << userNss.ns_forTest() << "ui" << UUID::gen() << "o"
                                     << BSON("_id" << 1)));
    const repl::OplogEntry userApplyOps = repl::DurableOplogEntry{repl::DurableOplogEntryParams{
        .opTime = repl::OpTime(Timestamp(watermarkTs.getSecs(), watermarkTs.getInc() + 1), 1),
        .opType = repl::OpTypeEnum::kCommand,
        .nss = NamespaceString::createNamespaceString_forTest("admin", "$cmd"),
        .oField = BSON("applyOps" << innerOpsBuilder.arr()),
        .wallClockTime = Date_t::now(),
    }};
    test_helpers::writeToOplog(operationContext(), userApplyOps);

    EXPECT_FALSE(tryParseCheckpoint(userApplyOps).has_value());

    const std::vector<repl::OplogEntry> userApplyOpsEntries =
        getOplogEntriesMatching(operationContext(), [](const repl::OplogEntry& entry) {
            return entry.getCommandType() == repl::CommandTypeEnum::kApplyOps &&
                !tryParseCheckpoint(entry).has_value();
        });
    ASSERT_EQ(userApplyOpsEntries.size(), 1);
}

TEST_F(CheckpointOplogParsingTest, ParseCheckpointReadsRealFlushedCheckpoints) {
    const UUID uuidA = UUID::gen();
    const UUID uuidB = UUID::gen();

    {
        const OplogScanResult batch{
            .deltas = {{uuidA,
                        ReplicatedMetadataDelta{
                            .metadata = {.sizeCount = CollectionSizeCount{.size = 30, .count = 2},
                                         .hash = CollectionHash{12345}}}},
                       {uuidB,
                        ReplicatedMetadataDelta{
                            .metadata = {.sizeCount =
                                             CollectionSizeCount{.size = 50, .count = 5}}}}},
            .lastTimestamp = Timestamp(1, 1)};
        // Use flush() so we parse the actual oplog entry written in production.
        ASSERT_TRUE(flusher::flush(operationContext(), *sizeCountStore, *timestampStore, batch)
                        .has_value());

        const repl::OplogEntry entry = getLatestApplyOpsForFastCountStore(operationContext());
        const boost::optional<ParsedCheckpoint> checkpoint = tryParseCheckpoint(entry);
        const ParsedCheckpoint expected{
            .checkpoint = {{uuidA,
                            CollectionReplicatedMetadata{
                                .sizeCount = CollectionSizeCount{.size = 30, .count = 2},
                                .hash = CollectionHash{12345}}},
                           {uuidB,
                            CollectionReplicatedMetadata{
                                .sizeCount = CollectionSizeCount{.size = 50, .count = 5}}}},
            .validAsOf = *batch.lastTimestamp,
            .ts = entry.getTimestamp()};
        ASSERT_TRUE(checkpoint.has_value());
        EXPECT_EQ(*checkpoint, expected);
    }

    {
        const OplogScanResult batch{
            .deltas = {{uuidA,
                        ReplicatedMetadataDelta{
                            .metadata = {.sizeCount = CollectionSizeCount{.size = 30, .count = 2},
                                         .hash = CollectionHash{5}}}},
                       {uuidB,
                        ReplicatedMetadataDelta{
                            .metadata = {.sizeCount =
                                             CollectionSizeCount{.size = 50, .count = 5}}}}},
            .lastTimestamp = Timestamp(1, 2)};
        ASSERT_TRUE(flusher::flush(operationContext(), *sizeCountStore, *timestampStore, batch)
                        .has_value());

        const repl::OplogEntry entry = getLatestApplyOpsForFastCountStore(operationContext());
        const boost::optional<ParsedCheckpoint> checkpoint = tryParseCheckpoint(entry);
        const ParsedCheckpoint expected{
            .checkpoint = {{uuidA,
                            CollectionReplicatedMetadata{
                                .sizeCount = CollectionSizeCount{.size = 60, .count = 4},
                                .hash = CollectionHash{12348}}},
                           {uuidB,
                            CollectionReplicatedMetadata{
                                .sizeCount = CollectionSizeCount{.size = 100, .count = 10}}}},
            .validAsOf = *batch.lastTimestamp,
            .ts = entry.getTimestamp()};
        ASSERT_TRUE(checkpoint.has_value());
        EXPECT_EQ(*checkpoint, expected);
    }

    {
        const OplogScanResult dropBatch{
            .deltas = {{uuidA, ReplicatedMetadataDelta{.state = DDLState::kDropped}}},
            .lastTimestamp = Timestamp(1, 3)};
        ASSERT_TRUE(flusher::flush(operationContext(), *sizeCountStore, *timestampStore, dropBatch)
                        .has_value());

        const repl::OplogEntry entry = getLatestApplyOpsForFastCountStore(operationContext());
        const boost::optional<ParsedCheckpoint> checkpoint = tryParseCheckpoint(entry);
        const ParsedCheckpoint expected{.checkpoint = {{uuidA, boost::none}},
                                        .validAsOf = *dropBatch.lastTimestamp,
                                        .ts = entry.getTimestamp()};
        ASSERT_TRUE(checkpoint.has_value());
        EXPECT_EQ(*checkpoint, expected);
    }
}

TEST_F(CheckpointOplogParsingTest, SplitFlushEntriesAreNotClassifiedAsCheckpoints) {
    otel::metrics::OtelMetricsCapturer capturer;
    unittest::ServerParameterGuard fassertOnPerCollectionContinuousInternodeValidationFailure{
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true};
    // When this server parameter is set to 1, the replicated metadata checkpoint is split into two
    // applyOps entries: one for the metadata store container write, and one for the timestamp store
    // container write.
    unittest::ServerParameterGuard maxOpsPerOplogEntry{
        "maxNumberOfBatchedOperationsInSingleOplogEntry", 1};

    const UUID uuid = UUID::gen();
    const OplogScanResult batch{
        .deltas = {{uuid,
                    ReplicatedMetadataDelta{
                        .metadata = {.sizeCount = CollectionSizeCount{.size = 30, .count = 2}}}}},
        .lastTimestamp = Timestamp(1, 2)};
    ASSERT_TRUE(
        flusher::flush(operationContext(), *sizeCountStore, *timestampStore, batch).has_value());

    const std::vector<repl::OplogEntry> applyOpsEntries =
        getOplogEntriesMatching(operationContext(), [](const repl::OplogEntry& entry) {
            return entry.getCommandType() == repl::CommandTypeEnum::kApplyOps;
        });
    ASSERT_EQ(applyOpsEntries.size(), 2);
    for (const auto& entry : applyOpsEntries) {
        ASSERT_FALSE(tryParseCheckpoint(entry).has_value());
    }

    SizeCountCheckpointValidator validator;
    validator.preprocessOplogEntry(makeWatermarkEntry(*batch.lastTimestamp));
    for (const auto& entry : applyOpsEntries) {
        validator.preprocessOplogEntry(entry);
    }
    validator.mergeAndValidate(
        operationContext(), {}, UUID::gen(), applyOpsEntries.back().getTimestamp());

    if (capturer.canReadMetrics()) {
        // mergeAndValidate() should validate zero checkpoints because no checkpoint oplog entries
        // were found.
        EXPECT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationSuccessCount),
                  0);
        EXPECT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationFailureCount),
                  0);
        // A split checkpoint is not recognized as a checkpoint, so it is not counted as skipped.
        EXPECT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kReplicatedFastCountCheckpointsSkipped),
                  0);
    }
}

using repl::makeCommandOplogEntry;

TEST(ParseCheckpointTest, ContainerInsertMissingValueMasserts) {
    for (const auto& container :
         {ident::kFastCountMetadataStore, ident::kFastCountMetadataStoreTimestamps}) {
        BSONArrayBuilder innerOpsBuilder;
        innerOpsBuilder.append(
            BSON("op" << "ci" << "ns" << NamespaceString::kContainerNamespace.ns_forTest()
                      << "container" << container << "o" << BSON("k" << UUID::gen())));

        const repl::OplogEntry checkpointEntry =
            repl::DurableOplogEntry{repl::DurableOplogEntryParams{
                .opTime = repl::OpTime(Timestamp(1, 1), 1),
                .opType = repl::OpTypeEnum::kCommand,
                .nss = NamespaceString::kAdminCommandNamespace,
                .oField = BSON("applyOps" << innerOpsBuilder.arr()),
                .wallClockTime = Date_t::now(),
            }};

        ASSERT_THROWS_CODE(tryParseCheckpoint(checkpointEntry), DBException, 13647900);
    }
}

TEST(ParseCheckpointTest, EmptyApplyOpsIsNotCheckpoint) {
    const repl::OplogEntry entry = makeCommandOplogEntry(repl::OpTime(Timestamp(10, 1), 1),
                                                         NamespaceString::kAdminCommandNamespace,
                                                         BSON("applyOps" << BSONArray()));
    EXPECT_FALSE(tryParseCheckpoint(entry).has_value());
}

TEST(ParseCheckpointTest, NonApplyOpsCommandIsNotCheckpoint) {
    const repl::OplogEntry entry = repl::DurableOplogEntry{repl::DurableOplogEntryParams{
        .opTime = repl::OpTime(Timestamp(10, 1), 1),
        .opType = repl::OpTypeEnum::kCommand,
        .nss = NamespaceString::kAdminCommandNamespace,
        .oField = BSON("create" << "collection"),
        .wallClockTime = Date_t::now(),
    }};
    EXPECT_FALSE(tryParseCheckpoint(entry).has_value());
}

TEST(ParseCheckpointTest, TimestampStoreFirstReturnsContentsAndValidAsOf) {
    const UUID uuid = UUID::gen();
    const Timestamp validAsOf(5, 2);
    const CollectionReplicatedMetadata metadata{
        .sizeCount = CollectionSizeCount{.size = 30, .count = 2}, .hash = CollectionHash{42}};
    const repl::OplogEntry original = makeCheckpointEntry(validAsOf, {{uuid, metadata}});
    const std::vector<BSONObj> operations =
        repl::ApplyOpsCommandInfo::parse(original.getObject()).getOperations();
    const repl::OplogEntry entry = makeCommandOplogEntry(
        repl::OpTime(Timestamp(10, 1), 1),
        NamespaceString::kAdminCommandNamespace,
        BSON("applyOps" << BSON_ARRAY(operations.back() << operations.front())));

    const boost::optional<ParsedCheckpoint> checkpoint = tryParseCheckpoint(entry);
    const ParsedCheckpoint expected{
        .checkpoint = {{uuid, metadata}}, .validAsOf = validAsOf, .ts = Timestamp(10, 1)};
    ASSERT_TRUE(checkpoint.has_value());
    EXPECT_EQ(*checkpoint, expected);
}

TEST(ParseCheckpointTest, RequiresBothMetadataAndTimestampStoreWrites) {
    const repl::OplogEntry original =
        makeCheckpointEntry(Timestamp(5, 2), {{UUID::gen(), CollectionReplicatedMetadata{}}});
    const std::vector<BSONObj> operations =
        repl::ApplyOpsCommandInfo::parse(original.getObject()).getOperations();

    for (const BSONObj& operation : operations) {
        const repl::OplogEntry entry =
            makeCommandOplogEntry(repl::OpTime(Timestamp(10, 1), 1),
                                  NamespaceString::kAdminCommandNamespace,
                                  BSON("applyOps" << BSON_ARRAY(operation)));
        EXPECT_FALSE(tryParseCheckpoint(entry).has_value());
    }
}

TEST(ParseCheckpointTest, UnrelatedContainerBeforeFastCountWritesIsNotCheckpoint) {
    const repl::OplogEntry original =
        makeCheckpointEntry(Timestamp(5, 2), {{UUID::gen(), CollectionReplicatedMetadata{}}});
    const std::vector<BSONObj> operations =
        repl::ApplyOpsCommandInfo::parse(original.getObject()).getOperations();
    const BSONObj metadataWrite = operations.front();
    const BSONObj timestampWrite = operations.back();
    const BSONObj unrelated =
        BSON("op" << "cd" << "ns" << "admin.$cmd" << "container" << "unrelated"
                  << "o" << BSON("k" << 1LL));
    const repl::OplogEntry entry = makeCommandOplogEntry(
        repl::OpTime(Timestamp(10, 1), 1),
        NamespaceString::kAdminCommandNamespace,
        BSON("applyOps" << BSON_ARRAY(unrelated << metadataWrite << timestampWrite)));
    EXPECT_FALSE(tryParseCheckpoint(entry).has_value());
}

DEATH_TEST(ParseCheckpointDeathTest, UnrelatedContainerAfterMetadataWriteTasserts, "13773602") {
    const repl::OplogEntry original =
        makeCheckpointEntry(Timestamp(5, 2), {{UUID::gen(), CollectionReplicatedMetadata{}}});
    const std::vector<BSONObj> operations =
        repl::ApplyOpsCommandInfo::parse(original.getObject()).getOperations();
    const BSONObj metadataWrite = operations.front();
    const BSONObj unrelated =
        BSON("op" << "cd" << "ns" << "admin.$cmd" << "container" << "unrelated"
                  << "o" << BSON("k" << 1LL));

    const repl::OplogEntry entry =
        makeCommandOplogEntry(repl::OpTime(Timestamp(10, 1), 1),
                              NamespaceString::kAdminCommandNamespace,
                              BSON("applyOps" << BSON_ARRAY(metadataWrite << unrelated)));
    tryParseCheckpoint(entry);
}

DEATH_TEST(ParseCheckpointDeathTest, UnrelatedContainerAfterTimestampWriteTasserts, "13773602") {
    const repl::OplogEntry original =
        makeCheckpointEntry(Timestamp(5, 2), {{UUID::gen(), CollectionReplicatedMetadata{}}});
    const std::vector<BSONObj> operations =
        repl::ApplyOpsCommandInfo::parse(original.getObject()).getOperations();
    const BSONObj timestampWrite = operations.back();
    const BSONObj unrelated =
        BSON("op" << "cd" << "ns" << "admin.$cmd" << "container" << "unrelated"
                  << "o" << BSON("k" << 1LL));

    const repl::OplogEntry entry =
        makeCommandOplogEntry(repl::OpTime(Timestamp(10, 1), 1),
                              NamespaceString::kAdminCommandNamespace,
                              BSON("applyOps" << BSON_ARRAY(timestampWrite << unrelated)));
    tryParseCheckpoint(entry);
}

DEATH_TEST(ParseCheckpointDeathTest, MultipleTimestampStoreWritesTasserts, "13773600") {
    const repl::OplogEntry original =
        makeCheckpointEntry(Timestamp(5, 2), {{UUID::gen(), CollectionReplicatedMetadata{}}});
    std::vector<BSONObj> operations =
        repl::ApplyOpsCommandInfo::parse(original.getObject()).getOperations();
    operations.push_back(operations.back());

    tryParseCheckpoint(makeCommandOplogEntry(repl::OpTime(Timestamp(10, 1), 1),
                                             NamespaceString::kAdminCommandNamespace,
                                             BSON("applyOps" << operations)));
}

DEATH_TEST(ParseCheckpointDeathTest, TimestampStoreValueMissingValidAsOfTasserts, "13773601") {
    const repl::OplogEntry original =
        makeCheckpointEntry(Timestamp(5, 2), {{UUID::gen(), CollectionReplicatedMetadata{}}});
    std::vector<BSONObj> operations =
        repl::ApplyOpsCommandInfo::parse(original.getObject()).getOperations();
    const BSONObj value = BSON("valid-as-of" << 1);
    BSONObjBuilder object;
    object.append("k", 1LL);
    object.appendBinData("v", value.objsize(), BinDataType::BinDataGeneral, value.objdata());
    operations.back() =
        BSON("op" << "ci" << "ns" << "admin.$cmd" << "container"
                  << ident::kFastCountMetadataStoreTimestamps << "o" << object.obj());

    tryParseCheckpoint(makeCommandOplogEntry(repl::OpTime(Timestamp(10, 1), 1),
                                             NamespaceString::kAdminCommandNamespace,
                                             BSON("applyOps" << operations)));
}

DEATH_TEST(ParseCheckpointDeathTest, TimestampContainerDeleteTasserts, "13647901") {
    BSONArrayBuilder innerOpsBuilder;
    innerOpsBuilder.append(BSON(
        "op" << "cd" << "ns" << NamespaceString::kContainerNamespace.ns_forTest() << "container"
             << ident::kFastCountMetadataStoreTimestamps << "o" << BSON("k" << UUID::gen())));

    const repl::OplogEntry checkpointEntry = repl::DurableOplogEntry{repl::DurableOplogEntryParams{
        .opTime = repl::OpTime(Timestamp(1, 1), 1),
        .opType = repl::OpTypeEnum::kCommand,
        .nss = NamespaceString::kAdminCommandNamespace,
        .oField = BSON("applyOps" << innerOpsBuilder.arr()),
        .wallClockTime = Date_t::now(),
    }};

    tryParseCheckpoint(checkpointEntry);
}

DEATH_TEST(ParseCheckpointDeathTest, NonContainerOpInFastCountLedEntryTasserts, "13722400") {
    BSONArrayBuilder innerOpsBuilder;
    const repl::OplogEntry validCheckpoint =
        makeCheckpointEntry(Timestamp(1, 1), {{UUID::gen(), CollectionReplicatedMetadata{}}});
    innerOpsBuilder.append(validCheckpoint.getObject()["applyOps"].Obj().firstElement().Obj());
    innerOpsBuilder.append(BSON("op" << "i"
                                     << "ns" << NamespaceString::kContainerNamespace.ns_forTest()
                                     << "o" << BSON("_id" << 1)));

    const repl::OplogEntry checkpointEntry = repl::DurableOplogEntry{repl::DurableOplogEntryParams{
        .opTime = repl::OpTime(Timestamp(1, 1), 1),
        .opType = repl::OpTypeEnum::kCommand,
        .nss = NamespaceString::kAdminCommandNamespace,
        .oField = BSON("applyOps" << innerOpsBuilder.arr()),
        .wallClockTime = Date_t::now(),
    }};

    tryParseCheckpoint(checkpointEntry);
}

const Timestamp kAdopt{Seconds(50), 0};
const Timestamp kT0{Seconds(100), 0};
const Timestamp kT1{Seconds(200), 0};
const Timestamp kT2{Seconds(250), 0};
const Timestamp kT3{Seconds(300), 0};
const Timestamp kT4{Seconds(350), 0};
const Timestamp kEnd{Seconds(1000), 0};

ValidatorDeltaRecord makeDelta(Timestamp ts, UUID uuid, CollectionSizeCount sizeCount) {
    return {.ts = ts,
            .uuid = uuid,
            .delta = ReplicatedMetadataDelta{.metadata = {.sizeCount = sizeCount}}};
}

CollectionReplicatedMetadata makeSizeCount(CollectionSizeCount sizeCount) {
    return CollectionReplicatedMetadata{.sizeCount = sizeCount};
}

using test_helpers::expectValidatorMetrics;
using test_helpers::makeCheckpointEntry;
using test_helpers::makeRepairNoopEntry;

class SizeCountCheckpointValidatorRecoveryTest : public CatalogTestFixture {
public:
    Options makeServiceContextOptions() override {
        return CatalogTestFixture::makeServiceContextOptions().setPersistenceProvider(
            std::make_unique<test_helpers::ReplicatedFastCountTestPersistenceProvider>());
    }

protected:
    void setUp() override {
        CatalogTestFixture::setUp();

        auto stores = test_helpers::createContainerFastCountStores(operationContext());
        sizeCountStore = std::move(stores.sizeCountStore);
        timestampStore = std::move(stores.timestampStore);
    }

    /**
     * Performs preprocessing on the provided `ops`, then records each delta in `records`, then
     * validates the deltas against the watermark(s)/checkpoint(s) in `ops`.
     */
    void applyBatch(SizeCountCheckpointValidator& validator,
                    const std::vector<repl::OplogEntry>& ops,
                    const std::vector<ValidatorDeltaRecord>& records) {
        for (const auto& entry : ops) {
            validator.preprocessOplogEntry(entry);
        }
        std::vector<ValidatorDeltaRecord> buffer;
        {
            SizeCountCheckpointValidator::ScopedThreadBuffer scopedBuffer(&buffer);
            for (const auto& record : records) {
                SizeCountCheckpointValidator::recordDelta(record.uuid, record.ts, record.delta);
            }
        }
        const auto lastAppliedTs = std::max(ops.empty() ? Timestamp{} : ops.back().getTimestamp(),
                                            records.empty() ? Timestamp{} : records.back().ts);
        validator.mergeAndValidate(operationContext(), {buffer}, oplogUuid, lastAppliedTs);
    }

    std::unique_ptr<SizeCountStore> sizeCountStore;
    std::unique_ptr<SizeCountTimestampStore> timestampStore;

    SizeCountCheckpointValidator validator;
    const UUID oplogUuid = UUID::gen();

    unittest::ServerParameterGuard fassertOnPerCollectionContinuousInternodeValidationFailure{
        "fassertOnPerCollectionContinuousInternodeValidationFailure", true};
};

TEST_F(SizeCountCheckpointValidatorRecoveryTest, HasAdoptionCandidateUntilBaselineAdopted) {
    ASSERT_FALSE(validator.hasAdoptionCandidate());
    // A checkpoint whose watermark was never seen is a candidate until it is processed without
    // adoption.
    validator.preprocessOplogEntry(makeCheckpointEntry(
        kT0, {{UUID::gen(), CollectionReplicatedMetadata{{5, 1}, CollectionHash{3}}}}));
    ASSERT_TRUE(validator.hasAdoptionCandidate());
    validator.mergeAndValidate(operationContext(), {}, oplogUuid, kT0);
    ASSERT_FALSE(validator.hasAdoptionCandidate());
    validator.preprocessOplogEntry(makeWatermarkEntry(kT1));
    ASSERT_FALSE(validator.hasAdoptionCandidate());
    const auto checkpoint = makeCheckpointEntry(
        kT1, {{UUID::gen(), CollectionReplicatedMetadata{{10, 1}, CollectionHash{7}}}});
    validator.preprocessOplogEntry(checkpoint);
    ASSERT_TRUE(validator.hasAdoptionCandidate());
    // A merge for an earlier batch does not process the checkpoint.
    validator.mergeAndValidate(operationContext(), {}, oplogUuid, kT0);
    ASSERT_TRUE(validator.hasAdoptionCandidate());
    validator.mergeAndValidate(operationContext(), {}, oplogUuid, checkpoint.getTimestamp());
    // After adoption, later checkpoints are not candidates.
    const auto nextCheckpoint = makeCheckpointEntry(
        kT4, {{UUID::gen(), CollectionReplicatedMetadata{{20, 2}, CollectionHash{9}}}});
    validator.preprocessOplogEntry(nextCheckpoint);
    ASSERT_FALSE(validator.hasAdoptionCandidate());
    // Reset clears the baseline, so checkpoints in the next secondary term are candidates again.
    validator.reset();
    ASSERT_FALSE(validator.hasAdoptionCandidate());
    validator.preprocessOplogEntry(nextCheckpoint);
    ASSERT_TRUE(validator.hasAdoptionCandidate());
}

TEST_F(SizeCountCheckpointValidatorRecoveryTest, BatchWithNoCheckpointNotAdopted) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    applyBatch(validator,
               /*ops=*/{},
               {{.ts = kT0,
                 .uuid = uuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1}}}}});
    applyBatch(
        validator,
        {makeWatermarkEntry(kT1),
         makeCheckpointEntry(kT1,
                             {{uuid,
                               CollectionReplicatedMetadata{
                                   .sizeCount = CollectionSizeCount{.size = 999, .count = 9}}}})},
        {});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 1, .succeeded = 0, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorRecoveryTest, CheckpointWithoutWatermarkNotAdopted) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    applyBatch(
        validator,
        {makeCheckpointEntry(kT1,
                             {{uuid,
                               CollectionReplicatedMetadata{
                                   .sizeCount = CollectionSizeCount{.size = 10, .count = 1}}}})},
        {});
    // The checkpoint is skipped, and with no watermark nothing is recorded or evicted.
    expectValidatorMetrics(
        capturer, {.recorded = 0, .evicted = 0, .skipped = 1, .succeeded = 0, .failed = 0});
    applyBatch(
        validator,
        {makeWatermarkEntry(kT2),
         makeCheckpointEntry(kT2,
                             {{uuid,
                               CollectionReplicatedMetadata{
                                   .sizeCount = CollectionSizeCount{.size = 999, .count = 9}}}})},
        {});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 2, .succeeded = 0, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorRecoveryTest, SingleCheckpointBatchAdopted) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    test_helpers::insertSizeCountEntry(
        operationContext(),
        *sizeCountStore,
        uuid,
        SizeCountStore::Entry{
            .timestamp = kT2, .size = 10, .count = 1, .hash = CollectionHash{0b0011}});
    applyBatch(validator,
               {makeWatermarkEntry(kT2),
                makeCheckpointEntry(kT2,
                                    {{uuid,
                                      CollectionReplicatedMetadata{
                                          .sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                          .hash = CollectionHash{0b0011}}}})},
               // This delta is ignored.
               {{.ts = kT1,
                 .uuid = uuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 7, .count = 3},
                                  .hash = CollectionHash{0b1111}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 1, .succeeded = 0, .failed = 0});
    applyBatch(
        validator,
        {makeWatermarkEntry(kEnd),
         makeCheckpointEntry(kEnd,
                             {{uuid,
                               CollectionReplicatedMetadata{
                                   .sizeCount = CollectionSizeCount{.size = 15, .count = 1},
                                   .hash = CollectionHash{0b0011} ^ CollectionHash{0b0101}}}})},
        // This delta is not ignored!
        {{.ts = kT3,
          .uuid = uuid,
          .delta = ReplicatedMetadataDelta{
              .metadata = {.sizeCount = CollectionSizeCount{.size = 5, .count = 0},
                           .hash = CollectionHash{0b0101}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 2, .evicted = 2, .skipped = 1, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorRecoveryTest, MultiCheckpointBatchAdopted) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    test_helpers::insertSizeCountEntry(
        operationContext(),
        *sizeCountStore,
        uuid,
        SizeCountStore::Entry{.timestamp = kT2, .size = 60, .count = 6});
    applyBatch(
        validator,
        {makeWatermarkEntry(kT1),
         // This checkpoint is ignored.
         makeCheckpointEntry(kT1,
                             {{uuid,
                               CollectionReplicatedMetadata{
                                   .sizeCount = CollectionSizeCount{.size = 50, .count = 5}}}}),
         makeWatermarkEntry(kT3),
         makeCheckpointEntry(kT3,
                             {{uuid,
                               CollectionReplicatedMetadata{
                                   .sizeCount = CollectionSizeCount{.size = 60, .count = 6}}}})},
        // This delta is also ignored.
        {{.ts = kT2,
          .uuid = uuid,
          .delta = ReplicatedMetadataDelta{
              .metadata = {.sizeCount = CollectionSizeCount{.size = 7, .count = 3}}}}});
    applyBatch(
        validator,
        {makeWatermarkEntry(kEnd),
         makeCheckpointEntry(kEnd,
                             {{uuid,
                               CollectionReplicatedMetadata{
                                   .sizeCount = CollectionSizeCount{.size = 65, .count = 6}}}})},
        {{.ts = kT4,
          .uuid = uuid,
          .delta = ReplicatedMetadataDelta{
              .metadata = {.sizeCount = CollectionSizeCount{.size = 5, .count = 0}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 3, .evicted = 3, .skipped = 2, .succeeded = 1, .failed = 0});
    if (capturer.canReadMetrics()) {
        EXPECT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kReplicatedFastCountValidatorCallCount),
                  2);
        EXPECT_GE(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kReplicatedFastCountValidatorTimeMsTotal),
                  0);
    }
}

TEST_F(SizeCountCheckpointValidatorRecoveryTest, RepairHashSetReplacesPersistentHash) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    test_helpers::insertSizeCountEntry(
        operationContext(),
        *sizeCountStore,
        uuid,
        SizeCountStore::Entry{
            .timestamp = kT1, .size = 10, .count = 1, .hash = CollectionHash{0b0011}});
    applyBatch(validator,
               {makeWatermarkEntry(kT1),
                makeCheckpointEntry(kT1,
                                    {{uuid,
                                      CollectionReplicatedMetadata{
                                          .sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                          .hash = CollectionHash{0b0011}}}})},
               {});
    const std::vector<repl::OplogEntry> ops{
        makeRepairNoopEntry(kT2, uuid, BSON("hSet" << 0b1111LL)),
        makeWatermarkEntry(kT3),
        makeCheckpointEntry(
            kT3,
            {{uuid,
              CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                           .hash = CollectionHash{0b1111}}}})};
    applyBatch(validator, ops, {});
    expectValidatorMetrics(
        capturer, {.recorded = 2, .evicted = 2, .skipped = 1, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorRecoveryTest, SingleCheckpointAdoptedMultipleCollections) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuidA = UUID::gen();
    const UUID uuidB = UUID::gen();
    test_helpers::insertSizeCountEntry(
        operationContext(),
        *sizeCountStore,
        uuidA,
        SizeCountStore::Entry{.timestamp = kT0, .size = 10, .count = 3});
    test_helpers::insertSizeCountEntry(
        operationContext(),
        *sizeCountStore,
        uuidB,
        SizeCountStore::Entry{.timestamp = kT1, .size = 4, .count = 8});
    applyBatch(
        validator,
        {makeWatermarkEntry(kT2),
         makeCheckpointEntry(kT2,
                             {{uuidA,
                               CollectionReplicatedMetadata{
                                   .sizeCount = CollectionSizeCount{.size = 10, .count = 3}}},
                              {uuidB,
                               CollectionReplicatedMetadata{
                                   .sizeCount = CollectionSizeCount{.size = 4, .count = 8}}}})},
        {});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 1, .succeeded = 0, .failed = 0});
    applyBatch(
        validator,
        {makeWatermarkEntry(kEnd),
         makeCheckpointEntry(kEnd,
                             {{uuidA,
                               CollectionReplicatedMetadata{
                                   .sizeCount = CollectionSizeCount{.size = 21, .count = 1}}}})},
        {{.ts = kT3,
          .uuid = uuidA,
          .delta = ReplicatedMetadataDelta{
              .metadata = {.sizeCount = CollectionSizeCount{.size = 11, .count = -2}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 2, .evicted = 2, .skipped = 1, .succeeded = 1, .failed = 0});
}

class SizeCountCheckpointValidatorTest : public SizeCountCheckpointValidatorRecoveryTest {
protected:
    void setUp() override {
        SizeCountCheckpointValidatorRecoveryTest::setUp();

        // `validator` needs to adopt one checkpoint before it can begin performing validation, so
        // we do that here.
        test_helpers::insertSizeCountEntry(
            operationContext(),
            *sizeCountStore,
            adoptUuid,
            SizeCountStore::Entry{.timestamp = kAdopt, .size = 5, .count = 1});
        validator.preprocessOplogEntry(makeWatermarkEntry(kAdopt));
        validator.preprocessOplogEntry(
            makeCheckpointEntry(kAdopt,
                                {{adoptUuid,
                                  CollectionReplicatedMetadata{
                                      .sizeCount = CollectionSizeCount{.size = 5, .count = 1}}}}));
        validator.mergeAndValidate(operationContext(), {}, oplogUuid, kAdopt);
    }

    const UUID adoptUuid = UUID::gen();
};

TEST_F(SizeCountCheckpointValidatorTest, NoWatermarkNoCheckpointPasses) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    applyBatch(validator,
               /*ops=*/{},
               std::vector<ValidatorDeltaRecord>{
                   {.ts = kT1,
                    .uuid = uuid,
                    .delta = ReplicatedMetadataDelta{
                        .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 0, .evicted = 0, .skipped = 0, .succeeded = 0, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, RepairPreprocessingCanRunConcurrentlyWithWorkerMerges) {
    const auto uuid = UUID::gen();
    constexpr uint32_t kRecords = 1000;
    constexpr CollectionHash kRepairedHash{0b0100};
    constexpr CollectionHash kLaterHash{0b1000};
    validator.preprocessOplogEntry(makeWatermarkEntry(kEnd));
    // hSet must replace this already-merged hash, not XOR with it.
    validator.mergeAndValidate(
        operationContext(),
        {{{kT0, uuid, ReplicatedMetadataDelta{.metadata = {{1, 1}, CollectionHash{0b0001}}}}}},
        oplogUuid,
        kT0);
    Notification<void> repairRecorded;
    stdx::thread dispatcher([&] {
        validator.preprocessOplogEntry(
            makeRepairNoopEntry(kT2, uuid, BSON("hSet" << kRepairedHash)));
        repairRecorded.set();
        for (uint32_t i = 1; i <= kRecords; ++i) {
            validator.preprocessOplogEntry(makeRepairNoopEntry(
                Timestamp(kT2.getSecs(), i), uuid, BSON("sz" << 1 << "ct" << 1 << "hDiff" << 1LL)));
        }
    });
    ON_BLOCK_EXIT([&] {
        if (dispatcher.joinable()) {
            dispatcher.join();
        }
    });
    repairRecorded.get();
    // Both threads update the same interval and UUID. This also exercises the repair branch under
    // TSAN; preprocessing must take the same mutex as the advancer's merges.
    for (uint32_t i = 1; i <= kRecords; ++i) {
        const Timestamp ts(kT1.getSecs(), i);
        // This older hash arrives after hSet and must be ignored. Keep it nonzero only once so
        // incorrect folding cannot cancel itself out across the loop.
        const CollectionHash hash = i == 1 ? CollectionHash{0b0010} : CollectionHash{0};
        validator.mergeAndValidate(
            operationContext(),
            {{{ts, uuid, ReplicatedMetadataDelta{.metadata = {{1, 1}, hash}}}}},
            oplogUuid,
            ts);
    }
    dispatcher.join();
    // A newer hash must fold on top of hSet, rather than being overwritten by it.
    validator.mergeAndValidate(
        operationContext(),
        {{{kT3, uuid, ReplicatedMetadataDelta{.metadata = {{1, 1}, kLaterHash}}}}},
        oplogUuid,
        kT3);
    validator.preprocessOplogEntry(
        makeCheckpointEntry(kEnd,
                            {{uuid,
                              CollectionReplicatedMetadata{{2 * kRecords + 2, 2 * kRecords + 2},
                                                           kRepairedHash ^ kLaterHash}}}));
    validator.mergeAndValidate(operationContext(), {}, oplogUuid, kEnd);
}

TEST_F(SizeCountCheckpointValidatorTest, FutureCheckpointWaitsForAppliedThroughTimestamp) {
    otel::metrics::OtelMetricsCapturer metrics;
    const UUID uuid = UUID::gen();
    validator.preprocessOplogEntry(makeWatermarkEntry(kT1));
    validator.preprocessOplogEntry(
        makeCheckpointEntry(kT1, {{uuid, makeSizeCount({.size = 10, .count = 1})}}));
    validator.preprocessOplogEntry(makeWatermarkEntry(kT3));
    validator.preprocessOplogEntry(
        makeCheckpointEntry(kT3, {{uuid, makeSizeCount({.size = 15, .count = 2})}}));
    validator.mergeAndValidate(
        operationContext(), {{makeDelta(kT0, uuid, {10, 1})}}, oplogUuid, kT0);
    expectValidatorMetrics(
        metrics, {.recorded = 2, .evicted = 0, .skipped = 0, .succeeded = 0, .failed = 0});
    if (metrics.canReadMetrics()) {
        EXPECT_EQ(metrics.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationPendingIntervals),
                  2);
        EXPECT_EQ(metrics.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationIntervalLagSecs),
                  100);
    }

    // Equality at a watermark permits validation, while the next checkpoint remains pending.
    validator.mergeAndValidate(operationContext(), {}, oplogUuid, kT1);
    expectValidatorMetrics(
        metrics, {.recorded = 2, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
    if (metrics.canReadMetrics()) {
        EXPECT_EQ(metrics.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationPendingIntervals),
                  1);
        EXPECT_EQ(metrics.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationIntervalLagSecs),
                  0);
    }
    validator.mergeAndValidate(operationContext(), {}, oplogUuid, kT2);
    expectValidatorMetrics(
        metrics, {.recorded = 2, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
    if (metrics.canReadMetrics()) {
        EXPECT_EQ(metrics.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationPendingIntervals),
                  1);
        EXPECT_EQ(metrics.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationIntervalLagSecs),
                  0);
    }
    validator.mergeAndValidate(
        operationContext(), {{makeDelta(kT2, uuid, {5, 1})}}, oplogUuid, kT3);
    expectValidatorMetrics(
        metrics, {.recorded = 2, .evicted = 2, .skipped = 0, .succeeded = 2, .failed = 0});
    if (metrics.canReadMetrics()) {
        EXPECT_EQ(metrics.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationPendingIntervals),
                  0);
        EXPECT_EQ(metrics.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationIntervalLagSecs),
                  0);
    }
    validator.mergeAndValidate(operationContext(), {}, oplogUuid, kEnd);
    expectValidatorMetrics(
        metrics, {.recorded = 2, .evicted = 2, .skipped = 0, .succeeded = 2, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorRecoveryTest, AdoptionWaitsForCheckpointEntryToBeApplied) {
    otel::metrics::OtelMetricsCapturer metrics;
    const UUID uuid = UUID::gen();
    test_helpers::insertSizeCountEntry(
        operationContext(),
        *sizeCountStore,
        uuid,
        SizeCountStore::Entry{.timestamp = kT1, .size = 10, .count = 1});
    validator.preprocessOplogEntry(makeWatermarkEntry(kT1));
    validator.preprocessOplogEntry(makeWatermarkEntry(kT2));
    validator.preprocessOplogEntry(
        makeCheckpointEntry({.validAsOf = kT1, .ts = kT3}, {{uuid, makeSizeCount({10, 1})}}));
    validator.mergeAndValidate(operationContext(), {}, oplogUuid, kT1);
    expectValidatorMetrics(
        metrics, {.recorded = 2, .evicted = 0, .skipped = 0, .succeeded = 0, .failed = 0});
    if (metrics.canReadMetrics()) {
        EXPECT_EQ(metrics.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationPendingIntervals),
                  2);
        EXPECT_EQ(metrics.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationIntervalLagSecs),
                  50);
    }
    validator.mergeAndValidate(operationContext(), {}, oplogUuid, kT3);
    expectValidatorMetrics(
        metrics, {.recorded = 2, .evicted = 1, .skipped = 1, .succeeded = 0, .failed = 0});
    if (metrics.canReadMetrics()) {
        EXPECT_EQ(metrics.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationPendingIntervals),
                  1);
        EXPECT_EQ(metrics.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationIntervalLagSecs),
                  0);
    }
}

TEST_F(SizeCountCheckpointValidatorTest, WatermarkThenCheckpointAcrossBatches) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    applyBatch(validator,
               /*ops=*/{},
               std::vector<ValidatorDeltaRecord>{
                   {.ts = kT1,
                    .uuid = uuid,
                    .delta = ReplicatedMetadataDelta{
                        .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1}}}}});
    applyBatch(validator, {makeWatermarkEntry(kT1)}, {});
    // The watermark survives the batch boundary until its checkpoint arrives.
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 0, .skipped = 0, .succeeded = 0, .failed = 0});
    if (capturer.canReadMetrics()) {
        EXPECT_EQ(capturer.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationPendingIntervals),
                  1);
        EXPECT_EQ(capturer.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationIntervalLagSecs),
                  0);
    }
    applyBatch(
        validator,
        {makeCheckpointEntry(kT1,
                             {{uuid,
                               CollectionReplicatedMetadata{
                                   .sizeCount = CollectionSizeCount{.size = 10, .count = 1}}}})},
        {});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
    if (capturer.canReadMetrics()) {
        EXPECT_EQ(capturer.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationPendingIntervals),
                  0);
        EXPECT_EQ(capturer.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationIntervalLagSecs),
                  0);
    }
}

TEST_F(SizeCountCheckpointValidatorTest, TwoWatermarksTwoCheckpoints) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeCheckpointEntry(kT1,
                            {{uuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 50, .count = 5}}}}),
        makeWatermarkEntry(kT3),
        makeCheckpointEntry(kT3,
                            {{uuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 60, .count = 6}}}})};
    applyBatch(
        validator,
        ops,
        std::vector<ValidatorDeltaRecord>{
            {.ts = kT0,
             .uuid = uuid,
             .delta =
                 ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 50, .count = 5}}}},
            {.ts = kT2,
             .uuid = uuid,
             .delta = ReplicatedMetadataDelta{
                 .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 2, .evicted = 2, .skipped = 0, .succeeded = 2, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, TwoWatermarksCheckpointForSecondOnly) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuidA = UUID::gen();
    const UUID uuidB = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeWatermarkEntry(kT3),
        makeWatermarkEntry(kT4),
        makeCheckpointEntry(kT3,
                            {{uuidA,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 10, .count = 1}}},
                             {uuidB,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 20, .count = 2}}}})};
    applyBatch(
        validator,
        ops,
        std::vector<ValidatorDeltaRecord>{
            {.ts = kT0,
             .uuid = uuidA,
             .delta =
                 ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1}}}},
            {.ts = kT2,
             .uuid = uuidB,
             .delta = ReplicatedMetadataDelta{
                 .metadata = {.sizeCount = CollectionSizeCount{.size = 20, .count = 2}}}}});
    // The checkpoint evicts kT1 and kT3 but not the newer kT4 watermark.
    expectValidatorMetrics(
        capturer, {.recorded = 3, .evicted = 2, .skipped = 0, .succeeded = 1, .failed = 0});
    if (capturer.canReadMetrics()) {
        EXPECT_EQ(capturer.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationPendingIntervals),
                  1);
    }
}

TEST_F(SizeCountCheckpointValidatorTest, CreatedAndDroppedInBatchExcluded) {
    const UUID uuid = UUID::gen();
    const UUID otherUuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeCheckpointEntry(kT1,
                            {{otherUuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 20, .count = 2}}}})};
    applyBatch(
        validator,
        ops,
        {{.ts = kT0,
          .uuid = uuid,
          .delta =
              ReplicatedMetadataDelta{
                  .metadata = {.sizeCount = CollectionSizeCount{.size = 0, .count = 0},
                               .hash = kEmptyCollectionValidationHash},
                  .state = DDLState::kCreated}},
         {.ts = kT0, .uuid = uuid, .delta = ReplicatedMetadataDelta{.state = DDLState::kDropped}},
         {.ts = kT0,
          .uuid = otherUuid,
          .delta = ReplicatedMetadataDelta{
              .metadata = {.sizeCount = CollectionSizeCount{.size = 20, .count = 2}}}}});
}

TEST_F(SizeCountCheckpointValidatorTest, DropOfKnownCollectionCheckedByMembership) {
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeCheckpointEntry(kT1,
                            {{uuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 100, .count = 10},
                                  .hash = kEmptyCollectionValidationHash}}}),
        makeWatermarkEntry(kT3),
        makeCheckpointEntry(kT3, {{uuid, boost::none}})};
    applyBatch(
        validator,
        ops,
        {{.ts = kT0,
          .uuid = uuid,
          .delta =
              ReplicatedMetadataDelta{
                  .metadata = {.sizeCount = CollectionSizeCount{.size = 100, .count = 10},
                               .hash = kEmptyCollectionValidationHash},
                  .state = DDLState::kCreated}},
         {.ts = kT2, .uuid = uuid, .delta = ReplicatedMetadataDelta{.state = DDLState::kDropped}}});
}

// TODO(SERVER-138264): Convert this to a DEATH_TEST.
TEST_F(SizeCountCheckpointValidatorTest, DropOfUnknownCollectionExcluded) {
    const UUID uuid = UUID::gen();
    const UUID otherUuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeCheckpointEntry(kT1,
                            {{otherUuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 20, .count = 2}}}})};
    applyBatch(
        validator,
        ops,
        {{.ts = kT0, .uuid = uuid, .delta = ReplicatedMetadataDelta{.state = DDLState::kDropped}},
         {.ts = kT0,
          .uuid = otherUuid,
          .delta = ReplicatedMetadataDelta{
              .metadata = {.sizeCount = CollectionSizeCount{.size = 20, .count = 2}}}}});
}

TEST_F(SizeCountCheckpointValidatorTest, CreatedCollectionStartsAtZero) {
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeCheckpointEntry(
            kT1,
            {{uuid,
              CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 0, .count = 0},
                                           .hash = kEmptyCollectionValidationHash}}})};
    applyBatch(validator,
               ops,
               {{.ts = kT0,
                 .uuid = uuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 0, .count = 0},
                                  .hash = kEmptyCollectionValidationHash},
                     .state = DDLState::kCreated}}});
}

TEST_F(SizeCountCheckpointValidatorTest, CreatedCollectionThenCrudOperationValidates) {
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeCheckpointEntry(kT1,
                            {{uuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 15, .count = 2}}}})};
    applyBatch(validator,
               ops,
               {{.ts = kT0,
                 .uuid = uuid,
                 .delta =
                     ReplicatedMetadataDelta{
                         .metadata = {.sizeCount = CollectionSizeCount{.size = 0, .count = 0},
                                      .hash = kEmptyCollectionValidationHash},
                         .state = DDLState::kCreated}},
                {.ts = kT0,
                 .uuid = uuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 15, .count = 2}}}}});
}

TEST_F(SizeCountCheckpointValidatorTest, CreatedThenCrudThenDroppedExcluded) {
    const UUID uuid = UUID::gen();
    const UUID otherUuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeCheckpointEntry(kT1,
                            {{otherUuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 20, .count = 2}}}})};
    applyBatch(
        validator,
        ops,
        {{.ts = kT0,
          .uuid = uuid,
          .delta =
              ReplicatedMetadataDelta{
                  .metadata = {.sizeCount = CollectionSizeCount{.size = 0, .count = 0},
                               .hash = kEmptyCollectionValidationHash},
                  .state = DDLState::kCreated}},
         {.ts = kT0,
          .uuid = uuid,
          .delta =
              ReplicatedMetadataDelta{
                  .metadata = {.sizeCount = CollectionSizeCount{.size = 15, .count = 2}}}},
         {.ts = kT0, .uuid = uuid, .delta = ReplicatedMetadataDelta{.state = DDLState::kDropped}},
         {.ts = kT0,
          .uuid = otherUuid,
          .delta = ReplicatedMetadataDelta{
              .metadata = {.sizeCount = CollectionSizeCount{.size = 20, .count = 2}}}}});
}

TEST_F(SizeCountCheckpointValidatorTest,
       CreatedThenDroppedAcrossIntervalsWithoutCheckpointExcluded) {
    const UUID uuid = UUID::gen();
    const UUID otherUuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeWatermarkEntry(kT3),
        makeCheckpointEntry(kT3,
                            {{otherUuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 20, .count = 2}}}})};
    applyBatch(
        validator,
        ops,
        {{.ts = kT0,
          .uuid = uuid,
          .delta =
              ReplicatedMetadataDelta{
                  .metadata = {.sizeCount = CollectionSizeCount{.size = 0, .count = 0},
                               .hash = kEmptyCollectionValidationHash},
                  .state = DDLState::kCreated}},
         {.ts = kT2, .uuid = uuid, .delta = ReplicatedMetadataDelta{.state = DDLState::kDropped}},
         {.ts = kT2,
          .uuid = otherUuid,
          .delta = ReplicatedMetadataDelta{
              .metadata = {.sizeCount = CollectionSizeCount{.size = 20, .count = 2}}}}});
}

TEST_F(SizeCountCheckpointValidatorTest, DeltasPastNewestWatermarkStayOutOfCheckpoint) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    const UUID tailUuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeCheckpointEntry(kT1,
                            {{uuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 10, .count = 1}}}})};
    applyBatch(
        validator,
        ops,
        std::vector<ValidatorDeltaRecord>{
            {.ts = kT0,
             .uuid = uuid,
             .delta =
                 ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1}}}},
            {.ts = kT3,
             .uuid = tailUuid,
             .delta = ReplicatedMetadataDelta{
                 .metadata = {.sizeCount = CollectionSizeCount{.size = 30, .count = 3}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, ExcludesOplogUuidFromCheckpointPayloads) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID collB = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeCheckpointEntry(kT1,
                            {{oplogUuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 5, .count = 1}}},
                             {collB,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 10, .count = 1}}}})};
    applyBatch(validator,
               ops,
               {{.ts = kT0,
                 .uuid = collB,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, CheckpointValidationSuccessCounterIncrementsWhenParamOn) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeCheckpointEntry(kT1,
                            {{uuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 10, .count = 1}}}})};
    applyBatch(validator,
               ops,
               std::vector<ValidatorDeltaRecord>{
                   {.ts = kT0,
                    .uuid = uuid,
                    .delta = ReplicatedMetadataDelta{
                        .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, CheckpointValidationSuccessCounterIncrementsWhenParamOff) {
    unittest::ServerParameterGuard fassertOnPerCollectionContinuousInternodeValidationFailure{
        "fassertOnPerCollectionContinuousInternodeValidationFailure", false};
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeCheckpointEntry(kT1,
                            {{uuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 10, .count = 1}}}})};
    applyBatch(validator,
               ops,
               std::vector<ValidatorDeltaRecord>{
                   {.ts = kT0,
                    .uuid = uuid,
                    .delta = ReplicatedMetadataDelta{
                        .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1}}}}});
    // Eviction does not depend on the parameter, so memory is bounded even with validation off.
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, ValidationCountsIncludeHashComparisons) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID hashedUuid = UUID::gen();
    const UUID plainUuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT2),
        makeCheckpointEntry(
            kT2,
            {{hashedUuid,
              CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                           .hash = CollectionHash{42}}},
             {plainUuid,
              CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 20, .count = 2},
                                           .hash = boost::none}}})};
    applyBatch(validator,
               ops,
               std::vector<ValidatorDeltaRecord>{
                   {.ts = kT0,
                    .uuid = hashedUuid,
                    .delta =
                        ReplicatedMetadataDelta{
                            .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                         .hash = CollectionHash{42}}}},
                   {.ts = kT1,
                    .uuid = plainUuid,
                    .delta = ReplicatedMetadataDelta{
                        .metadata = {.sizeCount = CollectionSizeCount{.size = 20, .count = 2},
                                     .hash = boost::none}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
    if (capturer.canReadMetrics()) {
        EXPECT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationEntriesValidated),
                  2);
        EXPECT_EQ(capturer.readInt64Counter(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationHashesValidated),
                  1);
    }
}

TEST_F(SizeCountCheckpointValidatorTest, WatermarksWithoutCheckpointsAreNotEvicted) {
    otel::metrics::OtelMetricsCapturer capturer;
    applyBatch(validator, {makeWatermarkEntry(kT1), makeWatermarkEntry(kT2)}, {});
    applyBatch(validator, {makeWatermarkEntry(kT3)}, {});

    // The gap between recorded and evicted watermarks is the number of intervals the validator is
    // retaining in memory.
    expectValidatorMetrics(
        capturer, {.recorded = 3, .evicted = 0, .skipped = 0, .succeeded = 0, .failed = 0});
    if (capturer.canReadMetrics()) {
        EXPECT_EQ(capturer.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationPendingIntervals),
                  3);
        EXPECT_EQ(capturer.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationIntervalLagSecs),
                  100);
    }
}

TEST_F(SizeCountCheckpointValidatorTest, ResetWithPendingIntervalsIncrementsWatermarksEvicted) {
    otel::metrics::OtelMetricsCapturer capturer;
    applyBatch(validator, {makeWatermarkEntry(kT1), makeWatermarkEntry(kT2)}, {});
    applyBatch(validator, {makeWatermarkEntry(kT3)}, {});
    expectValidatorMetrics(
        capturer, {.recorded = 3, .evicted = 0, .skipped = 0, .succeeded = 0, .failed = 0});
    if (capturer.canReadMetrics()) {
        EXPECT_EQ(capturer.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationPendingIntervals),
                  3);
        EXPECT_EQ(capturer.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationIntervalLagSecs),
                  100);
    }

    validator.reset();

    expectValidatorMetrics(
        capturer, {.recorded = 3, .evicted = 3, .skipped = 0, .succeeded = 0, .failed = 0});
    if (capturer.canReadMetrics()) {
        EXPECT_EQ(capturer.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationPendingIntervals),
                  0);
        EXPECT_EQ(capturer.readInt64Gauge(
                      otel::metrics::MetricNames::kReplicatedFastCountValidationIntervalLagSecs),
                  0);
    }
}

TEST_F(SizeCountCheckpointValidatorTest, ResetBetweenSecondaryTermsAdoptsFreshHashBaseline) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    applyBatch(validator,
               {makeWatermarkEntry(kT1)},
               {{.ts = kT0,
                 .uuid = uuid,
                 .delta =
                     ReplicatedMetadataDelta{
                         .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                      .hash = CollectionHash{0b0011}}}},
                {.ts = kT2,
                 .uuid = uuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 20, .count = 1},
                                  .hash = CollectionHash{0b0101}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 0, .skipped = 0, .succeeded = 0, .failed = 0});

    // Between secondary terms, reset clears the validator's in-memory baseline, watermarks, and
    // deltas, not the persisted metadata. Validation must adopt a fresh checkpoint before resuming.
    validator.reset();
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 0, .failed = 0});
    test_helpers::insertSizeCountEntry(
        operationContext(),
        *sizeCountStore,
        uuid,
        SizeCountStore::Entry{
            .timestamp = kT3, .size = 40, .count = 2, .hash = CollectionHash{0b1000}});
    applyBatch(validator,
               {makeWatermarkEntry(kT3),
                makeCheckpointEntry(kT3,
                                    {{uuid,
                                      CollectionReplicatedMetadata{
                                          .sizeCount = CollectionSizeCount{.size = 40, .count = 2},
                                          .hash = CollectionHash{0b1000}}}})},
               {});
    expectValidatorMetrics(
        capturer, {.recorded = 2, .evicted = 2, .skipped = 1, .succeeded = 0, .failed = 0});
    applyBatch(
        validator,
        {makeWatermarkEntry(kEnd),
         makeCheckpointEntry(kEnd,
                             {{uuid,
                               CollectionReplicatedMetadata{
                                   .sizeCount = CollectionSizeCount{.size = 45, .count = 3},
                                   .hash = CollectionHash{0b1000} ^ CollectionHash{0b0010}}}})},
        {{.ts = kT4,
          .uuid = uuid,
          .delta = ReplicatedMetadataDelta{
              .metadata = {.sizeCount = CollectionSizeCount{.size = 5, .count = 1},
                           .hash = CollectionHash{0b0010}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 3, .evicted = 3, .skipped = 1, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, DeltaAfterNewestWatermarkCarriesIntoNextInterval) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    // The kT3 delta is after the newest watermark, so it stays out of the kT1 checkpoint.
    applyBatch(validator,
               {makeWatermarkEntry(kT1),
                makeCheckpointEntry(kT1, {{uuid, makeSizeCount({.size = 10, .count = 1})}})},
               {makeDelta(kT0, uuid, {.size = 10, .count = 1}),
                makeDelta(kT3, uuid, {.size = 5, .count = 1})});

    // The carried-over delta is folded into the next interval on top of the advanced baseline.
    applyBatch(validator,
               {makeWatermarkEntry(kEnd),
                makeCheckpointEntry(kEnd, {{uuid, makeSizeCount({.size = 15, .count = 2})}})},
               {});

    expectValidatorMetrics(
        capturer, {.recorded = 2, .evicted = 2, .skipped = 0, .succeeded = 2, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, ValidationUsesBaselineAdvancedWhileDisabled) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    {
        unittest::ServerParameterGuard disabled{
            "fassertOnPerCollectionContinuousInternodeValidationFailure", false};
        applyBatch(validator,
                   {makeWatermarkEntry(kT1),
                    makeCheckpointEntry(kT1, {{uuid, makeSizeCount({.size = 10, .count = 1})}})},
                   {makeDelta(kT0, uuid, {.size = 10, .count = 1})});
    }

    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});

    // The expected contents are the baseline advanced while disabled plus the new delta. A baseline
    // that did not advance would not match the primary's (15, 2) and would fassert.
    applyBatch(validator,
               {makeWatermarkEntry(kT3),
                makeCheckpointEntry(kT3, {{uuid, makeSizeCount({.size = 15, .count = 2})}})},
               {makeDelta(kT2, uuid, {.size = 5, .count = 1})});

    expectValidatorMetrics(
        capturer, {.recorded = 2, .evicted = 2, .skipped = 0, .succeeded = 2, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, DeltasFromMultipleWorkerBuffersAreMerged) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    for (const auto& entry : std::vector<repl::OplogEntry>{
             makeWatermarkEntry(kT1),
             makeWatermarkEntry(kT3),
             makeCheckpointEntry(kT3, {{uuid, makeSizeCount({.size = 40, .count = 4})}})}) {
        validator.preprocessOplogEntry(entry);
    }

    // The same collection is written by two workers, with timestamps unsorted within and across
    // buffers. Only the sum across both intervals matches the checkpoint.
    const ValidatorBuffers buffers{
        {makeDelta(kT2, uuid, {.size = 10, .count = 1}),
         makeDelta(kT0, uuid, {.size = 20, .count = 2})},
        {makeDelta(kT0, uuid, {.size = 5, .count = 1}),
         makeDelta(kT2, uuid, {.size = 5, .count = 0})},
    };
    validator.mergeAndValidate(operationContext(), buffers, oplogUuid, kT3);

    expectValidatorMetrics(
        capturer, {.recorded = 2, .evicted = 2, .skipped = 0, .succeeded = 1, .failed = 0});
}

class SizeCountCheckpointValidatorRecoveryDeathTest
    : public SizeCountCheckpointValidatorRecoveryTest {};

// While on the initial storage checkpoint, a metadata checkpoint mismatch after adopting the
// initial baseline logs an error without fasserting; once the storage engine advances to a second
// storage checkpoint, a subsequent mismatch fasserts.
DEATH_TEST_F(SizeCountCheckpointValidatorRecoveryDeathTest,
             MismatchLogsDuringFirstStorageCheckpointThenFassertsAfterSecond,
             "13626005") {
    otel::metrics::OtelMetricsCapturer capturer;
    auto* storageEngine = operationContext()->getServiceContext()->getStorageEngine();
    static_cast<repl::ReplicationCoordinatorMock*>(
        repl::ReplicationCoordinator::get(operationContext()))
        ->setRecoveryTimestamp(kT0);
    storageEngine->setInitialDataTimestamp(kT0);
    storageEngine->setStableTimestamp(kT0, /*force=*/true);

    const UUID uuid = UUID::gen();
    test_helpers::insertSizeCountEntry(
        operationContext(),
        *sizeCountStore,
        uuid,
        SizeCountStore::Entry{
            .timestamp = kT1, .size = 10, .count = 1, .hash = CollectionHash{0b0011}});
    applyBatch(validator,
               {makeWatermarkEntry(kT1),
                makeCheckpointEntry(kT1,
                                    {{uuid,
                                      CollectionReplicatedMetadata{
                                          .sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                          .hash = CollectionHash{0b0011}}}})},
               {});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 1, .succeeded = 0, .failed = 0});

    unittest::LogCaptureGuard logs;
    applyBatch(validator,
               {makeWatermarkEntry(kT3),
                makeCheckpointEntry(kT3,
                                    {{uuid,
                                      CollectionReplicatedMetadata{
                                          .sizeCount = CollectionSizeCount{.size = 30, .count = 2},
                                          .hash = CollectionHash{0b0011} ^ CollectionHash{0b0101} ^
                                              CollectionHash{1}}}})},
               {{.ts = kT2,
                 .uuid = uuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 20, .count = 1},
                                  .hash = CollectionHash{0b0101}}}}});
    logs.stop();
    ASSERT_EQ(logs.countBSONContainingSubset(BSON("id" << 13626005)), 1);
    expectValidatorMetrics(
        capturer, {.recorded = 2, .evicted = 2, .skipped = 1, .succeeded = 0, .failed = 1});

    storageEngine->setStableTimestamp(kT3, /*force=*/true);
    ASSERT_EQ(storageEngine->getLastStableRecoveryTimestamp(), kT3);

    applyBatch(validator,
               {makeWatermarkEntry(kEnd),
                makeCheckpointEntry(kEnd,
                                    {{uuid,
                                      CollectionReplicatedMetadata{
                                          .sizeCount = CollectionSizeCount{.size = 999, .count = 3},
                                          .hash = CollectionHash{0b0011} ^ CollectionHash{0b0101} ^
                                              CollectionHash{1} ^ CollectionHash{0b0010}}}})},
               {{.ts = kT4,
                 .uuid = uuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 5, .count = 1},
                                  .hash = CollectionHash{0b0010}}}}});
}

class SizeCountCheckpointValidatorDeathTest : public SizeCountCheckpointValidatorTest {};

DEATH_TEST_F(SizeCountCheckpointValidatorDeathTest, WrongSizeInCheckpointFasserts, "13626005") {
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeCheckpointEntry(kT1,
                            {{uuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 999, .count = 5}}}})};
    applyBatch(validator,
               ops,
               std::vector<ValidatorDeltaRecord>{
                   {.ts = kT0,
                    .uuid = uuid,
                    .delta = ReplicatedMetadataDelta{
                        .metadata = {.sizeCount = CollectionSizeCount{.size = 50, .count = 5}}}}});
}

DEATH_TEST_F(SizeCountCheckpointValidatorDeathTest, WrongCountInCheckpointFasserts, "13626005") {
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeCheckpointEntry(kT1,
                            {{uuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 50, .count = 999}}}})};
    applyBatch(validator,
               ops,
               std::vector<ValidatorDeltaRecord>{
                   {.ts = kT0,
                    .uuid = uuid,
                    .delta = ReplicatedMetadataDelta{
                        .metadata = {.sizeCount = CollectionSizeCount{.size = 50, .count = 5}}}}});
}

DEATH_TEST_F(SizeCountCheckpointValidatorDeathTest,
             RecordedCheckpointWithoutWatermarkFasserts,
             "does not match any recorded watermark") {
    const UUID uuid = UUID::gen();
    applyBatch(
        validator,
        {makeCheckpointEntry(kT1,
                             {{uuid,
                               CollectionReplicatedMetadata{
                                   .sizeCount = CollectionSizeCount{.size = 10, .count = 1}}}})},
        {});
}

DEATH_TEST_F(SizeCountCheckpointValidatorDeathTest, WrongHashInCheckpointFasserts, "13626005") {
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeCheckpointEntry(
            kT1,
            {{uuid,
              CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 50, .count = 5},
                                           .hash = CollectionHash{999}}}})};
    applyBatch(validator,
               ops,
               std::vector<ValidatorDeltaRecord>{
                   {.ts = kT0,
                    .uuid = uuid,
                    .delta = ReplicatedMetadataDelta{
                        .metadata = {.sizeCount = CollectionSizeCount{.size = 50, .count = 5},
                                     .hash = CollectionHash{7}}}}});
}

TEST_F(SizeCountCheckpointValidatorTest, HashesFoldAcrossDeltasAndCheckpoints) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeCheckpointEntry(kT1,
                            {{uuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 30, .count = 2},
                                  .hash = CollectionHash{0b0011} ^ CollectionHash{0b0101}}}}),
        makeWatermarkEntry(kT3),
        makeCheckpointEntry(
            kT3,
            {{uuid,
              CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 40, .count = 3},
                                           .hash = CollectionHash{0b0011} ^ CollectionHash{0b0101} ^
                                               CollectionHash{0b1000}}}})};
    applyBatch(validator,
               ops,
               std::vector<ValidatorDeltaRecord>{
                   {.ts = kT0,
                    .uuid = uuid,
                    .delta =
                        ReplicatedMetadataDelta{
                            .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                         .hash = CollectionHash{0b0011}}}},
                   {.ts = Timestamp(Seconds(100), 1),
                    .uuid = uuid,
                    .delta =
                        ReplicatedMetadataDelta{
                            .metadata = {.sizeCount = CollectionSizeCount{.size = 20, .count = 1},
                                         .hash = CollectionHash{0b0101}}}},
                   {.ts = kT2,
                    .uuid = uuid,
                    .delta = ReplicatedMetadataDelta{
                        .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                     .hash = CollectionHash{0b1000}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 2, .evicted = 2, .skipped = 0, .succeeded = 2, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, HashesFoldAcrossIntervalsForLaterCheckpoint) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeWatermarkEntry(kT3),
        makeCheckpointEntry(kT3,
                            {{uuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 30, .count = 2},
                                  .hash = CollectionHash{0b0011} ^ CollectionHash{0b0101}}}})};
    applyBatch(validator,
               ops,
               std::vector<ValidatorDeltaRecord>{
                   {.ts = kT0,
                    .uuid = uuid,
                    .delta =
                        ReplicatedMetadataDelta{
                            .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                         .hash = CollectionHash{0b0011}}}},
                   {.ts = kT2,
                    .uuid = uuid,
                    .delta = ReplicatedMetadataDelta{
                        .metadata = {.sizeCount = CollectionSizeCount{.size = 20, .count = 1},
                                     .hash = CollectionHash{0b0101}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 2, .evicted = 2, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, HashesFoldAcrossBatchesBeforeWatermark) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    applyBatch(validator,
               /*ops=*/{},
               std::vector<ValidatorDeltaRecord>{
                   {.ts = kT0,
                    .uuid = uuid,
                    .delta =
                        ReplicatedMetadataDelta{
                            .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                         .hash = CollectionHash{0b0011}}}},
                   {.ts = Timestamp(Seconds(100), 1),
                    .uuid = uuid,
                    .delta = ReplicatedMetadataDelta{
                        .metadata = {.sizeCount = CollectionSizeCount{.size = 20, .count = 1},
                                     .hash = CollectionHash{0b0101}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 0, .evicted = 0, .skipped = 0, .succeeded = 0, .failed = 0});
    // The delta past the watermark belongs to a later checkpoint.
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeCheckpointEntry(kT1,
                            {{uuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 30, .count = 2},
                                  .hash = CollectionHash{0b0011} ^ CollectionHash{0b0101}}}})};
    applyBatch(validator,
               ops,
               std::vector<ValidatorDeltaRecord>{
                   {.ts = kT2,
                    .uuid = uuid,
                    .delta = ReplicatedMetadataDelta{
                        .metadata = {.sizeCount = CollectionSizeCount{.size = 40, .count = 1},
                                     .hash = CollectionHash{0b1000}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, HashesValidatePerCollection) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuidA = UUID::gen();
    const UUID uuidB = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeCheckpointEntry(
            kT1,
            {{uuidA,
              CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                           .hash = CollectionHash{0b0011}}},
             {uuidB,
              CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 20, .count = 1},
                                           .hash = CollectionHash{0b0101}}}})};
    applyBatch(validator,
               ops,
               std::vector<ValidatorDeltaRecord>{
                   {.ts = kT0,
                    .uuid = uuidA,
                    .delta =
                        ReplicatedMetadataDelta{
                            .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                         .hash = CollectionHash{0b0011}}}},
                   {.ts = Timestamp(Seconds(100), 1),
                    .uuid = uuidB,
                    .delta = ReplicatedMetadataDelta{
                        .metadata = {.sizeCount = CollectionSizeCount{.size = 20, .count = 1},
                                     .hash = CollectionHash{0b0101}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, RepairHashSetOverridesPreviousHashAcrossBatches) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    applyBatch(validator,
               /*ops=*/{},
               {{.ts = kT0,
                 .uuid = uuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                  .hash = CollectionHash{0b0101}}}}});
    const std::vector<repl::OplogEntry> ops{
        makeRepairNoopEntry(kT1, uuid, BSON("sz" << 5 << "ct" << 1 << "hSet" << 0b1111LL)),
        makeWatermarkEntry(kT2),
        makeCheckpointEntry(
            kT2,
            {{uuid,
              CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 15, .count = 2},
                                           .hash = CollectionHash{0b1111}}}})};
    applyBatch(validator, ops, {});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, RepairHashSetSkipsPreviousHashInSameBatch) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeRepairNoopEntry(kT1, uuid, BSON("hSet" << 0b1111LL)),
        makeWatermarkEntry(kT2),
        makeCheckpointEntry(kT2,
                            {{uuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 17, .count = 2},
                                  .hash = CollectionHash{0b1111} ^ CollectionHash{0b0010}}}})};
    applyBatch(validator,
               ops,
               {{.ts = kT0,
                 .uuid = uuid,
                 .delta =
                     ReplicatedMetadataDelta{
                         .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                      .hash = CollectionHash{0b0001}}}},
                {.ts = Timestamp(Seconds(220), 0),
                 .uuid = uuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 7, .count = 1},
                                  .hash = CollectionHash{0b0010}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, RepairHashSetDoesNotChangeEarlierInterval) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeCheckpointEntry(
            kT1,
            {{uuid,
              CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                           .hash = CollectionHash{0b0011}}}}),
        makeRepairNoopEntry(Timestamp(Seconds(290), 0), uuid, BSON("hSet" << 0b1111LL)),
        makeWatermarkEntry(kT3),
        makeCheckpointEntry(
            kT3,
            {{uuid,
              CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                           .hash = CollectionHash{0b1111}}}})};
    applyBatch(validator,
               ops,
               {{.ts = kT0,
                 .uuid = uuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                  .hash = CollectionHash{0b0011}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 2, .evicted = 2, .skipped = 0, .succeeded = 2, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, RepairHashSetNoWatermarkCheckedLater) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    applyBatch(
        validator, {makeRepairNoopEntry(kT1, uuid, BSON("sz" << 2 << "hSet" << 0b1111LL))}, {});
    expectValidatorMetrics(
        capturer, {.recorded = 0, .evicted = 0, .skipped = 0, .succeeded = 0, .failed = 0});
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT2),
        makeCheckpointEntry(kT2,
                            {{uuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 5, .count = 1},
                                  .hash = CollectionHash{0b1111} ^ CollectionHash{0b0010}}}})};
    applyBatch(validator,
               ops,
               {{.ts = Timestamp(Seconds(220), 0),
                 .uuid = uuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 3, .count = 1},
                                  .hash = CollectionHash{0b0010}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, MalformedRepairNoopIgnored) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    repl::OplogEntry malformed(BSON("ts"
                                    << kT1 << "t" << -1 << "v" << 2 << "wall" << Date_t() << "op"
                                    << "n"
                                    << "ns" << ""
                                    << "o"
                                    << BSON("msg" << "Repairing collection's "
                                                     "replicated metadata with diffs")
                                    << "o2"
                                    << BSON("type" << "repairReplicatedMetadata" << "uuid" << uuid
                                                   << "m" << BSON("sz" << "notanumber"))));
    const std::vector<repl::OplogEntry> ops{
        malformed,
        makeWatermarkEntry(kT2),
        makeCheckpointEntry(
            kT2, {{adoptUuid, makeSizeCount(CollectionSizeCount{.size = 7, .count = 2})}})};
    applyBatch(validator,
               ops,
               {{.ts = kT0,
                 .uuid = adoptUuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 2, .count = 1},
                                  .hash = boost::none}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, RepairNoopEmptyMetadataIgnored) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeRepairNoopEntry(kT1, uuid, BSONObj()),
        makeWatermarkEntry(kT2),
        makeCheckpointEntry(
            kT2, {{adoptUuid, makeSizeCount(CollectionSizeCount{.size = 7, .count = 2})}})};
    applyBatch(validator,
               ops,
               {{.ts = kT0,
                 .uuid = adoptUuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 2, .count = 1},
                                  .hash = boost::none}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, RepairHashSetForOplogUuidExcluded) {
    otel::metrics::OtelMetricsCapturer capturer;
    const std::vector<repl::OplogEntry> ops{
        makeRepairNoopEntry(kT1, oplogUuid, BSON("sz" << 100 << "ct" << 5 << "hSet" << 0b1111LL)),
        makeWatermarkEntry(kT2),
        makeCheckpointEntry(kT2,
                            {{adoptUuid, makeSizeCount(CollectionSizeCount{.size = 7, .count = 2})},
                             {oplogUuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 5000, .count = 42},
                                  .hash = boost::none}}})};
    applyBatch(validator,
               ops,
               {{.ts = kT0,
                 .uuid = adoptUuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 2, .count = 1},
                                  .hash = boost::none}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, RepairNoopBothHashFieldsIgnored) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeRepairNoopEntry(kT1, uuid, BSON("hDiff" << 0b0010LL << "hSet" << 0b1111LL)),
        makeWatermarkEntry(kT2),
        makeCheckpointEntry(
            kT2, {{adoptUuid, makeSizeCount(CollectionSizeCount{.size = 7, .count = 2})}})};
    applyBatch(validator,
               ops,
               {{.ts = kT0,
                 .uuid = adoptUuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 2, .count = 1},
                                  .hash = boost::none}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, RepairSizeOnly) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeRepairNoopEntry(kT1, uuid, BSON("sz" << 5)),
        makeWatermarkEntry(kT2),
        makeCheckpointEntry(
            kT2,
            {{uuid,
              CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 15, .count = 1},
                                           .hash = CollectionHash{0b0011}}}})};
    applyBatch(validator,
               ops,
               {{.ts = kT0,
                 .uuid = uuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                  .hash = CollectionHash{0b0011}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, RepairCountOnly) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeRepairNoopEntry(kT1, uuid, BSON("ct" << 2)),
        makeWatermarkEntry(kT2),
        makeCheckpointEntry(
            kT2,
            {{uuid,
              CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 10, .count = 3},
                                           .hash = CollectionHash{0b0011}}}})};
    applyBatch(validator,
               ops,
               {{.ts = kT0,
                 .uuid = uuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                  .hash = CollectionHash{0b0011}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, RepairDiffOnly) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeRepairNoopEntry(kT1, uuid, BSON("hDiff" << 0b0100LL)),
        makeWatermarkEntry(kT2),
        makeCheckpointEntry(kT2,
                            {{uuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                  .hash = CollectionHash{0b0011} ^ CollectionHash{0b0100}}}})};
    applyBatch(validator,
               ops,
               {{.ts = kT0,
                 .uuid = uuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                  .hash = CollectionHash{0b0011}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, RepairSetOnly) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeRepairNoopEntry(kT1, uuid, BSON("hSet" << 0b1111LL)),
        makeWatermarkEntry(kT2),
        makeCheckpointEntry(
            kT2,
            {{uuid,
              CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                           .hash = CollectionHash{0b1111}}}})};
    applyBatch(validator,
               ops,
               {{.ts = kT0,
                 .uuid = uuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                  .hash = CollectionHash{0b0011}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, LatestHashSetInBatchWins) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeRepairNoopEntry(kT1, uuid, BSON("sz" << 1 << "hSet" << 0b0001LL)),
        makeRepairNoopEntry(
            Timestamp(Seconds(220), 0), uuid, BSON("sz" << 2 << "ct" << 1 << "hSet" << 0b1000LL)),
        makeWatermarkEntry(kT2),
        makeCheckpointEntry(kT2,
                            {{uuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 130, .count = 21},
                                  .hash = CollectionHash{0b1000} ^ CollectionHash{0b0010}}}})};
    applyBatch(validator,
               ops,
               {{.ts = kT0,
                 .uuid = uuid,
                 .delta =
                     ReplicatedMetadataDelta{
                         .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                      .hash = CollectionHash{0b0101}}}},
                {.ts = Timestamp(Seconds(210), 0),
                 .uuid = uuid,
                 .delta =
                     ReplicatedMetadataDelta{
                         .metadata = {.sizeCount = CollectionSizeCount{.size = 114, .count = 18},
                                      .hash = CollectionHash{0b0100}}}},
                {.ts = Timestamp(Seconds(230), 0),
                 .uuid = uuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 3, .count = 1},
                                  .hash = CollectionHash{0b0010}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, RepairHashSetWithNoneHashBaseline) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeRepairNoopEntry(kT1, uuid, BSON("sz" << 2 << "ct" << 1 << "hSet" << 0b1111LL)),
        makeWatermarkEntry(kT2),
        makeCheckpointEntry(
            kT2,
            {{uuid,
              CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 4, .count = 2},
                                           .hash = CollectionHash{0b1111}}}})};
    applyBatch(validator,
               ops,
               {{.ts = kT0,
                 .uuid = uuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 2, .count = 1},
                                  // Here, the hash is set to boost::none. The repair entry sets it
                                  // to 0b1111 after.
                                  .hash = boost::none}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, RepairHashSetAcrossIntervals) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeRepairNoopEntry(kT1, uuid, BSON("sz" << 1 << "hSet" << 0b0001LL)),
        makeWatermarkEntry(kT2),
        makeCheckpointEntry(
            kT2,
            {{uuid,
              CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 1, .count = 0},
                                           .hash = CollectionHash{0b0001}}}}),
        makeRepairNoopEntry(kT3, uuid, BSON("sz" << 2 << "ct" << 1 << "hSet" << 0b1000LL)),
        makeWatermarkEntry(kT4),
        makeCheckpointEntry(
            kT4,
            {{uuid,
              CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 3, .count = 1},
                                           .hash = CollectionHash{0b1000}}}})};
    applyBatch(validator, ops, {});
    expectValidatorMetrics(
        capturer, {.recorded = 2, .evicted = 2, .skipped = 0, .succeeded = 2, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, RepairHashSetWithCreate) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeRepairNoopEntry(kT1, uuid, BSON("sz" << 5 << "ct" << 2 << "hSet" << 0b1111LL)),
        makeWatermarkEntry(kT2),
        makeCheckpointEntry(
            kT2,
            {{uuid,
              CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 5, .count = 2},
                                           .hash = CollectionHash{0b1111}}}})};
    applyBatch(validator,
               ops,
               {{.ts = kT0,
                 .uuid = uuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 0, .count = 0},
                                  .hash = kEmptyCollectionValidationHash},
                     .state = DDLState::kCreated}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, RepairHashSetThenDrop) {
    otel::metrics::OtelMetricsCapturer capturer;
    const std::vector<repl::OplogEntry> ops{
        makeRepairNoopEntry(kT1, adoptUuid, BSON("sz" << 2 << "ct" << 1 << "hSet" << 0b1111LL)),
        makeWatermarkEntry(kT2),
        makeCheckpointEntry(kT2, {{adoptUuid, boost::none}})};
    applyBatch(validator,
               ops,
               {{.ts = Timestamp(Seconds(220), 0),
                 .uuid = adoptUuid,
                 .delta = ReplicatedMetadataDelta{.state = DDLState::kDropped}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, DropThenRepairHashSet) {
    otel::metrics::OtelMetricsCapturer capturer;
    const std::vector<repl::OplogEntry> ops{
        makeRepairNoopEntry(kT1, adoptUuid, BSON("sz" << 2 << "ct" << 1 << "hSet" << 0b1111LL)),
        makeWatermarkEntry(kT2),
        makeCheckpointEntry(kT2, {{adoptUuid, boost::none}})};
    applyBatch(validator,
               ops,
               {{.ts = kT0,
                 .uuid = adoptUuid,
                 .delta = ReplicatedMetadataDelta{.state = DDLState::kDropped}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

TEST_F(SizeCountCheckpointValidatorTest, RepairCommandAndCRUD) {
    otel::metrics::OtelMetricsCapturer capturer;
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeRepairNoopEntry(
            Timestamp(Seconds(150), 0), uuid, BSON("sz" << 2 << "hDiff" << 0b0010LL)),
        makeRepairNoopEntry(kT1, uuid, BSON("sz" << 3 << "ct" << 1 << "hSet" << 0b1000LL)),
        makeRepairNoopEntry(Timestamp(Seconds(240), 0), uuid, BSON("hDiff" << 0b0111LL)),
        makeWatermarkEntry(kT2),
        makeCheckpointEntry(
            kT2,
            {{uuid,
              CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 19, .count = 3},
                                           .hash = CollectionHash{0b1000} ^ CollectionHash{0b0100} ^
                                               CollectionHash{0b0111}}}})};
    applyBatch(validator,
               ops,
               {{.ts = kT0,
                 .uuid = uuid,
                 .delta =
                     ReplicatedMetadataDelta{
                         .metadata = {.sizeCount = CollectionSizeCount{.size = 10, .count = 1},
                                      .hash = CollectionHash{0b0001}}}},
                {.ts = Timestamp(Seconds(230), 0),
                 .uuid = uuid,
                 .delta = ReplicatedMetadataDelta{
                     .metadata = {.sizeCount = CollectionSizeCount{.size = 4, .count = 1},
                                  .hash = CollectionHash{0b0100}}}}});
    expectValidatorMetrics(
        capturer, {.recorded = 1, .evicted = 1, .skipped = 0, .succeeded = 1, .failed = 0});
}

DEATH_TEST_F(SizeCountCheckpointValidatorDeathTest,
             RepairHashSetWrongCheckpointHashFasserts,
             "13626005") {
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeRepairNoopEntry(kT1, uuid, BSON("hSet" << 0b1111LL)),
        makeWatermarkEntry(kT2),
        makeCheckpointEntry(
            kT2,
            {{uuid,
              CollectionReplicatedMetadata{.sizeCount = CollectionSizeCount{.size = 0, .count = 0},
                                           .hash = CollectionHash{0b0000}}}})};
    applyBatch(validator, ops, {});
}

DEATH_TEST_F(SizeCountCheckpointValidatorDeathTest,
             WatermarkTimestampIsMonotonicallyIncreasing,
             "Watermark timestamps should be monotonically increasing") {
    const std::vector<repl::OplogEntry> ops{makeWatermarkEntry(kT1), makeWatermarkEntry(kT1)};
    applyBatch(validator, ops, {});
}

DEATH_TEST_F(SizeCountCheckpointValidatorDeathTest,
             CollectionRecreateNotSupported,
             "Checkpoint validation does not support collection re-creation") {
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{makeWatermarkEntry(kT1)};
    applyBatch(
        validator,
        ops,
        {{.ts = kT0, .uuid = uuid, .delta = ReplicatedMetadataDelta{.state = DDLState::kDropped}},
         {.ts = kT0, .uuid = uuid, .delta = ReplicatedMetadataDelta{.state = DDLState::kCreated}}});
}

DEATH_TEST_F(SizeCountCheckpointValidatorDeathTest,
             PrimaryWritesCollectionCreatedAndDroppedInIntervalFasserts,
             "13626001") {
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeCheckpointEntry(kT1,
                            {{uuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 10, .count = 1}}}})};
    applyBatch(
        validator,
        ops,
        {{.ts = kT0,
          .uuid = uuid,
          .delta =
              ReplicatedMetadataDelta{
                  .metadata = {.sizeCount = CollectionSizeCount{.size = 0, .count = 0},
                               .hash = kEmptyCollectionValidationHash},
                  .state = DDLState::kCreated}},
         {.ts = kT0, .uuid = uuid, .delta = ReplicatedMetadataDelta{.state = DDLState::kDropped}}});
}

DEATH_TEST_F(SizeCountCheckpointValidatorDeathTest,
             PrimaryDropsCollectionCreatedAndDroppedInIntervalFasserts,
             "13626002") {
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{makeWatermarkEntry(kT1),
                                            makeCheckpointEntry(kT1, {{uuid, boost::none}})};
    applyBatch(
        validator,
        ops,
        {{.ts = kT0,
          .uuid = uuid,
          .delta =
              ReplicatedMetadataDelta{
                  .metadata = {.sizeCount = CollectionSizeCount{.size = 0, .count = 0},
                               .hash = kEmptyCollectionValidationHash},
                  .state = DDLState::kCreated}},
         {.ts = kT0, .uuid = uuid, .delta = ReplicatedMetadataDelta{.state = DDLState::kDropped}}});
}

DEATH_TEST_F(SizeCountCheckpointValidatorDeathTest,
             PrimaryWritesCollectionDroppedAcrossIntervalsFasserts,
             "13626004") {
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeCheckpointEntry(kT1,
                            {{uuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 100, .count = 10},
                                  .hash = kEmptyCollectionValidationHash}}}),
        makeWatermarkEntry(kT3),
        makeCheckpointEntry(kT3,
                            {{uuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 110, .count = 11}}}})};
    applyBatch(
        validator,
        ops,
        {{.ts = kT0,
          .uuid = uuid,
          .delta =
              ReplicatedMetadataDelta{
                  .metadata = {.sizeCount = CollectionSizeCount{.size = 100, .count = 10},
                               .hash = kEmptyCollectionValidationHash},
                  .state = DDLState::kCreated}},
         {.ts = kT2, .uuid = uuid, .delta = ReplicatedMetadataDelta{.state = DDLState::kDropped}}});
}

DEATH_TEST_F(SizeCountCheckpointValidatorDeathTest,
             PrimaryOmitsCollectionDroppedAcrossIntervalsFasserts,
             "13626006") {
    const UUID uuid = UUID::gen();
    const UUID otherUuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{
        makeWatermarkEntry(kT1),
        makeCheckpointEntry(kT1,
                            {{uuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 100, .count = 10},
                                  .hash = kEmptyCollectionValidationHash}}}),
        makeWatermarkEntry(kT3),
        makeCheckpointEntry(kT3,
                            {{otherUuid,
                              CollectionReplicatedMetadata{
                                  .sizeCount = CollectionSizeCount{.size = 20, .count = 2}}}})};
    applyBatch(
        validator,
        ops,
        {{.ts = kT0,
          .uuid = uuid,
          .delta =
              ReplicatedMetadataDelta{
                  .metadata = {.sizeCount = CollectionSizeCount{.size = 100, .count = 10},
                               .hash = kEmptyCollectionValidationHash},
                  .state = DDLState::kCreated}},
         {.ts = kT2, .uuid = uuid, .delta = ReplicatedMetadataDelta{.state = DDLState::kDropped}},
         {.ts = kT2,
          .uuid = otherUuid,
          .delta = ReplicatedMetadataDelta{
              .metadata = {.sizeCount = CollectionSizeCount{.size = 20, .count = 2}}}}});
}

DEATH_TEST_F(SizeCountCheckpointValidatorDeathTest,
             WatermarkTimestampIsNotUnique,
             "Timestamp of a replicated metadata delta") {
    const UUID uuid = UUID::gen();
    const std::vector<repl::OplogEntry> ops{makeWatermarkEntry(kT1)};
    applyBatch(validator,
               ops,
               std::vector<ValidatorDeltaRecord>{
                   {.ts = kT1,
                    .uuid = uuid,
                    .delta = ReplicatedMetadataDelta{
                        .metadata = {.sizeCount = CollectionSizeCount{.size = 50, .count = 5}}}}});
}

}  // namespace
}  // namespace replicated_fast_count
}  // namespace mongo
