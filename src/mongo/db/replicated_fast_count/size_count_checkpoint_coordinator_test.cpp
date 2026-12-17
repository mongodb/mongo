// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/replicated_fast_count/size_count_checkpoint_coordinator.h"

#include "mongo/db/client.h"
#include "mongo/db/record_id_helpers.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_metrics.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_test_helpers.h"
#include "mongo/db/replicated_fast_count/size_count_checkpoint_oplog_tailer.h"
#include "mongo/db/replicated_fast_count/size_count_store.h"
#include "mongo/db/replicated_fast_count/size_count_timestamp_store.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/db/topology/vector_clock/vector_clock_mutable.h"
#include "mongo/otel/metrics/metric_names.h"
#include "mongo/otel/metrics/metrics_test_util.h"
#include "mongo/stdx/thread.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/uuid.h"

#include <cstdint>
#include <limits>
#include <vector>

namespace mongo::replicated_fast_count {
namespace {

using otel::metrics::MetricNames;
using otel::metrics::OtelMetricsCapturer;
using test_helpers::waitForFlush;
using test_helpers::waitForFlushFailpoint;

class SizeCountCheckpointCoordinatorTest : public CatalogTestFixture {
public:
    Options makeServiceContextOptions() override {
        return CatalogTestFixture::makeServiceContextOptions().setPersistenceProvider(
            std::make_unique<test_helpers::ReplicatedFastCountTestPersistenceProvider>());
    }

protected:
    void setUp() override {
        CatalogTestFixture::setUp();
        _opCtx = operationContext();

        auto stores = test_helpers::createContainerFastCountStores(_opCtx);
        _sizeCountStore = std::move(stores.sizeCountStore);
        _timestampStore = std::move(stores.timestampStore);

        _coordinator = std::make_unique<SizeCountCheckpointCoordinator>(
            *_sizeCountStore, *_timestampStore, oplogUuid(), Timestamp::min());
    }

    UUID oplogUuid() const {
        AutoGetOplogFastPath oplogRead(_opCtx, OplogAccessMode::kRead);
        return oplogRead.getCollection()->uuid();
    }

    void tearDown() override {
        _coordinator.reset();
        CatalogTestFixture::tearDown();
    }

    boost::optional<Timestamp> readTimestampStore() {
        Lock::GlobalLock lk(_opCtx, MODE_IS);
        return _timestampStore->read(_opCtx);
    }

    boost::optional<SizeCountStore::Entry> readMetadataStore(UUID uuid) {
        Lock::GlobalLock lk(_opCtx, MODE_IS);
        return _sizeCountStore->read(_opCtx, uuid);
    }

    OperationContext* _opCtx = nullptr;
    std::unique_ptr<SizeCountStore> _sizeCountStore;
    std::unique_ptr<SizeCountTimestampStore> _timestampStore;
    std::unique_ptr<SizeCountCheckpointCoordinator> _coordinator;
};

TEST_F(SizeCountCheckpointCoordinatorTest, MultipleRequestFlushCallsBeforeFlushAreCoalesced) {
    // _flushRequested is a bool: N calls collapse to a single pending flush.
    for (int i = 0; i < 10; ++i) {
        _coordinator->requestFlush();
    }
    ASSERT_TRUE(_coordinator->isFlushRequested_ForTest());
}

class SizeCountCheckpointCoordinatorWithOplogTest : public SizeCountCheckpointCoordinatorTest {
protected:
    void setUp() override {
        SizeCountCheckpointCoordinatorTest::setUp();
        // Register an OpObserver so that watermark entries written by the flusher thread are
        // actually written to the oplog.
        test_helpers::registerOpObserverForTest(getServiceContext());
    }

    void writeInsert(Timestamp ts, int32_t sizeDelta = 10) {
        test_helpers::writeToOplog(
            operationContext(),
            test_helpers::makeOplogEntry(ts, _collA, repl::OpTypeEnum::kInsert, sizeDelta));
        repl::signalOplogWaiters();
    }


    Timestamp waitForFlush() {
        return test_helpers::waitForFlush(
            _opCtx, *_timestampStore, [&] { _coordinator->requestFlush(); });
    }

    const test_helpers::NsAndUUID _collA{
        .nss = NamespaceString::createNamespaceString_forTest("coordinator_test", "collA"),
        .uuid = UUID::gen(),
    };
};

TEST_F(SizeCountCheckpointCoordinatorWithOplogTest, FlushFailureIncrementsFlushFailureCountMetric) {
    OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        GTEST_SKIP() << "Skipping test due to OTel metrics being unavailable in this build";
    }

    // Configure failpoint before starting the flusher and tailer threads.
    FailPointEnableBlock failFp("failDuringFlush");
    _coordinator->startup(getServiceContext());

    // Write an oplog entry so the flusher has something to flush.
    writeInsert(Timestamp(1, 1));

    // Spawn a separate thread to requestFlush() until the failpoint is reached.
    waitForFlushFailpoint(failFp, [&] { _coordinator->requestFlush(); });

    // The destructor joins the flush thread. The join cannot return until the thread has run the
    // loop's catch (incrementing the failure metric) and exited, so the assertions need no
    // polling.
    _coordinator.reset();

    // The flusher may receive several signals before the driver thread stops, and each iteration
    // will increment the failure metric. The failpoint is never disabled, though, so the other
    // metrics must be zero.
    EXPECT_GE(capturer.readInt64Counter(MetricNames::kReplicatedFastCountFlushFailureCount), 1);
    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountFlushSuccessCount), 0);
    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountFlushedDocsTotal), 0);
}

TEST_F(SizeCountCheckpointCoordinatorWithOplogTest, FlushWithNoNewDataIsNoop) {
    FailPointEnableBlock sleepFp("sleepAfterFlush");
    _coordinator->startup(getServiceContext());
    // Spawn a separate thread to requestFlush() until the failpoint is reached because there is a
    // race between calling startup() and calling requestFlush().
    waitForFlushFailpoint(sleepFp, [&] { _coordinator->requestFlush(); });

    ASSERT_FALSE(readTimestampStore().has_value());
}

TEST_F(SizeCountCheckpointCoordinatorWithOplogTest, FlushWithNoNewDataPreservesPersistedTimestamp) {
    const Timestamp persistedTs(10, 5);
    {
        Lock::GlobalLock writeLock(_opCtx, MODE_IX);
        WriteUnitOfWork wuow(_opCtx);
        _timestampStore->insert(_opCtx, persistedTs);
        wuow.commit();
    }
    // Write an oplog entry at persistedTs so scanToNoHolesEOF() can seekExact() to it (simulating
    // that the previous checkpoint run had processed up to this point and the entry is still in the
    // oplog).
    writeInsert(persistedTs);

    auto coordinator = std::make_unique<SizeCountCheckpointCoordinator>(
        *_sizeCountStore, *_timestampStore, oplogUuid(), persistedTs);

    FailPointEnableBlock sleepFp("sleepAfterFlush");
    coordinator->startup(getServiceContext());
    // Spawn a separate thread to requestFlush() until the failpoint is reached because there is a
    // race between calling startup() and calling requestFlush().
    waitForFlushFailpoint(sleepFp, [&] { coordinator->requestFlush(); });

    ASSERT_EQ(readTimestampStore(), boost::optional<Timestamp>(persistedTs));
}

