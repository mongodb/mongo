// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/checked_cast.h"
#include "mongo/base/init.h"  // IWYU pragma: keep
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/db/record_id.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/rss/stub_persistence_provider.h"
#include "mongo/db/storage/sorted_data_interface_test_assert.h"
#include "mongo/db/storage/sorted_data_interface_test_harness.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_cursor.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_global_options_gen.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_index.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_recovery_unit.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_session.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"

#include <boost/move/utility_core.hpp>
#include <boost/optional/optional.hpp>

namespace mongo {
namespace {

class WiredTigerStandardIndexText : public SortedDataInterfaceTest {};

TEST_F(WiredTigerStandardIndexText, CursorInActiveTxnAfterNext) {
    bool unique = false;
    bool partial = false;
    auto sdi = harnessHelper()->newSortedDataInterface(opCtx(), unique, partial);

    // Populate data.
    {
        StorageWriteTransaction txn(recoveryUnit());
        auto ks = makeKeyString(sdi.get(), BSON("" << 1), RecordId(1));
        ASSERT_SDI_INSERT_OK(sdi->insert(opCtx(), recoveryUnit(), ks, true));

        ks = makeKeyString(sdi.get(), BSON("" << 2), RecordId(2));
        ASSERT_SDI_INSERT_OK(sdi->insert(opCtx(), recoveryUnit(), ks, true));

        txn.commit();
    }

    // Cursors should always ensure they are in an active transaction when next() is called.
    {
        auto cursor = sdi->newCursor(opCtx(), recoveryUnit());
        auto res = cursor->seek(
            recoveryUnit(),
            makeKeyStringForSeek(sdi.get(), BSONObj(), true, true).finishAndGetBuffer());
        ASSERT(res);

        ASSERT_TRUE(recoveryUnit().isActive());

        // Committing a transaction will end the current transaction.
        StorageWriteTransaction txn(recoveryUnit());
        ASSERT_TRUE(recoveryUnit().isActive());
        txn.commit();
        ASSERT_FALSE(recoveryUnit().isActive());

        // If a cursor is used after a WUOW commits, it should implicitly start a new transaction.
        ASSERT(cursor->next(recoveryUnit()));
        ASSERT_TRUE(recoveryUnit().isActive());
    }
}

TEST_F(WiredTigerStandardIndexText, CursorInActiveTxnAfterSeek) {
    bool unique = false;
    bool partial = false;
    auto sdi = harnessHelper()->newSortedDataInterface(opCtx(), unique, partial);

    // Populate data.
    {
        StorageWriteTransaction txn(recoveryUnit());
        auto ks = makeKeyString(sdi.get(), BSON("" << 1), RecordId(1));
        ASSERT_SDI_INSERT_OK(sdi->insert(opCtx(), recoveryUnit(), ks, true));

        ks = makeKeyString(sdi.get(), BSON("" << 2), RecordId(2));
        ASSERT_SDI_INSERT_OK(sdi->insert(opCtx(), recoveryUnit(), ks, true));

        txn.commit();
    }

    // Cursors should always ensure they are in an active transaction when seek() is called.
    {
        auto cursor = sdi->newCursor(opCtx(), recoveryUnit());

        bool forward = true;
        bool inclusive = true;
        auto seekKs = makeKeyStringForSeek(sdi.get(), BSON("" << 1), forward, inclusive);
        ASSERT(cursor->seek(recoveryUnit(), seekKs.finishAndGetBuffer()));
        ASSERT_TRUE(recoveryUnit().isActive());

        // Committing a transaction will end the current transaction.
        StorageWriteTransaction txn(recoveryUnit());
        ASSERT_TRUE(recoveryUnit().isActive());
        txn.commit();
        ASSERT_FALSE(recoveryUnit().isActive());

        // If a cursor is used after a WUOW commits, it should implicitly start a new
        // transaction.
        ASSERT(cursor->seek(recoveryUnit(), seekKs.finishAndGetBuffer()));
        ASSERT_TRUE(recoveryUnit().isActive());
    }
}

class WiredTigerIndexBatchSnapshotTest : public SortedDataInterfaceTest {
protected:
    void setUp() override {
        SortedDataInterfaceTest::setUp();
        sdi = harnessHelper()->newSortedDataInterface(opCtx(), /*unique=*/false, /*partial=*/false);
        StorageWriteTransaction txn(recoveryUnit());
        for (int i = 10; i <= 100; i += 10) {
            ASSERT_SDI_INSERT_OK(sdi->insert(opCtx(), recoveryUnit(), keyFor(i), true));
        }
        txn.commit();
    }

