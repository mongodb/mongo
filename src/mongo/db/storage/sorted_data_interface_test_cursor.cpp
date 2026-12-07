// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/db/record_id.h"
#include "mongo/db/service_context.h"
#include "mongo/db/storage/index_entry_comparison.h"
#include "mongo/db/storage/key_string/key_string.h"
#include "mongo/db/storage/sorted_data_interface.h"
#include "mongo/db/storage/sorted_data_interface_test_assert.h"
#include "mongo/db/storage/sorted_data_interface_test_harness.h"
#include "mongo/unittest/unittest.h"

#include <memory>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <boost/move/utility_core.hpp>
#include <boost/optional/optional.hpp>
#include <gtest/gtest.h>

namespace mongo {
namespace {

enum class IndexKind { kStandard, kUnique, kId };

struct SortedDataInterfaceTestParams {
    IndexKind kind{IndexKind::kStandard};
    size_t maxBatch{0};

    using Tuple = std::tuple<IndexKind, size_t>;

    SortedDataInterfaceTestParams(const Tuple& params)
        : kind{std::get<0>(params)}, maxBatch{std::get<1>(params)} {}
};

class SortedDataInterfaceTestWithBatching
    : public SortedDataInterfaceTest,
      public testing::WithParamInterface<SortedDataInterfaceTestParams> {
protected:
    IndexKind kind() {
        return GetParam().kind;
    }

    size_t maxBatch() {
        return GetParam().maxBatch;
    }

    std::unique_ptr<SortedDataInterface> newIndex() {
        return kind() == IndexKind::kId
            ? harnessHelper()->newIdIndexSortedDataInterface(opCtx())
            : harnessHelper()->newSortedDataInterface(
                  opCtx(), /*unique=*/kind() == IndexKind::kUnique, /*partial=*/false);
    }

    void insertKeys(SortedDataInterface& sorted, int n) {
        for (int i = 0; i < n; ++i) {
            StorageWriteTransaction txn(recoveryUnit());
            ASSERT_SDI_INSERT_OK(
                sorted.insert(opCtx(),
                              recoveryUnit(),
                              makeKeyString(&sorted, BSON("" << i), RecordId(i + 1)),
                              kind() == IndexKind::kStandard));
            txn.commit();
        }
    }

    void removeKey(SortedDataInterface& sorted, int i) {
        sorted.unindex(opCtx(),
                       recoveryUnit(),
                       makeKeyString(&sorted, BSON("" << i), RecordId(i + 1)),
                       kind() == IndexKind::kStandard);
    }

    static void assertAt(const SortedDataKeyValueView& view, int i) {
        ASSERT_FALSE(view.isEmpty());
        EXPECT_EQ(*view.getRecordId(), RecordId(i + 1));
    }
};

// Verify that a forward cursor is positioned at EOF when the index is empty.
TEST_F(SortedDataInterfaceTest, CursorIsEOFWhenEmpty) {
    const auto sorted(
        harnessHelper()->newSortedDataInterface(opCtx(), /*unique=*/false, /*partial=*/false));

    ASSERT(sorted->isEmpty(opCtx(), recoveryUnit()));

    const auto cursor(sorted->newCursor(opCtx(), recoveryUnit()));
    ASSERT(!cursor->seek(
        recoveryUnit(),
        makeKeyStringForSeek(sorted.get(), BSONObj(), true, true).finishAndGetBuffer()));
    // Cursor at EOF should remain at EOF when advanced
    ASSERT(!cursor->next(recoveryUnit()));
}

// Verify that a reverse cursor is positioned at EOF when the index is empty.
TEST_F(SortedDataInterfaceTest, CursorIsEOFWhenEmptyReversed) {
    const auto sorted(
        harnessHelper()->newSortedDataInterface(opCtx(), /*unique=*/false, /*partial=*/false));
    ASSERT(sorted->isEmpty(opCtx(), recoveryUnit()));

    const auto cursor(sorted->newCursor(opCtx(), recoveryUnit(), false));

    ASSERT(!cursor->seek(
        recoveryUnit(),
        makeKeyStringForSeek(sorted.get(), kMaxBSONKey, false, true).finishAndGetBuffer()));

    // Cursor at EOF should remain at EOF when advanced
    ASSERT(!cursor->next(recoveryUnit()));
}

// Call advance() on a forward cursor until it is exhausted.
// When a cursor positioned at EOF is advanced, it stays at EOF.
TEST_F(SortedDataInterfaceTest, ExhaustCursor) {
    const auto sorted(
        harnessHelper()->newSortedDataInterface(opCtx(), /*unique=*/false, /*partial=*/false));
    ASSERT(sorted->isEmpty(opCtx(), recoveryUnit()));

    int nToInsert = 10;
    for (int i = 0; i < nToInsert; i++) {
        StorageWriteTransaction txn(recoveryUnit());
        BSONObj key = BSON("" << i);
        RecordId loc(42, i * 2);
        ASSERT_SDI_INSERT_OK(
            sorted->insert(opCtx(), recoveryUnit(), makeKeyString(sorted.get(), key, loc), true));
        txn.commit();
    }

    ASSERT_EQUALS(nToInsert, sorted->numEntries(opCtx(), recoveryUnit()));

    const auto cursor(sorted->newCursor(opCtx(), recoveryUnit()));
    for (int i = 0; i < nToInsert; i++) {
        auto entry = cursor->next(recoveryUnit());
        ASSERT_EQ(entry, IndexKeyEntry(BSON("" << i), RecordId(42, i * 2)));
    }
    ASSERT(!cursor->next(recoveryUnit()));

    // Cursor at EOF should remain at EOF when advanced
    ASSERT(!cursor->next(recoveryUnit()));
}

TEST_P(SortedDataInterfaceTestWithBatching, ExhaustKeyStringCursor) {
    const auto sorted(
        harnessHelper()->newSortedDataInterface(opCtx(), /*unique=*/false, /*partial=*/false));

    ASSERT(sorted->isEmpty(opCtx(), recoveryUnit()));

    std::vector<key_string::Value> keyStrings;
    int nToInsert = 10;
    for (int i = 0; i < nToInsert; i++) {
        StorageWriteTransaction txn(recoveryUnit());
        BSONObj key = BSON("" << i);
        RecordId loc(42, i * 2);
        key_string::Value ks = makeKeyString(sorted.get(), key, loc);
        keyStrings.push_back(ks);
        ASSERT_SDI_INSERT_OK(sorted->insert(opCtx(), recoveryUnit(), ks, true));
        txn.commit();
    }

    ASSERT_EQUALS(nToInsert, sorted->numEntries(opCtx(), recoveryUnit()));

    {
        const auto cursor(sorted->newCursor(opCtx(), recoveryUnit()));
        for (int i = 0; i < nToInsert; i++) {
            auto entry = cursor->nextKeyString(recoveryUnit());
            ASSERT(entry);
            ASSERT_EQ(entry->keyString, keyStrings.at(i));
        }
        ASSERT(!cursor->nextKeyString(recoveryUnit()));

        // Cursor at EOF should remain at EOF when advanced
        ASSERT(!cursor->nextKeyString(recoveryUnit()));
    }

    {
        const auto cursor(sorted->newCursor(opCtx(), recoveryUnit()));
        for (int i = 0; i < nToInsert; i++) {
            auto entry = cursor->nextKeyValueView(recoveryUnit(), maxBatch());
            ASSERT(!entry.isEmpty());
            ASSERT_EQ(entry.getValueCopy(), keyStrings.at(i));
        }
        ASSERT(cursor->nextKeyValueView(recoveryUnit(), maxBatch()).isEmpty());

        // Cursor at EOF should remain at EOF when advanced
        ASSERT(cursor->nextKeyValueView(recoveryUnit(), maxBatch()).isEmpty());
    }
}

// Call advance() on a reverse cursor until it is exhausted.
// When a cursor positioned at EOF is advanced, it stays at EOF.
TEST_F(SortedDataInterfaceTest, ExhaustCursorReversed) {
    const auto sorted(
        harnessHelper()->newSortedDataInterface(opCtx(), /*unique=*/false, /*partial=*/false));

    ASSERT(sorted->isEmpty(opCtx(), recoveryUnit()));

    int nToInsert = 10;
    for (int i = 0; i < nToInsert; i++) {
        StorageWriteTransaction txn(recoveryUnit());
        BSONObj key = BSON("" << i);
        RecordId loc(42, i * 2);
        ASSERT_SDI_INSERT_OK(
            sorted->insert(opCtx(), recoveryUnit(), makeKeyString(sorted.get(), key, loc), true));
        txn.commit();
    }

    ASSERT_EQUALS(nToInsert, sorted->numEntries(opCtx(), recoveryUnit()));

    {
        const auto cursor(sorted->newCursor(opCtx(), recoveryUnit(), false));
        for (int i = nToInsert - 1; i >= 0; i--) {
            auto entry = cursor->next(recoveryUnit());
            ASSERT_EQ(entry, IndexKeyEntry(BSON("" << i), RecordId(42, i * 2)));
        }
        ASSERT(!cursor->next(recoveryUnit()));

        // Cursor at EOF should remain at EOF when advanced
        ASSERT(!cursor->next(recoveryUnit()));
    }
}

TEST_P(SortedDataInterfaceTestWithBatching, ExhaustKeyStringCursorReversed) {
    const auto sorted(
        harnessHelper()->newSortedDataInterface(opCtx(), /*unique=*/false, /*partial=*/false));

    ASSERT(sorted->isEmpty(opCtx(), recoveryUnit()));

    std::vector<key_string::Value> keyStrings;
    int nToInsert = 10;
    for (int i = 0; i < nToInsert; i++) {
        StorageWriteTransaction txn(recoveryUnit());
        BSONObj key = BSON("" << i);
        RecordId loc(42, i * 2);
        key_string::Value ks = makeKeyString(sorted.get(), key, loc);
        keyStrings.push_back(ks);
        ASSERT_SDI_INSERT_OK(sorted->insert(opCtx(), recoveryUnit(), ks, true));
        txn.commit();
    }

    ASSERT_EQUALS(nToInsert, sorted->numEntries(opCtx(), recoveryUnit()));

    {
        const auto cursor(sorted->newCursor(opCtx(), recoveryUnit(), false));
        for (int i = nToInsert - 1; i >= 0; i--) {
            auto entry = cursor->nextKeyString(recoveryUnit());
            ASSERT(entry);
            ASSERT_EQ(entry->keyString, keyStrings.at(i));
        }
        ASSERT(!cursor->nextKeyString(recoveryUnit()));

        // Cursor at EOF should remain at EOF when advanced
        ASSERT(!cursor->nextKeyString(recoveryUnit()));
    }

    {
        const auto cursor(sorted->newCursor(opCtx(), recoveryUnit(), false));
        for (int i = nToInsert - 1; i >= 0; i--) {
            auto entry = cursor->nextKeyValueView(recoveryUnit(), maxBatch());
            ASSERT(!entry.isEmpty());
            ASSERT_EQ(entry.getValueCopy(), keyStrings.at(i));
        }
        ASSERT(cursor->nextKeyValueView(recoveryUnit(), maxBatch()).isEmpty());

        // Cursor at EOF should remain at EOF when advanced
        ASSERT(cursor->nextKeyValueView(recoveryUnit(), maxBatch()).isEmpty());
    }
}


// Seek into the middle of the index, then read the rest of the keys with nextKeyValueView(),
// saving and restoring between reads. The sequence must be the same regardless of maxBatch.
TEST_P(SortedDataInterfaceTestWithBatching, SaveRestoreAfterSeekWhileIterating) {
    const auto sorted(
        harnessHelper()->newSortedDataInterface(opCtx(), /*unique=*/false, /*partial=*/false));

    const int nToInsert = 20;
    for (int i = 0; i < nToInsert; ++i) {
        StorageWriteTransaction txn(recoveryUnit());
        ASSERT_SDI_INSERT_OK(
            sorted->insert(opCtx(),
                           recoveryUnit(),
                           makeKeyString(sorted.get(), BSON("" << i), RecordId(42, i * 2)),
                           true));
        txn.commit();
    }

    const int start = 5;
    const auto cursor(sorted->newCursor(opCtx(), recoveryUnit()));
    auto seekKey = makeKeyStringForSeek(sorted.get(), BSON("" << start), true, true);
    auto view = cursor->seekForKeyValueView(recoveryUnit(), seekKey.finishAndGetBuffer());
    ASSERT_FALSE(view.isEmpty());
    ASSERT_EQ(*view.getRecordId(), RecordId(42, start * 2));

    cursor->save();
    cursor->restore(recoveryUnit());

    for (int i = start + 1; i < nToInsert; ++i) {
        view = cursor->nextKeyValueView(recoveryUnit(), maxBatch());
        ASSERT_FALSE(view.isEmpty());
        ASSERT_EQ(*view.getRecordId(), RecordId(42, i * 2));

        if (i % 3 == 0) {
            cursor->save();
            cursor->restore(recoveryUnit());
        }
    }
    ASSERT_TRUE(cursor->nextKeyValueView(recoveryUnit(), maxBatch()).isEmpty());

    cursor->save();
    cursor->restore(recoveryUnit());
    ASSERT_TRUE(cursor->nextKeyValueView(recoveryUnit(), maxBatch()).isEmpty());
}

// Save and detach mid-scan, then reattach to a new operation context and restore, the same
// sequence a plan executor uses between getMores. The scan must continue from the last returned
// key regardless of maxBatch.
TEST_P(SortedDataInterfaceTestWithBatching, DetachAndReattachWhileIterating) {
    const auto sorted(
        harnessHelper()->newSortedDataInterface(opCtx(), /*unique=*/false, /*partial=*/false));

    const int nToInsert = 20;
    for (int i = 0; i < nToInsert; i++) {
        StorageWriteTransaction txn(recoveryUnit());
        ASSERT_SDI_INSERT_OK(
            sorted->insert(opCtx(),
                           recoveryUnit(),
                           makeKeyString(sorted.get(), BSON("" << i), RecordId(42, i * 2)),
                           true));
        txn.commit();
    }

    const int start = 5;
    const auto cursor(sorted->newCursor(opCtx(), recoveryUnit()));
    auto seekKey = makeKeyStringForSeek(sorted.get(), BSON("" << start), true, true);
    auto view = cursor->seekForKeyValueView(recoveryUnit(), seekKey.finishAndGetBuffer());
    ASSERT_FALSE(view.isEmpty());
    ASSERT_EQ(*view.getRecordId(), RecordId(42, start * 2));

    for (int i = start + 1; i < 9; i++) {
        view = cursor->nextKeyValueView(recoveryUnit(), maxBatch());
        ASSERT_FALSE(view.isEmpty());
        ASSERT_EQ(*view.getRecordId(), RecordId(42, i * 2));
    }

    cursor->save();
    cursor->detachFromOperationContext();

    auto client = harnessHelper()->serviceContext()->getService()->makeClient("reattach");
    auto newOpCtx = harnessHelper()->newOperationContext(client.get());
    auto& newRu = *shard_role_details::getRecoveryUnit(newOpCtx.get());
    cursor->reattachToOperationContext(newOpCtx.get());
    cursor->restore(newRu);

    for (int i = 9; i < nToInsert; i++) {
        view = cursor->nextKeyValueView(newRu, maxBatch());
        ASSERT_FALSE(view.isEmpty());
        ASSERT_EQ(*view.getRecordId(), RecordId(42, i * 2));
    }
    ASSERT_TRUE(cursor->nextKeyValueView(newRu, maxBatch()).isEmpty());

    cursor->save();
    cursor->detachFromOperationContext();
}

// Saving and restoring between every batched next() must not skip or repeat keys.
TEST_P(SortedDataInterfaceTestWithBatching, SaveRestoreEachNext) {
    const auto sorted = newIndex();
    const int nToInsert = 10;
    insertKeys(*sorted, nToInsert);

    const auto cursor = sorted->newCursor(opCtx(), recoveryUnit());
    for (int i = 0; i < nToInsert; i++) {
        cursor->save();
        cursor->restore(recoveryUnit());
        assertAt(cursor->nextKeyValueView(recoveryUnit(), maxBatch()), i);
    }
    cursor->save();
    cursor->restore(recoveryUnit());
    ASSERT_TRUE(cursor->nextKeyValueView(recoveryUnit(), maxBatch()).isEmpty());
}

// If the last returned key is deleted while the cursor is saved, restore() lands on the following
// key, which the next batched next() must return rather than skip.
TEST_P(SortedDataInterfaceTestWithBatching, RestoreAfterLastReturnedKeyDeleted) {
    const auto sorted = newIndex();
    const int nToInsert = 10;
    insertKeys(*sorted, nToInsert);

    const auto cursor = sorted->newCursor(opCtx(), recoveryUnit());
    for (int i = 0; i < 3; ++i) {
        assertAt(cursor->nextKeyValueView(recoveryUnit(), maxBatch()), i);
    }

    cursor->save();
    {
        StorageWriteTransaction txn(recoveryUnit());
        removeKey(*sorted, 2);
        txn.commit();
    }
    cursor->restore(recoveryUnit());

    for (int i = 3; i < nToInsert; i++) {
        assertAt(cursor->nextKeyValueView(recoveryUnit(), maxBatch()), i);
    }
    ASSERT_TRUE(cursor->nextKeyValueView(recoveryUnit(), maxBatch()).isEmpty());
}

// Changing maxBatch between calls, including to 0, must not disturb the order of returned keys.
TEST_P(SortedDataInterfaceTestWithBatching, ChangingMaxBatch) {
    const auto sorted = newIndex();
    const int nToInsert = 12;
    insertKeys(*sorted, nToInsert);

    const auto cursor = sorted->newCursor(opCtx(), recoveryUnit());
    const size_t batchSizes[] = {
        maxBatch(), 0, maxBatch(), 1, 0, maxBatch(), maxBatch(), 0, maxBatch()};
    int next = 0;
    for (const auto size : batchSizes) {
        assertAt(cursor->nextKeyValueView(recoveryUnit(), size), next++);
    }
    while (next < nToInsert) {
        assertAt(cursor->nextKeyValueView(recoveryUnit(), maxBatch()), next++);
    }
    ASSERT_TRUE(cursor->nextKeyValueView(recoveryUnit(), maxBatch()).isEmpty());
}

// A maxBatch of 0 must still return the following key when the last returned key has been
// deleted.
TEST_P(SortedDataInterfaceTestWithBatching, ZeroMaxBatchAfterLastReturnedKeyDeleted) {
    const auto sorted = newIndex();
    const int nToInsert = 10;
    insertKeys(*sorted, nToInsert);

    StorageWriteTransaction txn(recoveryUnit());
    const auto cursor = sorted->newCursor(opCtx(), recoveryUnit());
    for (int i = 0; i < 3; ++i) {
        assertAt(cursor->nextKeyValueView(recoveryUnit(), maxBatch()), i);
    }

    removeKey(*sorted, 2);

    for (int i = 3; i < nToInsert; ++i) {
        assertAt(cursor->nextKeyValueView(recoveryUnit(), 0), i);
    }
    ASSERT_TRUE(cursor->nextKeyValueView(recoveryUnit(), 0).isEmpty());
    txn.commit();
}

// A seek issued mid-scan must discard any buffered keys, so the following batched next() returns
// the key after the seek target.
TEST_P(SortedDataInterfaceTestWithBatching, SeekMidScan) {
    const auto sorted = newIndex();
    const int nToInsert = 10;
    insertKeys(*sorted, nToInsert);

    const auto cursor = sorted->newCursor(opCtx(), recoveryUnit());
    assertAt(cursor->nextKeyValueView(recoveryUnit(), maxBatch()), 0);

    auto seekKey7 = makeKeyStringForSeek(sorted.get(), BSON("" << 7), true, true);
    assertAt(cursor->seekForKeyValueView(recoveryUnit(), seekKey7.finishAndGetBuffer()), 7);
    assertAt(cursor->nextKeyValueView(recoveryUnit(), maxBatch()), 8);

    auto seekKey4 = makeKeyStringForSeek(sorted.get(), BSON("" << 4), true, true);
    ASSERT_EQ(cursor->seek(recoveryUnit(), seekKey4.finishAndGetBuffer()),
              IndexKeyEntry(BSON("" << 4), RecordId(5)));
    assertAt(cursor->nextKeyValueView(recoveryUnit(), maxBatch()), 5);
}

// Setting the end position mid-scan requires saving the cursor while rows are buffered; after
// restoring, the scan continues from the last returned key without skipping or repeating.
TEST_P(SortedDataInterfaceTestWithBatching, SetEndPositionMidScan) {
    const auto sorted = newIndex();
    const int nToInsert = 10;
    insertKeys(*sorted, nToInsert);

    const auto cursor = sorted->newCursor(opCtx(), recoveryUnit());
    for (int i = 0; i < 3; ++i) {
        assertAt(cursor->nextKeyValueView(recoveryUnit(), maxBatch()), i);
    }

    cursor->save();
    cursor->setEndPosition(BSON("" << nToInsert + 100), /*inclusive=*/true);
    cursor->restore(recoveryUnit());

    for (int i = 3; i < nToInsert; i++) {
        assertAt(cursor->nextKeyValueView(recoveryUnit(), maxBatch()), i);
    }
    ASSERT_TRUE(cursor->nextKeyValueView(recoveryUnit(), maxBatch()).isEmpty());
}

// Interleaving the unbatched next() variants with batched nextKeyValueView() must not skip or
// repeat keys.
TEST_P(SortedDataInterfaceTestWithBatching, InterleavedWithUnbatchedNext) {
    const auto sorted = newIndex();
    const int nToInsert = 12;
    insertKeys(*sorted, nToInsert);

    const auto cursor = sorted->newCursor(opCtx(), recoveryUnit());
    int next = 0;
    while (next < nToInsert) {
        switch (next % 3) {
            case 0:
                assertAt(cursor->nextKeyValueView(recoveryUnit(), maxBatch()), next);
                break;
            case 1:
                ASSERT_EQ(cursor->next(recoveryUnit()),
                          IndexKeyEntry(BSON("" << next), RecordId(next + 1)));
                break;
            case 2: {
                auto entry = cursor->nextKeyString(recoveryUnit());
                ASSERT(entry);
                ASSERT_EQ(entry->loc, RecordId(next + 1));
                break;
            }
        }
        ++next;
    }
    ASSERT_TRUE(cursor->nextKeyValueView(recoveryUnit(), maxBatch()).isEmpty());
}

// Reverse cursors do not batch, but must accept any maxBatch and scan in order to EOF.
TEST_P(SortedDataInterfaceTestWithBatching, Reverse) {
    const auto sorted = newIndex();
    const int nToInsert = 10;
    insertKeys(*sorted, nToInsert);

    const auto cursor = sorted->newCursor(opCtx(), recoveryUnit(), /*isForward=*/false);
    for (int i = nToInsert - 1; i >= 0; --i) {
        assertAt(cursor->nextKeyValueView(recoveryUnit(), maxBatch()), i);
    }
    ASSERT_TRUE(cursor->nextKeyValueView(recoveryUnit(), maxBatch()).isEmpty());
    ASSERT_TRUE(cursor->nextKeyValueView(recoveryUnit(), maxBatch()).isEmpty());
}

std::string batchedScanTestName(
    const testing::TestParamInfo<SortedDataInterfaceTestWithBatching::ParamType>& info) {
    constexpr std::string_view kNames[] = {"Standard", "Unique", "Id"};
    return std::string(kNames[static_cast<int>(info.param.kind)]) + "_" +
        std::to_string(info.param.maxBatch);
}

INSTANTIATE_TEST_SUITE_P(
    BatchedScanTests,
    SortedDataInterfaceTestWithBatching,
    testing::ConvertGenerator<SortedDataInterfaceTestParams::Tuple>(testing::Combine(
        testing::Values(IndexKind::kStandard, IndexKind::kUnique, IndexKind::kId),
        testing::Values(size_t{0}, size_t{1}, size_t{5}, size_t{10}, size_t{1000}))),
    batchedScanTestName);

TEST_F(SortedDataInterfaceTest, CursorIterate1) {
    const auto sorted(
        harnessHelper()->newSortedDataInterface(opCtx(), /*unique=*/false, /*partial=*/false));

    int N = 5;
    for (int i = 0; i < N; i++) {
        StorageWriteTransaction txn(recoveryUnit());
        ASSERT_SDI_INSERT_OK(
            sorted->insert(opCtx(),
                           recoveryUnit(),
                           makeKeyString(sorted.get(), BSON("" << i), RecordId(5, i * 2)),
                           true));
        txn.commit();
    }

    {
        const auto cursor(sorted->newCursor(opCtx(), recoveryUnit()));
        int n = 0;
        for (auto entry = cursor->next(recoveryUnit()); entry;
             entry = cursor->next(recoveryUnit())) {
            ASSERT_EQ(entry, IndexKeyEntry(BSON("" << n), RecordId(5, n * 2)));
            n++;
        }
        ASSERT_EQUALS(N, n);
    }
}

TEST_F(SortedDataInterfaceTest, CursorIterate1WithSaveRestore) {
    const auto sorted(
        harnessHelper()->newSortedDataInterface(opCtx(), /*unique=*/false, /*partial=*/false));

    int N = 5;
    for (int i = 0; i < N; i++) {
        StorageWriteTransaction txn(recoveryUnit());
        ASSERT_SDI_INSERT_OK(
            sorted->insert(opCtx(),
                           recoveryUnit(),
                           makeKeyString(sorted.get(), BSON("" << i), RecordId(5, i * 2)),
                           true));
        txn.commit();
    }

    {
        const auto cursor(sorted->newCursor(opCtx(), recoveryUnit()));
        int n = 0;
        for (auto entry = cursor->next(recoveryUnit()); entry;
             entry = cursor->next(recoveryUnit())) {
            ASSERT_EQ(entry, IndexKeyEntry(BSON("" << n), RecordId(5, n * 2)));
            n++;
            cursor->save();
            cursor->restore(recoveryUnit());
        }
        ASSERT_EQUALS(N, n);
    }
}


TEST_F(SortedDataInterfaceTest, CursorIterateAllDupKeysWithSaveRestore) {
    const auto sorted(
        harnessHelper()->newSortedDataInterface(opCtx(), /*unique=*/false, /*partial=*/false));

    int N = 5;
    for (int i = 0; i < N; i++) {
        StorageWriteTransaction txn(recoveryUnit());
        ASSERT_SDI_INSERT_OK(
            sorted->insert(opCtx(),
                           recoveryUnit(),
                           makeKeyString(sorted.get(), BSON("" << 5), RecordId(5, i * 2)),
                           true));
        txn.commit();
    }

    {
        const auto cursor(sorted->newCursor(opCtx(), recoveryUnit()));
        int n = 0;
        for (auto entry = cursor->next(recoveryUnit()); entry;
             entry = cursor->next(recoveryUnit())) {
            ASSERT_EQ(entry, IndexKeyEntry(BSON("" << 5), RecordId(5, n * 2)));
            n++;
            cursor->save();
            cursor->restore(recoveryUnit());
        }
        ASSERT_EQUALS(N, n);
    }
}

class SortedDataInterfaceTestBoundaryTest : public SortedDataInterfaceTest {
public:
    enum class IndexType { kId, kUnique, kNonUnique };
    void testBoundaries(IndexType type, bool forward, bool inclusive) {
        std::unique_ptr<SortedDataInterface> sorted;
        if (IndexType::kId == type) {
            sorted = harnessHelper()->newIdIndexSortedDataInterface(opCtx());
        } else {
            sorted = harnessHelper()->newSortedDataInterface(opCtx(),
                                                             IndexType::kUnique == type,
                                                             /*partial=*/false);
        }

        ASSERT(sorted->isEmpty(opCtx(), recoveryUnit()));

        int nToInsert = 10;
        for (int i = 0; i < nToInsert; i++) {
            StorageWriteTransaction txn(recoveryUnit());
            BSONObj key = BSON("" << i);
            RecordId loc(42 + i * 2);
            ASSERT_SDI_INSERT_OK(sorted->insert(opCtx(),
                                                recoveryUnit(),
                                                makeKeyString(sorted.get(), key, loc),
                                                /*dupsAllowed=*/false));
            txn.commit();
        }

        {
            const auto cursor(sorted->newCursor(opCtx(), recoveryUnit(), forward));
            int startVal = 2;
            int endVal = 6;
            if (!forward)
                std::swap(startVal, endVal);

            auto startKey = BSON("" << startVal);
            auto endKey = BSON("" << endVal);
            cursor->setEndPosition(endKey, inclusive);

            auto entry =
                cursor->seek(recoveryUnit(),
                             makeKeyStringForSeek(sorted.get(), startKey, forward, inclusive)
                                 .finishAndGetBuffer());

            // Check that the cursor returns the expected values in range.
            int step = forward ? 1 : -1;
            for (int i = startVal + (inclusive ? 0 : step); i != endVal + (inclusive ? step : 0);
                 i += step) {
                ASSERT_EQ(entry, IndexKeyEntry(BSON("" << i), RecordId(42 + i * 2)));
                entry = cursor->next(recoveryUnit());
            }
            ASSERT(!entry);

            // Cursor at EOF should remain at EOF when advanced
            ASSERT(!cursor->next(recoveryUnit()));
        }
    }
};

TEST_F(SortedDataInterfaceTestBoundaryTest, UniqueForwardWithNonInclusiveBoundaries) {
    testBoundaries(IndexType::kUnique, /*forward=*/true, /*inclusive=*/false);
}

TEST_F(SortedDataInterfaceTestBoundaryTest, NonUniqueForwardWithNonInclusiveBoundaries) {
    testBoundaries(IndexType::kNonUnique, /*forward=*/true, /*inclusive=*/false);
}

TEST_F(SortedDataInterfaceTestBoundaryTest, IdForwardWithNonInclusiveBoundaries) {
    testBoundaries(IndexType::kId, /*forward=*/true, /*inclusive=*/false);
}

TEST_F(SortedDataInterfaceTestBoundaryTest, UniqueForwardWithInclusiveBoundaries) {
    testBoundaries(IndexType::kUnique, /*forward=*/true, /*inclusive=*/true);
}

TEST_F(SortedDataInterfaceTestBoundaryTest, NonUniqueForwardWithInclusiveBoundaries) {
    testBoundaries(IndexType::kNonUnique, /*forward=*/true, /*inclusive=*/true);
}

TEST_F(SortedDataInterfaceTestBoundaryTest, IdForwardWithInclusiveBoundaries) {
    testBoundaries(IndexType::kId, /*forward=*/true, /*inclusive=*/true);
}

TEST_F(SortedDataInterfaceTestBoundaryTest, UniqueBackwardWithNonInclusiveBoundaries) {
    testBoundaries(IndexType::kUnique, /*forward=*/false, /*inclusive=*/false);
}

TEST_F(SortedDataInterfaceTestBoundaryTest, NonUniqueBackwardWithNonInclusiveBoundaries) {
    testBoundaries(IndexType::kNonUnique, /*forward=*/false, /*inclusive=*/false);
}

TEST_F(SortedDataInterfaceTestBoundaryTest, IdBackwardWithNonInclusiveBoundaries) {
    testBoundaries(IndexType::kId, /*forward=*/false, /*inclusive=*/false);
}

TEST_F(SortedDataInterfaceTestBoundaryTest, UniqueBackwardWithInclusiveBoundaries) {
    testBoundaries(IndexType::kUnique, /*forward=*/false, /*inclusive=*/true);
}

TEST_F(SortedDataInterfaceTestBoundaryTest, NonUniqueBackwardWithInclusiveBoundaries) {
    testBoundaries(IndexType::kNonUnique, /*forward=*/false, /*inclusive=*/true);
}

TEST_F(SortedDataInterfaceTestBoundaryTest, IdBackwardWithInclusiveBoundaries) {
    testBoundaries(IndexType::kId, /*forward=*/false, /*inclusive=*/true);
}

}  // namespace
}  // namespace mongo