TEST_F(SizeCountCheckpointCoordinatorWithOplogTest, FlushAdvancesTimestampAfterTailCycle) {
    _coordinator->startup(getServiceContext());
    EXPECT_FALSE(readTimestampStore().has_value());

    writeInsert(Timestamp(10, 1));

    const Timestamp validAsOf = waitForFlush();

    EXPECT_EQ(readTimestampStore(), validAsOf);
}

TEST_F(SizeCountCheckpointCoordinatorWithOplogTest, FailedFlushRetries) {
    _coordinator->startup(getServiceContext());
    writeInsert(Timestamp(10, 1), /*sizeDelta=*/50);

    {
        FailPointEnableBlock failFp("failDuringFlush");

        // Spawn a separate thread to requestFlush() until the failpoint is reached because there is
        // a race between calling startup() and calling requestFlush().
        waitForFlushFailpoint(failFp, [&] { _coordinator->requestFlush(); });
    }

    const Timestamp validAsOf = waitForFlush();

    EXPECT_EQ(readTimestampStore(), validAsOf);
    EXPECT_EQ(readMetadataStore(_collA.uuid),
              (SizeCountStore::Entry{
                  .timestamp = validAsOf, .size = 50, .count = 1, .hash = boost::none}));
}

TEST_F(SizeCountCheckpointCoordinatorTest,
       DestructorJoinsBackgroundThreadsWithoutExplicitShutdown) {
    {
        auto localCoord = std::make_unique<SizeCountCheckpointCoordinator>(
            *_sizeCountStore, *_timestampStore, oplogUuid(), Timestamp::min());
        localCoord->startup(getServiceContext());
        // Destructor joins the worker threads.
    }
    // Reaching here without a hang or crash confirms the destructor joined successfully.
}

TEST_F(SizeCountCheckpointCoordinatorTest, DestructorDuringFlushCycleInterruptsAndCompletes) {
    OtelMetricsCapturer capturer;
    _coordinator->startup(getServiceContext());

    stdx::thread destroyer;
    {
        FailPointEnableBlock hangFp("hangAfterReplicatedFastCountSnapshot");

        _coordinator->requestFlush();
        hangFp.wait();

        // Destroy the coordinator while the flush thread is stalled inside flush().
        // The destructor interrupts the flush thread's opCtx, but the thread cannot unblock
        // until the failpoint is disabled (pauseWhileSet does not check the opCtx).
        destroyer = stdx::thread([&] { _coordinator.reset(); });

        // Scope exit: disables failpoint. The flush thread then observes the interrupted opCtx
        // and surfaces InterruptedDueToReplStateChange, which the flush loop treats as a benign
        // replication-state change (not a flush failure) before exiting the loop.
    }

    destroyer.join();

    // The destruction interrupt is a replication-state change, not a flush failure.
    if (capturer.canReadMetrics()) {
        ASSERT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountFlushFailureCount), 0);
    }
}

TEST_F(SizeCountCheckpointCoordinatorTest, ConcurrentRequestFlushAndDestructorNeverDeadlocks) {
    for (int i = 0; i < 50; ++i) {
        auto coordinator = std::make_shared<SizeCountCheckpointCoordinator>(
            *_sizeCountStore, *_timestampStore, oplogUuid(), Timestamp::min());
        coordinator->startup(getServiceContext());

        // The flusher thread holds a copy of the shared_ptr to keep the coordinator alive
        // while it calls requestFlush(). The main thread releases its copy concurrently,
        // which may trigger the destructor if the flusher has already finished.
        stdx::thread flusher([coordinator] {
            for (int j = 0; j < 5; ++j) {
                coordinator->requestFlush();
            }
        });
        stdx::thread destroyer([&] { coordinator.reset(); });

        flusher.join();
        destroyer.join();
    }
}

/**
 * Round-trip coverage for the validation hash over the production flush path: the tailer scans the
 * oplog, the buffer accumulates, and `flusher::flush()` persists.
 */
class SizeCountCheckpointCoordinatorHashTest : public CatalogTestFixture {
public:
    Options makeServiceContextOptions() override {
        return CatalogTestFixture::makeServiceContextOptions().setPersistenceProvider(
            std::make_unique<test_helpers::ReplicatedFastCountTestPersistenceProvider>());
    }

protected:
    // The three hashes overlap in their set bits, so an expectation written as an XOR of them does
    // not also hold for a sum or a bitwise or. `kHashB` has its high bit set so a value that does
    // not survive the int64 encoding on the wire or on disk is caught.
    static constexpr CollectionHash kHashA{0x0123456789ABCDEF};
    static constexpr CollectionHash kHashB{0xF0E1D2C3B4A59687ULL};
    static constexpr CollectionHash kHashC{0x00FF00FF00FF00FF};

    void setUp() override {
        CatalogTestFixture::setUp();
        _opCtx = operationContext();

        // Register an OpObserver so that watermark entries written by the flusher thread are
        // actually written to the oplog and then seen in waitForFlush() below.
        test_helpers::registerOpObserverForTest(getServiceContext());

        auto stores = test_helpers::createContainerFastCountStores(_opCtx);
        _sizeCountStore = std::move(stores.sizeCountStore);
        _timestampStore = std::move(stores.timestampStore);
        _coordinator = std::make_unique<SizeCountCheckpointCoordinator>(
            *_sizeCountStore, *_timestampStore, oplogUuid(), Timestamp::min());
        _coordinator->startup(getServiceContext());
    }

    void tearDown() override {
        _coordinator.reset();
        CatalogTestFixture::tearDown();
    }

    UUID oplogUuid() const {
        AutoGetOplogFastPath oplogRead(_opCtx, OplogAccessMode::kRead);
        return oplogRead.getCollection()->uuid();
    }

    // Runs one tail-then-flush cycle using the production flusher's watermark. Returns the
    // watermark's timestamp, which is the valid-as-of the flush persists.
    Timestamp flush() {
        return waitForFlush(_opCtx, *_timestampStore, [&] { _coordinator->requestFlush(); });
    }