    void tearDown() override {
        sdi.reset();
        SortedDataInterfaceTest::tearDown();
    }

    key_string::Value keyFor(int i) {
        return makeKeyString(sdi.get(), BSON("" << i), RecordId(i));
    }

    std::unique_ptr<SortedDataInterface::Cursor> positionCursorInBatch() {
        auto cursor = sdi->newCursor(opCtx(), recoveryUnit());
        ASSERT(cursor->seek(
            recoveryUnit(),
            makeKeyStringForSeek(sdi.get(), BSONObj(), true, true).finishAndGetBuffer()));
        auto view = cursor->nextKeyValueView(recoveryUnit(), 64);
        ASSERT_FALSE(view.isEmpty());
        ASSERT_EQ(view.getValueCopy().compare(keyFor(20)), 0);
        return cursor;
    }

    void insertFromOtherClient(int i) {
        auto client = harnessHelper()->serviceContext()->getService()->makeClient("writer");
        auto writerOpCtx = harnessHelper()->newOperationContext(client.get());
        auto& writerRu = *shard_role_details::getRecoveryUnit(writerOpCtx.get());
        StorageWriteTransaction txn(writerRu);
        ASSERT_SDI_INSERT_OK(sdi->insert(writerOpCtx.get(), writerRu, keyFor(i), true));
        txn.commit();
    }

    std::unique_ptr<SortedDataInterface> sdi;
};

TEST_F(WiredTigerIndexBatchSnapshotTest, BatchedCursorDiscardsBufferOnUnbatchedNext) {
    auto cursor = positionCursorInBatch();

    // next() discards the remaining buffered rows and repositions on the last returned key.
    auto entry = cursor->next(recoveryUnit());
    ASSERT(entry);
    ASSERT_EQ(entry->loc, RecordId(30));

    for (int i = 40; i <= 100; i += 10) {
        auto view = cursor->nextKeyValueView(recoveryUnit(), 64);
        ASSERT_FALSE(view.isEmpty());
        ASSERT_EQ(view.getValueCopy().compare(keyFor(i)), 0);
    }
    ASSERT(cursor->nextKeyValueView(recoveryUnit(), 64).isEmpty());
}

using SnapshowEndFn = void (*)(RecoveryUnit&);
class WiredTigerIndexBatchSnapshotEndTest : public WiredTigerIndexBatchSnapshotTest,
                                            public testing::WithParamInterface<SnapshowEndFn> {
public:
    static void abandonAbort(RecoveryUnit& ru) {
        ru.setAbandonSnapshotMode(RecoveryUnit::AbandonSnapshotMode::kAbort);
        ru.abandonSnapshot();
    }

    static void abandonCommit(RecoveryUnit& ru) {
        ru.setAbandonSnapshotMode(RecoveryUnit::AbandonSnapshotMode::kCommit);
        ru.abandonSnapshot();
        ru.setAbandonSnapshotMode(RecoveryUnit::AbandonSnapshotMode::kAbort);
    }

    static void commitWrite(RecoveryUnit& ru) {
        StorageWriteTransaction txn(ru);
        txn.commit();
    }

    void endSnapshot() {
        GetParam()(recoveryUnit());
    }
};

INSTANTIATE_TEST_SUITE_P(SnapshotEnds,
                         WiredTigerIndexBatchSnapshotEndTest,
                         testing::Values(WiredTigerIndexBatchSnapshotEndTest::abandonAbort,
                                         WiredTigerIndexBatchSnapshotEndTest::abandonCommit,
                                         WiredTigerIndexBatchSnapshotEndTest::commitWrite));

TEST_P(WiredTigerIndexBatchSnapshotEndTest, BatchedCursorUsedAcrossSnapshotsWithoutSaveTasserts) {
    auto cursor = positionCursorInBatch();
    endSnapshot();

    ASSERT_TASSERT_CODE(cursor->nextKeyValueView(recoveryUnit(), 64), 14100600);
    ASSERT_TASSERT_CODE(cursor->nextKeyValueView(recoveryUnit(), 1), 14100600);
    ASSERT_TASSERT_CODE(cursor->nextKeyValueView(recoveryUnit(), 0), 14100600);
    ASSERT_TASSERT_CODE(cursor->next(recoveryUnit()), 14100600);
    ASSERT_TASSERT_CODE(cursor->nextKeyString(recoveryUnit()), 14100600);
}

TEST_P(WiredTigerIndexBatchSnapshotEndTest, BatchedCursorSetEndPositionWithoutSaveTasserts) {
    auto cursor = positionCursorInBatch();

    ASSERT_TASSERT_CODE(cursor->setEndPosition(BSON("" << 50), true), 14100600);
    ASSERT_TASSERT_CODE(cursor->setEndPosition(keyFor(50)), 14100600);
}

TEST_P(WiredTigerIndexBatchSnapshotEndTest, BatchedCursorSavedBeforeSnapshotEndsRestores) {
    auto cursor = positionCursorInBatch();
    insertFromOtherClient(25);

    cursor->save();
    endSnapshot();
    cursor->restore(recoveryUnit());

    std::vector<int> expected{25};
    for (int i = 30; i <= 100; i += 10) {
        expected.push_back(i);
    }
    for (int i : expected) {
        auto view = cursor->nextKeyValueView(recoveryUnit(), 64);
        ASSERT_FALSE(view.isEmpty());
        ASSERT_EQ(view.getValueCopy().compare(keyFor(i)), 0);
    }
    ASSERT(cursor->nextKeyValueView(recoveryUnit(), 64).isEmpty());
}

class WiredTigerUniqueIndexTest : public SortedDataInterfaceTest {};

TEST_F(WiredTigerUniqueIndexTest, OldFormatKeys) {
    FailPointEnableBlock createOldFormatIndex("WTIndexCreateUniqueIndexesInOldFormat");

    const bool unique = true;
    const bool partial = false;
    auto sdi = harnessHelper()->newSortedDataInterface(opCtx(), unique, partial);

    const bool dupsAllowed = false;

    // Populate index with all old format keys.
    {
        FailPointEnableBlock insertOldFormatKeys("WTIndexInsertUniqueKeysInOldFormat");
        StorageWriteTransaction txn(recoveryUnit());
        auto ks = makeKeyString(sdi.get(), BSON("" << 1), RecordId(1));
        ASSERT_SDI_INSERT_OK(sdi->insert(opCtx(), recoveryUnit(), ks, dupsAllowed));

        ks = makeKeyString(sdi.get(), BSON("" << 2), RecordId(2));
        ASSERT_SDI_INSERT_OK(sdi->insert(opCtx(), recoveryUnit(), ks, dupsAllowed));

        ks = makeKeyString(sdi.get(), BSON("" << 3), RecordId(3));
        ASSERT_SDI_INSERT_OK(sdi->insert(opCtx(), recoveryUnit(), ks, dupsAllowed));

        txn.commit();
    }

    // Ensure cursors return the correct data
    {
        auto cursor = sdi->newCursor(opCtx(), recoveryUnit());

        bool forward = true;
        bool inclusive = true;
        auto seekKs = makeKeyStringForSeek(sdi.get(), BSON("" << 1), forward, inclusive);
        auto record = cursor->seek(recoveryUnit(), seekKs.finishAndGetBuffer());
        ASSERT(record);
        ASSERT_EQ(RecordId(1), record->loc);

        record = cursor->next(recoveryUnit());
        ASSERT(record);
        ASSERT_EQ(RecordId(2), record->loc);

        record = cursor->next(recoveryUnit());
        ASSERT(record);
        ASSERT_EQ(RecordId(3), record->loc);
    }

    // Ensure we can't insert duplicate keys in the new format
    {
        StorageWriteTransaction txn(recoveryUnit());
        auto ks = makeKeyString(sdi.get(), BSON("" << 1), RecordId(1));
        ASSERT_SDI_INSERT_DUPLICATE_KEY(
            sdi->insert(opCtx(), recoveryUnit(), ks, dupsAllowed), BSON("" << 1), boost::none);

        ks = makeKeyString(sdi.get(), BSON("" << 2), RecordId(2));
        ASSERT_SDI_INSERT_DUPLICATE_KEY(
            sdi->insert(opCtx(), recoveryUnit(), ks, dupsAllowed), BSON("" << 2), boost::none);

        ks = makeKeyString(sdi.get(), BSON("" << 3), RecordId(3));
        ASSERT_SDI_INSERT_DUPLICATE_KEY(
            sdi->insert(opCtx(), recoveryUnit(), ks, dupsAllowed), BSON("" << 3), boost::none);
    }

    // Ensure that it is not possible to remove a key with a mismatched RecordId.
    {
        StorageWriteTransaction txn(recoveryUnit());
        // The key "1" exists, but with RecordId 1, so this should not remove anything.
        auto ks = makeKeyString(sdi.get(), BSON("" << 1), RecordId(2));
        sdi->unindex(opCtx(), recoveryUnit(), ks, dupsAllowed);
        txn.commit();

        auto cur = sdi->newCursor(opCtx(), recoveryUnit());
        auto seekKs = makeKeyStringForSeek(sdi.get(), BSON("" << 1), true, true);
        auto result = cur->seek(recoveryUnit(), seekKs.finishAndGetBuffer());
        ASSERT(result);
        ASSERT_EQ(result->loc, RecordId(1));
    }

    // Ensure we can remove an old format key and replace it with a new one.
    {
        StorageWriteTransaction txn(recoveryUnit());
        auto ks = makeKeyString(sdi.get(), BSON("" << 1), RecordId(1));
        sdi->unindex(opCtx(), recoveryUnit(), ks, dupsAllowed);

        ASSERT_SDI_INSERT_OK(sdi->insert(opCtx(), recoveryUnit(), ks, dupsAllowed));
        ASSERT_SDI_INSERT_KEY_EXISTS(sdi->insert(opCtx(), recoveryUnit(), ks, dupsAllowed));
        txn.commit();
    }
}

// Tests for blind writes on the _id index. Cover the (persistence provider gate x blind write
// ratio) matrix that gates whether WT index insert opens its cursor with overwrite=true. Only
// standbys (persistence provider returns true) at ratio>0 take the blind write path.

// Provider whose return for shouldUseBlindWriteWhenSafe can be flipped per test, simulating
// primary (false) vs standby (true).
class ConfigurableBlindWriteProvider : public rss::StubPersistenceProvider {
public:
    bool shouldUseBlindWriteWhenSafe(OperationContext*) const override {
        return _allowBlindWrite;
    }