    int64_t oplogEntrySize(Timestamp ts) {
        AutoGetOplogFastPath oplogRead(_opCtx, OplogAccessMode::kRead);
        const RecordId rid =
            unittest::assertGet(record_id_helpers::keyForOptime(ts, KeyFormat::Long));
        RecordData data;
        EXPECT_TRUE(oplogRead.getCollection()->getRecordStore()->findRecord(
            _opCtx, *shard_role_details::getRecoveryUnit(_opCtx), rid, &data));
        return data.size();
    }

    void writeOplogEntry(const repl::OplogEntry& entry) {
        test_helpers::writeToOplog(_opCtx, entry);
        repl::signalOplogWaiters();
    }

    // Writes an oplog entry for an insert, update, or delete on 'coll' carrying 'sizeDelta' and
    // 'hash' in its size metadata.
    void writeCrudEntry(Timestamp ts,
                        const test_helpers::NsAndUUID& coll,
                        repl::OpTypeEnum opType,
                        int32_t sizeDelta,
                        boost::optional<CollectionHash> hash) {
        writeOplogEntry(test_helpers::makeOplogEntry(ts, coll, opType, sizeDelta, hash));
    }

    // Builds one applyOps entry of a chained (unprepared) transaction on '_collA', holding a single
    // insert of 10 bytes whose size metadata carries 'hash'.
    repl::OplogEntry makeChainedApplyOps(Timestamp ts,
                                         CollectionHash hash,
                                         repl::OpTime prevOpTime,
                                         bool isPartialTxn = true) {
        BSONObjBuilder oBuilder;
        {
            BSONArrayBuilder innerOpsBuilder(oBuilder.subarrayStart("applyOps"));
            innerOpsBuilder.append(BSON("op" << "i"
                                             << "ns" << _collA.nss.ns_forTest() << "ui"
                                             << _collA.uuid << "o"
                                             << BSON("_id" << static_cast<int>(ts.getInc())) << "m"
                                             << BSON("sz" << 10 << "h" << hash)));
        }
        if (isPartialTxn) {
            oBuilder.append("partialTxn", true);
        }
        return repl::DurableOplogEntry{repl::DurableOplogEntryParams{
            .opTime = repl::OpTime(ts, 1),
            .opType = repl::OpTypeEnum::kCommand,
            .nss = NamespaceString::kAdminCommandNamespace,
            .oField = oBuilder.obj(),
            .wallClockTime = Date_t::now(),
            .prevWriteOpTimeInTransaction = prevOpTime,
        }};
    }

    boost::optional<SizeCountStore::Entry> readSizeCount(UUID uuid) {
        Lock::GlobalLock lk(_opCtx, MODE_IS);
        return _sizeCountStore->read(_opCtx, uuid);
    }

    // Writes a repairReplicatedMetadata no-op entry for 'coll' carrying 'metadata'.
    void writeRepairNoop(const test_helpers::NsAndUUID& coll, BSONObj metadata) {
        writeOplogEntry(repl::DurableOplogEntry{repl::DurableOplogEntryParams{
            .opTime = repl::OpTime(nextTs(), 1),
            .opType = repl::OpTypeEnum::kNoop,
            .nss = NamespaceString(),
            .oField = BSON("msg" << "Repairing collection's replicated metadata with diffs"),
            .o2Field = BSON("type" << "repairReplicatedMetadata"
                                   << "uuid" << coll.uuid << "m" << metadata),
            .wallClockTime = Date_t::now(),
        }});
    }

    const test_helpers::NsAndUUID _collA{
        .nss = NamespaceString::createNamespaceString_forTest("coordinator_hash_test", "collA"),
        .uuid = UUID::gen(),
    };
    const test_helpers::NsAndUUID _collB{
        .nss = NamespaceString::createNamespaceString_forTest("coordinator_hash_test", "collB"),
        .uuid = UUID::gen(),
    };
    const test_helpers::NsAndUUID _preimages{
        .nss = NamespaceString::kChangeStreamPreImagesNamespace,
        .uuid = UUID::gen(),
    };

    OperationContext* _opCtx = nullptr;
    std::unique_ptr<SizeCountStore> _sizeCountStore;
    std::unique_ptr<SizeCountTimestampStore> _timestampStore;
    std::unique_ptr<SizeCountCheckpointCoordinator> _coordinator;

    // Allocates monotonically increasing oplog timestamps from the service's VectorClock so every
    // test entry and every flusher-written watermark advances strictly past the tailer's cursor.
    Timestamp nextTs() {
        return VectorClockMutable::get(_opCtx)->tickClusterTime(1).asTimestamp();
    }
};

// The `h` on a single oplog entry is parsed out of the oplog and lands in the persisted
// entry. The oplog collection's own entry carries no hash, since its deltas are byte counts of
// records rather than document contributions.
TEST_F(SizeCountCheckpointCoordinatorHashTest, HashOnOplogEntryPersistedOnCheckpoint) {
    const Timestamp ts = nextTs();
    writeCrudEntry(ts, _collA, repl::OpTypeEnum::kInsert, 10 /*sizeDelta=*/, kHashA);

    // The flush terminates the batch at a freshly written watermark, whose timestamp becomes
    // the checkpoint's valid-as-of.
    const Timestamp expectedValidAsOf = flush();

    const SizeCountStore::Entry expectedEntry{
        .timestamp = expectedValidAsOf, .size = 10, .count = 1, .hash = kHashA};
    const auto entry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(expectedEntry, *entry);

    const auto oplogEntry = readSizeCount(oplogUuid());
    ASSERT_TRUE(oplogEntry.has_value());
    EXPECT_FALSE(oplogEntry->hash.has_value());
}

// The hashes on the entries scanned within one checkpoint are XOR-folded into the persisted
// hash.
TEST_F(SizeCountCheckpointCoordinatorHashTest, HashesWithinCheckpointAreXorFolded) {
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 10 /*sizeDelta=*/, kHashA);
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 20 /*sizeDelta=*/, kHashB);
    // An update's `h` is already the pre-image XOR the post-image, so it folds in like any other
    // contribution and leaves the count unchanged.
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kUpdate, 5 /*sizeDelta=*/, kHashC);

    const Timestamp expectedValidAsOf = flush();

    const SizeCountStore::Entry expectedEntry{
        .timestamp = expectedValidAsOf, .size = 35, .count = 2, .hash = kHashA ^ kHashB ^ kHashC};
    const auto entry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(expectedEntry, *entry);
}

// Deleting the document that was inserted folds its contribution back out, leaving the hash
// of an empty collection. The persisted hash is 0, which is distinct from an absent hash.
TEST_F(SizeCountCheckpointCoordinatorHashTest, InsertThenDeleteFoldsBackToEmptyCollectionHash) {
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 10 /*sizeDelta=*/, kHashA);
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kDelete, -10 /*sizeDelta=*/, kHashA);

    const Timestamp expectedValidAsOf = flush();

    const SizeCountStore::Entry expectedEntry{.timestamp = expectedValidAsOf,
                                              .size = 0,
                                              .count = 0,
                                              .hash = kEmptyCollectionValidationHash};
    const auto entry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(expectedEntry, *entry);
}