    void setAllowBlindWrite(bool v) {
        _allowBlindWrite = v;
    }

private:
    bool _allowBlindWrite = false;
};

// Pins the (provider x ratio) matrix that gates blind writes on the _id index. Without these,
// no test exercises the allowOverwrite=true path: TestingProctor clamps the ratio to 0.0 in
// resmoke suites, so the only signal a regression here would produce is a perf regression on
// DSC standbys.
//
// Sets gWiredTigerBlindWriteRatio=1.0 for the duration of each test so the blind-write decision
// reduces to whether the persistence provider allows it. Tests flip the provider via provider()
// to simulate primary vs standby. Restoring the ratio in tearDown avoids spillover across unit
// tests.
class WiredTigerIdIndexBlindWriteTest : public SortedDataInterfaceTest {
public:
    void setUp() override {
        SortedDataInterfaceTest::setUp();
        _previousRatio = gWiredTigerBlindWriteRatio.swap(1.0);
        auto provider = std::make_unique<ConfigurableBlindWriteProvider>();
        _provider = provider.get();
        rss::ReplicatedStorageService::get(harnessHelper()->serviceContext())
            .setPersistenceProvider(std::move(provider));
    }

    void tearDown() override {
        gWiredTigerBlindWriteRatio.store(_previousRatio);
        SortedDataInterfaceTest::tearDown();
    }

    ConfigurableBlindWriteProvider* provider() {
        return _provider;
    }

private:
    ConfigurableBlindWriteProvider* _provider = nullptr;
    double _previousRatio = 0.0;
};

// Primary: provider disallows blind writes, so chooseBlindWriteOverwrite short-circuits to false
// regardless of the ratio. _id duplicates surface as DuplicateKey via WT_DUPLICATE_KEY.
TEST_F(WiredTigerIdIndexBlindWriteTest, PrimaryAlwaysReturnsDuplicateKey) {
    provider()->setAllowBlindWrite(false);

    auto sdi = harnessHelper()->newIdIndexSortedDataInterface(opCtx());

    StorageWriteTransaction txn(recoveryUnit());
    auto ks1 = makeKeyString(sdi.get(), BSON("" << 1), RecordId(1));
    ASSERT_SDI_INSERT_OK(sdi->insert(opCtx(), recoveryUnit(), ks1, /*dupsAllowed=*/false));

    auto ks2 = makeKeyString(sdi.get(), BSON("" << 1), RecordId(2));
    {
        auto result = sdi->insert(opCtx(), recoveryUnit(), ks2, /*dupsAllowed=*/false);
        auto duplicate = std::get_if<SortedDataInterface::DuplicateKey>(&result);
        ASSERT(duplicate);
        ASSERT_BSONOBJ_EQ(duplicate->key, BSON("" << 1));
        ASSERT(duplicate->id.has_value());
        ASSERT_EQ(duplicate->id->getLong(), RecordId(1).getLong());
    }
    txn.commit();
}

// Standby: provider allows blind writes, so the cursor opens with overwrite=true and a duplicate
// _id silently overwrites instead of surfacing WT_DUPLICATE_KEY. The primary already enforced
// uniqueness so the standby's local check is unnecessary.
TEST_F(WiredTigerIdIndexBlindWriteTest, StandbyOverwrites) {
    provider()->setAllowBlindWrite(true);

    auto sdi = harnessHelper()->newIdIndexSortedDataInterface(opCtx());

    StorageWriteTransaction txn(recoveryUnit());
    auto ks1 = makeKeyString(sdi.get(), BSON("" << 1), RecordId(1));
    ASSERT_SDI_INSERT_OK(sdi->insert(opCtx(), recoveryUnit(), ks1, /*dupsAllowed=*/false));

    auto ks2 = makeKeyString(sdi.get(), BSON("" << 1), RecordId(2));
    ASSERT_SDI_INSERT_OK(sdi->insert(opCtx(), recoveryUnit(), ks2, /*dupsAllowed=*/false));
    txn.commit();
}

class WiredTigerIndexPrefetchTest : public SortedDataInterfaceTest {
protected:
    void setUp() override {
        SortedDataInterfaceTest::setUp();
        _sdi =
            harnessHelper()->newSortedDataInterface(opCtx(), /*unique=*/false, /*partial=*/false);
        for (int i = 1; i <= 3; ++i) {
            StorageWriteTransaction txn(recoveryUnit());
            auto ks = makeKeyString(_sdi.get(), BSON("" << i), RecordId(i));
            ASSERT_SDI_INSERT_OK(_sdi->insert(opCtx(), recoveryUnit(), ks, true));
            txn.commit();
        }
        session()->closeAllCursors(wtIndex()->uri());
    }