// An entry that carries a size delta but no `h` invalidates the hash for the whole
// checkpoint, so no hash is persisted even though the size and count still are.
TEST_F(SizeCountCheckpointCoordinatorHashTest, EntryWithoutHashInvalidatesPersistedHash) {
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 10 /*sizeDelta=*/, kHashA);
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 20 /*sizeDelta=*/, boost::none);

    const Timestamp expectedValidAsOf = flush();

    const SizeCountStore::Entry expectedEntry{
        .timestamp = expectedValidAsOf, .size = 30, .count = 2, .hash = boost::none};
    const auto entry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(expectedEntry, *entry);
}

// A later checkpoint folds its hashes into the one already persisted rather than replacing
// it.
TEST_F(SizeCountCheckpointCoordinatorHashTest, HashFoldsIntoPersistedHashAcrossCheckpoints) {
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 10 /*sizeDelta=*/, kHashA);

    const Timestamp expectedValidAsOf1 = flush();
    {
        const SizeCountStore::Entry expectedEntry{
            .timestamp = expectedValidAsOf1, .size = 10, .count = 1, .hash = kHashA};
        const auto entry = readSizeCount(_collA.uuid);
        ASSERT_TRUE(entry.has_value());
        EXPECT_EQ(expectedEntry, *entry);
    }

    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 20 /*sizeDelta=*/, kHashB);

    const Timestamp expectedValidAsOf2 = flush();

    const SizeCountStore::Entry expectedEntry{
        .timestamp = expectedValidAsOf2, .size = 30, .count = 2, .hash = kHashA ^ kHashB};
    const auto entry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(expectedEntry, *entry);
}

// A checkpoint that cannot account for every contribution clears the hash a previous
// checkpoint persisted, so a stale value is never left behind as if it were still valid.
TEST_F(SizeCountCheckpointCoordinatorHashTest, MissingHashInLaterCheckpointClearsPersistedHash) {
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 10 /*sizeDelta=*/, kHashA);

    flush();

    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 20 /*sizeDelta=*/, boost::none);

    const Timestamp expectedValidAsOf = flush();

    const SizeCountStore::Entry expectedEntry{
        .timestamp = expectedValidAsOf, .size = 30, .count = 2, .hash = boost::none};
    const auto entry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(expectedEntry, *entry);
}

// Once a collection's persisted hash has been invalidated, later checkpoints do not resume
// tracking it, because a hash folded over only part of the collection's history is not usable.
TEST_F(SizeCountCheckpointCoordinatorHashTest, InvalidatedHashIsNotResumedByLaterCheckpoint) {
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 10 /*sizeDelta=*/, boost::none);

    flush();

    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 20 /*sizeDelta=*/, kHashA);

    const Timestamp expectedValidAsOf = flush();

    const SizeCountStore::Entry expectedEntry{
        .timestamp = expectedValidAsOf, .size = 30, .count = 2, .hash = boost::none};
    const auto entry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(expectedEntry, *entry);
}

// A collection that was already being tracked before hash validation existed never starts
// reporting a hash, however many hash-carrying entries are checkpointed for it afterwards. A hash
// folded over only the entries seen since the upgrade would not describe the collection's full
// contents, so it must stay absent until something reseeds it.
TEST_F(SizeCountCheckpointCoordinatorHashTest, HashStaysAbsentForCollectionTrackedBeforeHashes) {
    test_helpers::insertSizeCountEntry(
        _opCtx,
        *_sizeCountStore,
        _collA.uuid,
        SizeCountStore::Entry{.timestamp = nextTs(), .size = 100, .count = 3, .hash = boost::none});

    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 10 /*sizeDelta=*/, kHashA);

    const Timestamp expectedValidAsOf1 = flush();
    {
        const SizeCountStore::Entry expectedEntry{
            .timestamp = expectedValidAsOf1, .size = 110, .count = 4, .hash = boost::none};
        const auto entry = readSizeCount(_collA.uuid);
        ASSERT_TRUE(entry.has_value());
        EXPECT_EQ(expectedEntry, *entry);
    }

    // A second checkpoint does not pick the hash back up either.
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 20 /*sizeDelta=*/, kHashB);

    const Timestamp expectedValidAsOf2 = flush();

    const SizeCountStore::Entry expectedEntry{
        .timestamp = expectedValidAsOf2, .size = 130, .count = 5, .hash = boost::none};
    const auto entry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(expectedEntry, *entry);
}

// Each collection accumulates only its own contributions, and one collection's missing hash
// does not invalidate another's.
TEST_F(SizeCountCheckpointCoordinatorHashTest, HashesTrackedPerCollection) {
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 10 /*sizeDelta=*/, kHashA);
    writeCrudEntry(nextTs(), _collB, repl::OpTypeEnum::kInsert, 20 /*sizeDelta=*/, kHashB);
    writeCrudEntry(nextTs(), _collB, repl::OpTypeEnum::kInsert, 30 /*sizeDelta=*/, boost::none);

    const Timestamp expectedValidAsOf = flush();

    const auto entryA = readSizeCount(_collA.uuid);
    ASSERT_TRUE(entryA.has_value());
    EXPECT_EQ((SizeCountStore::Entry{
                  .timestamp = expectedValidAsOf, .size = 10, .count = 1, .hash = kHashA}),
              *entryA);

    const auto entryB = readSizeCount(_collB.uuid);
    ASSERT_TRUE(entryB.has_value());
    EXPECT_EQ((SizeCountStore::Entry{
                  .timestamp = expectedValidAsOf, .size = 50, .count = 2, .hash = boost::none}),
              *entryB);
}

// Hashes on the inner operations of an `applyOps` entry are folded the same way as those on
// standalone entries.
TEST_F(SizeCountCheckpointCoordinatorHashTest, HashesOnApplyOpsInnerOpsAreFolded) {
    const Timestamp ts = nextTs();

    BSONArrayBuilder innerOpsBuilder;
    innerOpsBuilder.append(BSON("op" << "i"
                                     << "ns" << _collA.nss.ns_forTest() << "ui" << _collA.uuid
                                     << "o" << BSON("_id" << 1) << "m"
                                     << BSON("sz" << 10 << "h" << kHashA)));
    innerOpsBuilder.append(BSON("op" << "i"
                                     << "ns" << _collA.nss.ns_forTest() << "ui" << _collA.uuid
                                     << "o" << BSON("_id" << 2) << "m"
                                     << BSON("sz" << 20 << "h" << kHashB)));
    innerOpsBuilder.append(BSON("op" << "i"
                                     << "ns" << _collB.nss.ns_forTest() << "ui" << _collB.uuid
                                     << "o" << BSON("_id" << 3) << "m"
                                     << BSON("sz" << 30 << "h" << kHashC)));

    const repl::OplogEntry applyOpsEntry = repl::DurableOplogEntry{repl::DurableOplogEntryParams{
        .opTime = repl::OpTime(ts, 1),
        .opType = repl::OpTypeEnum::kCommand,
        .nss = NamespaceString::kAdminCommandNamespace,
        .oField = BSON("applyOps" << innerOpsBuilder.arr()),
        .wallClockTime = Date_t::now(),
    }};
    writeOplogEntry(applyOpsEntry);

    const Timestamp expectedValidAsOf = flush();

    const auto entryA = readSizeCount(_collA.uuid);
    ASSERT_TRUE(entryA.has_value());
    EXPECT_EQ((SizeCountStore::Entry{
                  .timestamp = expectedValidAsOf, .size = 30, .count = 2, .hash = kHashA ^ kHashB}),
              *entryA);

    const auto entryB = readSizeCount(_collB.uuid);
    ASSERT_TRUE(entryB.has_value());
    EXPECT_EQ((SizeCountStore::Entry{
                  .timestamp = expectedValidAsOf, .size = 30, .count = 1, .hash = kHashC}),
              *entryB);
}

// A collection created and written to within the same checkpoint takes the insert path into
// the store, and the created collection's identity hash folds together with the write's hash.
TEST_F(SizeCountCheckpointCoordinatorHashTest, HashPersistedForCollectionCreatedInCheckpoint) {
    writeOplogEntry(test_helpers::makeCreateOplogEntry(nextTs(), _collA));
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 10 /*sizeDelta=*/, kHashA);

    const Timestamp expectedValidAsOf = flush();

    const SizeCountStore::Entry expectedEntry{.timestamp = expectedValidAsOf,
                                              .size = 10,
                                              .count = 1,
                                              .hash = kEmptyCollectionValidationHash ^ kHashA};
    const auto entry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(expectedEntry, *entry);
}

// A repair hash diff in the same checkpoint as the collection's creation folds into the
// empty-collection hash like any other contribution. Creation establishes a present hash, so this
// adjusts a known value rather than seeding an absent one.
TEST_F(SizeCountCheckpointCoordinatorHashTest, RepairHashDiffFoldsIntoCreatedCollectionHash) {
    writeOplogEntry(test_helpers::makeCreateOplogEntry(nextTs(), _collA));
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 10 /*sizeDelta=*/, kHashA);
    writeOplogEntry(repl::DurableOplogEntry{repl::DurableOplogEntryParams{
        .opTime = repl::OpTime(nextTs(), 1),
        .opType = repl::OpTypeEnum::kNoop,
        .nss = NamespaceString(),
        .oField = BSON("msg" << "Repairing collection's replicated metadata with diffs"),
        .o2Field = BSON("type" << "repairReplicatedMetadata"
                               << "uuid" << _collA.uuid << "m" << BSON("hDiff" << kHashB)),
        .wallClockTime = Date_t::now(),
    }});

    const Timestamp validAsOf = flush();

    const SizeCountStore::Entry expectedEntry{.timestamp = validAsOf,
                                              .size = 10,
                                              .count = 1,
                                              .hash =
                                                  kEmptyCollectionValidationHash ^ kHashA ^ kHashB};
    const auto entry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(expectedEntry, *entry);
}

// A repair noop's hash set replaces the persisted hash, absent or present, with exactly the set
// value while its size and count diffs still apply. Later checkpoints fold into the set value.
TEST_F(SizeCountCheckpointCoordinatorHashTest, RepairHashSetReplacesPersistedHashThenFolds) {
    const std::vector<boost::optional<CollectionHash>> persistedHashes{boost::none, kHashC};
    const std::vector<CollectionHash> setHashes{kEmptyCollectionValidationHash,
                                                CollectionHash{0xffff'ffff'ffff'ffffULL},
                                                CollectionHash{0x8000'0000'0000'0000ULL},
                                                CollectionHash{0x7fff'ffff'ffff'ffffULL},
                                                kHashA};

    for (const auto& persistedHash : persistedHashes) {
        for (const CollectionHash& setHash : setHashes) {
            const test_helpers::NsAndUUID coll{.nss = _collA.nss, .uuid = UUID::gen()};
            test_helpers::insertSizeCountEntry(
                _opCtx,
                *_sizeCountStore,
                coll.uuid,
                SizeCountStore::Entry{
                    .timestamp = nextTs(), .size = 1000, .count = 10, .hash = persistedHash});

            writeRepairNoop(coll, BSON("sz" << 100 << "ct" << 5 << "hSet" << setHash));
            const Timestamp validAsOf1 = flush();
            {
                const SizeCountStore::Entry expectedEntry{
                    .timestamp = validAsOf1, .size = 1100, .count = 15, .hash = setHash};
                const auto entry = readSizeCount(coll.uuid);
                ASSERT_TRUE(entry.has_value());
                EXPECT_EQ(expectedEntry, *entry);
            }

            writeCrudEntry(nextTs(), coll, repl::OpTypeEnum::kInsert, 20 /*sizeDelta=*/, kHashB);
            const Timestamp validAsOf2 = flush();
            const SizeCountStore::Entry expectedEntry{
                .timestamp = validAsOf2, .size = 1120, .count = 16, .hash = setHash ^ kHashB};
            const auto entry = readSizeCount(coll.uuid);
            ASSERT_TRUE(entry.has_value());
            EXPECT_EQ(expectedEntry, *entry);
        }
    }
}

// A set on a collection created in the same checkpoint inserts the entry with the set hash, and
// deltas after the set fold into it, both in that checkpoint and in later ones.
TEST_F(SizeCountCheckpointCoordinatorHashTest, RepairHashSetAfterCreateThenFolds) {
    writeOplogEntry(test_helpers::makeCreateOplogEntry(nextTs(), _collA));
    writeRepairNoop(_collA, BSON("hSet" << kHashA));
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 10 /*sizeDelta=*/, kHashB);

    const Timestamp validAsOf1 = flush();
    {
        const SizeCountStore::Entry expectedEntry{
            .timestamp = validAsOf1, .size = 10, .count = 1, .hash = kHashA ^ kHashB};
        const auto entry = readSizeCount(_collA.uuid);
        ASSERT_TRUE(entry.has_value());
        EXPECT_EQ(expectedEntry, *entry);
    }

    constexpr CollectionHash repairHash{0x0F0F0F0F0F0F0F0F};
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 20 /*sizeDelta=*/, kHashC);
    writeRepairNoop(_collA, BSON("hDiff" << repairHash));

    const Timestamp validAsOf2 = flush();
    const SizeCountStore::Entry expectedEntry{.timestamp = validAsOf2,
                                              .size = 30,
                                              .count = 2,
                                              .hash = kHashA ^ kHashB ^ kHashC ^ repairHash};
    const auto entry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(expectedEntry, *entry);
}

// A set on a collection dropped later in the same checkpoint leaves no entry behind.
TEST_F(SizeCountCheckpointCoordinatorHashTest, RepairHashSetThenDropRemovesEntry) {
    test_helpers::insertSizeCountEntry(
        _opCtx,
        *_sizeCountStore,
        _collA.uuid,
        SizeCountStore::Entry{
            .timestamp = nextTs(), .size = 1000, .count = 10, .hash = boost::none});
    writeRepairNoop(_collA, BSON("hSet" << kHashA));
    writeOplogEntry(test_helpers::makeDropOplogEntry(nextTs(), _collA));

    flush();

    EXPECT_FALSE(readSizeCount(_collA.uuid).has_value());
}

// A collection created with no writes persists the hash of an empty collection, which later
// contributions fold into.
TEST_F(SizeCountCheckpointCoordinatorHashTest, CreateWithoutWritesPersistsEmptyCollectionHash) {
    writeOplogEntry(test_helpers::makeCreateOplogEntry(nextTs(), _collA));

    const Timestamp expectedValidAsOf1 = flush();
    {
        const SizeCountStore::Entry expectedEntry{.timestamp = expectedValidAsOf1,
                                                  .size = 0,
                                                  .count = 0,
                                                  .hash = kEmptyCollectionValidationHash};
        const auto entry = readSizeCount(_collA.uuid);
        ASSERT_TRUE(entry.has_value());
        EXPECT_EQ(expectedEntry, *entry);
    }

    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 10 /*sizeDelta=*/, kHashA);

    const Timestamp expectedValidAsOf2 = flush();

    const SizeCountStore::Entry expectedEntry{
        .timestamp = expectedValidAsOf2, .size = 10, .count = 1, .hash = kHashA};
    const auto entry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(expectedEntry, *entry);
}