    void tearDown() override {
        _sdi.reset();
        SortedDataInterfaceTest::tearDown();
    }

    WiredTigerIndex* wtIndex() {
        return checked_cast<WiredTigerIndex*>(_sdi.get());
    }

    WiredTigerRecoveryUnit& wtRu() {
        return WiredTigerRecoveryUnit::get(recoveryUnit());
    }

    WiredTigerSession* session() {
        return wtRu().getSession();
    }

    WiredTigerCursor::Params normalParams() {
        return getWiredTigerCursorParams(wtRu(), wtIndex()->tableId(), /*allowOverwrite=*/true);
    }

    WiredTigerCursor::Params prefetchParams() {
        auto params = normalParams();
        params.prefetch = true;
        return params;
    }

    std::unique_ptr<SortedDataInterface> _sdi;
};

TEST_F(WiredTigerIndexPrefetchTest, SetPrefetchingEnabledReopensCursorOnlyWhenValueChanges) {
    auto cursor = _sdi->newCursor(opCtx(), recoveryUnit());
    const int cachedAtStart = session()->cachedCursors();

    cursor->setPrefetchingEnabled(false);
    ASSERT_EQ(session()->cachedCursors(), cachedAtStart);

    cursor->setPrefetchingEnabled(true);
    ASSERT_EQ(session()->cachedCursors(), cachedAtStart + 1);

    cursor->setPrefetchingEnabled(true);
    ASSERT_EQ(session()->cachedCursors(), cachedAtStart + 1);
}

TEST_F(WiredTigerIndexPrefetchTest, PrefetchSettingSurvivesDetachAndRestore) {
    auto cursor = _sdi->newCursor(opCtx(), recoveryUnit());
    ASSERT(cursor->next(recoveryUnit()));
    cursor->setPrefetchingEnabled(true);

    // Hold the normal cursor released by the setter so a restore that wrongly reopens with the
    // normal config cannot be satisfied from the cache.
    boost::optional<WiredTigerCursor> heldNormalCursor;
    heldNormalCursor.emplace(normalParams(), wtIndex()->uri(), *session());

    cursor->save();
    cursor->detachFromOperationContext();
    const int cachedAfterDetach = session()->cachedCursors();
    {
        WiredTigerCursor probe(prefetchParams(), wtIndex()->uri(), *session());
        ASSERT_EQ(session()->cachedCursors(), cachedAfterDetach - 1);
    }
    ASSERT_EQ(session()->cachedCursors(), cachedAfterDetach);

    cursor->reattachToOperationContext(opCtx());
    cursor->restore(recoveryUnit());
    ASSERT_EQ(session()->cachedCursors(), cachedAfterDetach - 1) << "restore() missed the cache";

    cursor->save();
    cursor->detachFromOperationContext();
    ASSERT_EQ(session()->cachedCursors(), cachedAfterDetach)
        << "restore() reopened the cursor without the prefetch config";
}

}  // namespace
}  // namespace mongo