// Dropping a collection removes its persisted entry, hash included, and re-creating the same
// UUID starts a fresh hash rather than resurrecting the dropped one.
TEST_F(SizeCountCheckpointCoordinatorHashTest, DropRemovesPersistedHashAndRecreateStartsFresh) {
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 10 /*sizeDelta=*/, kHashA);

    flush();

    writeOplogEntry(test_helpers::makeDropOplogEntry(nextTs(), _collA));

    flush();
    EXPECT_FALSE(readSizeCount(_collA.uuid).has_value());

    writeOplogEntry(test_helpers::makeCreateOplogEntry(nextTs(), _collA));
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 20 /*sizeDelta=*/, kHashB);

    const Timestamp expectedValidAsOf = flush();

    const SizeCountStore::Entry expectedEntry{.timestamp = expectedValidAsOf,
                                              .size = 20,
                                              .count = 1,
                                              .hash = kEmptyCollectionValidationHash ^ kHashB};
    const auto entry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(expectedEntry, *entry);
}

TEST_F(SizeCountCheckpointCoordinatorHashTest, OplogTruncateRangeUpdatesPersistedMetadata) {
    const UUID oplogId = oplogUuid();
    test_helpers::insertSizeCountEntry(
        _opCtx,
        *_sizeCountStore,
        oplogId,
        SizeCountStore::Entry{.timestamp = nextTs(), .size = 1000, .count = 10, .hash = kHashA});
    const auto before = readSizeCount(oplogId);
    ASSERT_TRUE(before.has_value());
    ASSERT_EQ(before->hash, kHashA);
    // Seeding the metadata also logs a container write, whose physical oplog bytes are counted.
    const auto setupSizeCount =
        test_helpers::scanForAccurateSizeCount(_opCtx, NamespaceString::kRsOplogNamespace);
    const auto truncate = test_helpers::makeTruncateRangeOplogEntry(
        nextTs(),
        {.nss = NamespaceString::kRsOplogNamespace, .uuid = oplogId},
        /*bytesDeleted=*/120,
        /*docsDeleted=*/3);
    writeOplogEntry(truncate);

    const Timestamp validAsOf = flush();

    const int64_t writtenBytes = truncate.getEntry().toBSON().objsize() + oplogEntrySize(validAsOf);
    const SizeCountStore::Entry expected{.timestamp = validAsOf,
                                         .size = 1000 + setupSizeCount.size + writtenBytes - 120,
                                         .count = 10 + setupSizeCount.count + 2 - 3,
                                         .hash = boost::none};
    const auto persisted = readSizeCount(oplogId);
    ASSERT_TRUE(persisted.has_value());
    EXPECT_EQ(*persisted, expected);
}

TEST_F(SizeCountCheckpointCoordinatorHashTest, PreimagesTruncateRangeDoesNotCreateCheckpointEntry) {
    const auto setupSizeCount =
        test_helpers::scanForAccurateSizeCount(_opCtx, NamespaceString::kRsOplogNamespace);
    const auto truncate = test_helpers::makeTruncateRangeOplogEntry(
        nextTs(), _preimages, /*bytesDeleted=*/40, /*docsDeleted=*/1);
    writeOplogEntry(truncate);

    const Timestamp validAsOf = flush();

    EXPECT_FALSE(readSizeCount(_preimages.uuid).has_value());
    // Only the physical truncate and watermark records count; nothing is subtracted.
    const int64_t writtenBytes = truncate.getEntry().toBSON().objsize() + oplogEntrySize(validAsOf);
    const auto oplogEntry = readSizeCount(oplogUuid());
    ASSERT_TRUE(oplogEntry.has_value());
    EXPECT_EQ(oplogEntry->size, setupSizeCount.size + writtenBytes);
    EXPECT_EQ(oplogEntry->count, setupSizeCount.count + 2);
    EXPECT_EQ(oplogEntry->timestamp, validAsOf);
}

TEST_F(SizeCountCheckpointCoordinatorHashTest, OplogTruncateRangeWithUserCRUD) {
    const auto setupSizeCount =
        test_helpers::scanForAccurateSizeCount(_opCtx, NamespaceString::kRsOplogNamespace);
    const std::vector<repl::OplogEntry> entries{
        test_helpers::makeOplogEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 100, kHashA),
        test_helpers::makeOplogEntry(nextTs(), _collA, repl::OpTypeEnum::kUpdate, -20, kHashB),
        test_helpers::makeOplogEntry(nextTs(), _collA, repl::OpTypeEnum::kDelete, -30, kHashC),
        test_helpers::makeTruncateRangeOplogEntry(
            nextTs(),
            {.nss = NamespaceString::kRsOplogNamespace, .uuid = oplogUuid()},
            /*bytesDeleted=*/120,
            /*docsDeleted=*/3),
    };
    int64_t writtenBytes = 0;
    for (const auto& entry : entries) {
        writeOplogEntry(entry);
        writtenBytes += entry.getEntry().toBSON().objsize();
    }

    const Timestamp validAsOf = flush();
    writtenBytes += oplogEntrySize(validAsOf);

    const auto userEntry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(userEntry.has_value());
    EXPECT_EQ(
        *userEntry,
        (SizeCountStore::Entry{
            .timestamp = validAsOf, .size = 50, .count = 0, .hash = kHashA ^ kHashB ^ kHashC}));
    const auto oplogEntry = readSizeCount(oplogUuid());
    ASSERT_TRUE(oplogEntry.has_value());
    EXPECT_EQ(oplogEntry->size, setupSizeCount.size + writtenBytes - 120);
    EXPECT_EQ(oplogEntry->count, setupSizeCount.count + 5 - 3);
    EXPECT_EQ(oplogEntry->timestamp, validAsOf);
}

TEST_F(SizeCountCheckpointCoordinatorHashTest, PreimagesTruncateRangeWithUserCRUD) {
    const auto setupSizeCount =
        test_helpers::scanForAccurateSizeCount(_opCtx, NamespaceString::kRsOplogNamespace);
    const std::vector<repl::OplogEntry> entries{
        test_helpers::makeOplogEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 100, kHashA),
        test_helpers::makeOplogEntry(nextTs(), _collA, repl::OpTypeEnum::kUpdate, -20, kHashB),
        test_helpers::makeOplogEntry(nextTs(), _collA, repl::OpTypeEnum::kDelete, -30, kHashC),
        test_helpers::makeTruncateRangeOplogEntry(
            nextTs(), _preimages, /*bytesDeleted=*/120, /*docsDeleted=*/3),
    };
    int64_t writtenBytes = 0;
    for (const auto& entry : entries) {
        writeOplogEntry(entry);
        writtenBytes += entry.getEntry().toBSON().objsize();
    }

    const Timestamp validAsOf = flush();
    writtenBytes += oplogEntrySize(validAsOf);

    const auto userEntry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(userEntry.has_value());
    EXPECT_EQ(
        *userEntry,
        (SizeCountStore::Entry{
            .timestamp = validAsOf, .size = 50, .count = 0, .hash = kHashA ^ kHashB ^ kHashC}));
    EXPECT_FALSE(readSizeCount(_preimages.uuid).has_value());
    const auto oplogEntry = readSizeCount(oplogUuid());
    ASSERT_TRUE(oplogEntry.has_value());
    EXPECT_EQ(oplogEntry->size, setupSizeCount.size + writtenBytes);
    EXPECT_EQ(oplogEntry->count, setupSizeCount.count + 5);
    EXPECT_EQ(oplogEntry->timestamp, validAsOf);
}

TEST_F(SizeCountCheckpointCoordinatorHashTest, OplogTruncateRangeLeavesUserMetadataUnchanged) {
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 100 /*sizeDelta=*/, kHashA);
    const Timestamp userValidAsOf = flush();

    writeOplogEntry(test_helpers::makeTruncateRangeOplogEntry(
        nextTs(),
        {.nss = NamespaceString::kRsOplogNamespace, .uuid = oplogUuid()},
        /*bytesDeleted=*/120,
        /*docsDeleted=*/3));
    const Timestamp validAsOf = flush();

    const auto userEntry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(userEntry.has_value());
    EXPECT_EQ(*userEntry,
              (SizeCountStore::Entry{
                  .timestamp = userValidAsOf, .size = 100, .count = 1, .hash = kHashA}));
    const auto oplogEntry = readSizeCount(oplogUuid());
    ASSERT_TRUE(oplogEntry.has_value());
    EXPECT_EQ(oplogEntry->timestamp, validAsOf);
}

TEST_F(SizeCountCheckpointCoordinatorHashTest, PreimagesTruncateRangeLeavesUserMetadataUnchanged) {
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 100 /*sizeDelta=*/, kHashA);
    const Timestamp userValidAsOf = flush();

    writeOplogEntry(test_helpers::makeTruncateRangeOplogEntry(
        nextTs(), _preimages, /*bytesDeleted=*/120, /*docsDeleted=*/3));
    const Timestamp validAsOf = flush();

    const auto userEntry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(userEntry.has_value());
    EXPECT_EQ(*userEntry,
              (SizeCountStore::Entry{
                  .timestamp = userValidAsOf, .size = 100, .count = 1, .hash = kHashA}));
    EXPECT_FALSE(readSizeCount(_preimages.uuid).has_value());
    const auto oplogEntry = readSizeCount(oplogUuid());
    ASSERT_TRUE(oplogEntry.has_value());
    EXPECT_EQ(oplogEntry->timestamp, validAsOf);
}

TEST_F(SizeCountCheckpointCoordinatorHashTest, PreparedTxnCommitFoldsIntoPersistedHash) {
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, /*sizeDelta=*/10, kHashA);

    const Timestamp baselineValidAsOf = flush();

    const Timestamp prepareTs = nextTs();
    BSONArrayBuilder innerOpsBuilder;
    innerOpsBuilder.append(BSON("op" << "i"
                                     << "ns" << _collA.nss.ns_forTest() << "ui" << _collA.uuid
                                     << "o" << BSON("_id" << 2) << "m"
                                     << BSON("sz" << 50 << "h" << kHashB)));
    innerOpsBuilder.append(BSON("op" << "u"
                                     << "ns" << _collA.nss.ns_forTest() << "ui" << _collA.uuid
                                     << "o" << BSON("_id" << 1 << "a" << 10) << "o2"
                                     << BSON("_id" << 1) << "m"
                                     << BSON("sz" << 20 << "h" << kHashC)));
    const repl::OplogEntry prepareEntry = repl::DurableOplogEntry{repl::DurableOplogEntryParams{
        .opTime = repl::OpTime(prepareTs, 1),
        .opType = repl::OpTypeEnum::kCommand,
        .nss = NamespaceString::kAdminCommandNamespace,
        .oField = BSON("applyOps" << innerOpsBuilder.arr() << "prepare" << true),
        .wallClockTime = Date_t::now(),
        .prevWriteOpTimeInTransaction = repl::OpTime(),
    }};
    writeOplogEntry(prepareEntry);

    // Flushing while the transaction is prepared must leave the persisted collection hash
    // unchanged.
    flush();
    const auto preparedEntry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(preparedEntry.has_value());
    EXPECT_EQ(*preparedEntry,
              (SizeCountStore::Entry{
                  .timestamp = baselineValidAsOf, .size = 10, .count = 1, .hash = kHashA}));

    constexpr CollectionHash kCommitHash = kHashB ^ kHashC;
    MultiOpSizeMetadata commitMetadata;
    commitMetadata.setUuid(_collA.uuid);
    commitMetadata.setSz(70);
    commitMetadata.setCt(1);
    commitMetadata.setH(kCommitHash);
    const repl::OplogEntry commitEntry = repl::DurableOplogEntry{repl::DurableOplogEntryParams{
        .opTime = repl::OpTime(nextTs(), 1),
        .opType = repl::OpTypeEnum::kCommand,
        .nss = NamespaceString::kAdminCommandNamespace,
        .oField = BSON("commitTransaction" << 1),
        .sizeMetadata =
            repl::OplogEntrySizeMetadata{std::vector<MultiOpSizeMetadata>{commitMetadata}},
        .wallClockTime = Date_t::now(),
        .prevWriteOpTimeInTransaction = repl::OpTime(prepareTs, 1),
    }};
    writeOplogEntry(commitEntry);

    const Timestamp expectedValidAsOf = flush();

    const SizeCountStore::Entry expectedEntry{
        .timestamp = expectedValidAsOf, .size = 80, .count = 2, .hash = kHashA ^ kCommitHash};
    const auto entry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(expectedEntry, *entry);
}

TEST_F(SizeCountCheckpointCoordinatorHashTest,
       PreparedTxnCommitWithoutHashInvalidatesPersistedHash) {
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, /*sizeDelta=*/10, kHashA);

    flush();

    const Timestamp prepareTs = nextTs();
    BSONArrayBuilder innerOpsBuilder;
    innerOpsBuilder.append(BSON("op" << "i"
                                     << "ns" << _collA.nss.ns_forTest() << "ui" << _collA.uuid
                                     << "o" << BSON("_id" << 2) << "m"
                                     << BSON("sz" << 50 << "h" << kHashB)));
    const repl::OplogEntry prepareEntry = repl::DurableOplogEntry{repl::DurableOplogEntryParams{
        .opTime = repl::OpTime(prepareTs, 1),
        .opType = repl::OpTypeEnum::kCommand,
        .nss = NamespaceString::kAdminCommandNamespace,
        .oField = BSON("applyOps" << innerOpsBuilder.arr() << "prepare" << true),
        .wallClockTime = Date_t::now(),
        .prevWriteOpTimeInTransaction = repl::OpTime(),
    }};
    writeOplogEntry(prepareEntry);

    MultiOpSizeMetadata commitMetadata;
    commitMetadata.setUuid(_collA.uuid);
    commitMetadata.setSz(50);
    commitMetadata.setCt(1);
    const repl::OplogEntry commitEntry = repl::DurableOplogEntry{repl::DurableOplogEntryParams{
        .opTime = repl::OpTime(nextTs(), 1),
        .opType = repl::OpTypeEnum::kCommand,
        .nss = NamespaceString::kAdminCommandNamespace,
        .oField = BSON("commitTransaction" << 1),
        .sizeMetadata =
            repl::OplogEntrySizeMetadata{std::vector<MultiOpSizeMetadata>{commitMetadata}},
        .wallClockTime = Date_t::now(),
        .prevWriteOpTimeInTransaction = repl::OpTime(prepareTs, 1),
    }};
    writeOplogEntry(commitEntry);

    const Timestamp expectedValidAsOf = flush();

    const SizeCountStore::Entry expectedEntry{
        .timestamp = expectedValidAsOf, .size = 60, .count = 2, .hash = boost::none};
    const auto entry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(expectedEntry, *entry);
}

// An entry carrying an `h` with no `sz` still contributes its document hash, folded in against a
// zero size and count delta.
// TODO SERVER-133719: Change this to a death test if we decide to invariant upon not having a size
// delta with a hash delta.
TEST_F(SizeCountCheckpointCoordinatorHashTest, HashWithNoSizeDeltaStillFoldsIntoPersistedHash) {
    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 10 /*sizeDelta=*/, kHashA);

    SingleOpSizeMetadata hashOnlyMetadata;
    hashOnlyMetadata.setH(kHashB);
    writeOplogEntry(repl::DurableOplogEntry{repl::DurableOplogEntryParams{
        .opTime = repl::OpTime(nextTs(), 1),
        .opType = repl::OpTypeEnum::kInsert,
        .nss = _collA.nss,
        .uuid = _collA.uuid,
        .oField = BSONObj(),
        .sizeMetadata = repl::OplogEntrySizeMetadata{hashOnlyMetadata},
        .wallClockTime = Date_t::now(),
    }});

    const Timestamp expectedValidAsOf = flush();

    const SizeCountStore::Entry expectedEntry{
        .timestamp = expectedValidAsOf, .size = 10, .count = 1, .hash = kHashA ^ kHashB};
    const auto entry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(expectedEntry, *entry);
}

// The hashes buffered across a chained (unprepared) transaction's applyOps entries become visible
// together when the chain's terminal entry commits, and fold into one persisted hash.
TEST_F(SizeCountCheckpointCoordinatorHashTest, ChainedTxnHashPersistedOnCommit) {
    const Timestamp partialTs = nextTs();
    writeOplogEntry(makeChainedApplyOps(partialTs, kHashA, repl::OpTime()));
    writeOplogEntry(
        makeChainedApplyOps(nextTs(), kHashB, repl::OpTime(partialTs, 1), /*isPartialTxn=*/false));

    const Timestamp expectedValidAsOf = flush();

    const SizeCountStore::Entry expectedEntry{
        .timestamp = expectedValidAsOf, .size = 20, .count = 2, .hash = kHashA ^ kHashB};
    const auto entry = readSizeCount(_collA.uuid);
    ASSERT_TRUE(entry.has_value());
    EXPECT_EQ(expectedEntry, *entry);
}

// A chain that never reaches its terminal entry contributes nothing, so no hash is persisted for
// the collection it wrote to.
TEST_F(SizeCountCheckpointCoordinatorHashTest, UnterminatedChainPersistsNoHash) {
    writeOplogEntry(makeChainedApplyOps(nextTs(), kHashA, repl::OpTime()));

    flush();

    EXPECT_FALSE(readSizeCount(_collA.uuid).has_value());
}

TEST_F(SizeCountCheckpointCoordinatorHashTest, FlushRecordsInsertAndUpdateMetrics) {
    OtelMetricsCapturer capturer;
    if (!capturer.canReadMetrics()) {
        GTEST_SKIP() << "Skipping test due to OTel metrics being unavailable in this build";
    }

    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 10 /*sizeDelta=*/, kHashA);
    flush();

    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountInsertCount), 2);
    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountUpdateCount), 0);

    writeCrudEntry(nextTs(), _collA, repl::OpTypeEnum::kInsert, 20 /*sizeDelta=*/, kHashB);
    flush();

    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountInsertCount), 2);
    EXPECT_EQ(capturer.readInt64Counter(MetricNames::kReplicatedFastCountUpdateCount), 2);
}

}  // namespace
}  // namespace mongo::replicated_fast_count
