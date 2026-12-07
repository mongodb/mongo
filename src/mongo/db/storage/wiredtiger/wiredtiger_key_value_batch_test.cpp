// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/storage/wiredtiger/wiredtiger_key_value_batch.h"

#include "mongo/base/checked_cast.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_cursor.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_record_store.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_record_store_test_harness.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_recovery_unit.h"
#include "mongo/unittest/unittest.h"

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <wiredtiger.h>

namespace mongo {
namespace {

constexpr size_t kNumRecords = 10;

class WiredTigerKeyValueBatchTest : public unittest::Test {
protected:
    void setUp() override {
        _harness = std::make_unique<WiredTigerHarnessHelper>();
        _rs = _harness->newRecordStore();
        _opCtx = _harness->newOperationContext();
        _ru = shard_role_details::getRecoveryUnit(_opCtx.get());

        StorageWriteTransaction txn(*_ru);
        for (size_t i = 0; i < kNumRecords; ++i) {
            BSONObj doc = BSON("i" << static_cast<int>(i));
            _docs.push_back(doc.getOwned());
            ASSERT_OK(
                _rs->insertRecord(_opCtx.get(), *_ru, doc.objdata(), doc.objsize(), Timestamp()));
        }
        txn.commit();
    }

    void tearDown() override {
        _cursor.reset();
        _opCtx.reset();
        _rs.reset();
        _harness.reset();
    }

    WT_CURSOR* openCursor() {
        auto& wtRu = WiredTigerRecoveryUnit::get(*_ru);
        auto* wtRs = checked_cast<WiredTigerRecordStore*>(_rs.get());
        auto params = getWiredTigerCursorParams(wtRu, wtRs->tableId(), /*allowOverwrite=*/true);
        _cursor.emplace(std::move(params), wtRs->getURI(), *wtRu.getSession());
        return _cursor->get();
    }

    std::string_view valueView(const WT_ITEM& item) {
        return {static_cast<const char*>(item.data), item.size};
    }

    std::string_view docView(size_t i) {
        return {_docs[i].objdata(), static_cast<size_t>(_docs[i].objsize())};
    }

    std::unique_ptr<WiredTigerHarnessHelper> _harness;
    std::unique_ptr<RecordStore> _rs;
    ServiceContext::UniqueOperationContext _opCtx;
    RecoveryUnit* _ru;
    boost::optional<WiredTigerCursor> _cursor;
    std::vector<BSONObj> _docs;
};

TEST_F(WiredTigerKeyValueBatchTest, StartsEmpty) {
    WiredTigerKeyValueBatch batch;
    ASSERT_FALSE(batch.hasBuffered());
}

TEST_F(WiredTigerKeyValueBatchTest, RefreshBuffersAtLeastOneAndAtMostMaxBatch) {
    WT_CURSOR* c = openCursor();
    WiredTigerKeyValueBatch batch;

    static constexpr size_t kMaxBatch{4};
    const size_t buffered = batch.fill(_opCtx.get(), *_ru, c, kMaxBatch);
    EXPECT_GE(buffered, 1u);
    EXPECT_LE(buffered, kMaxBatch);
    EXPECT_TRUE(batch.hasBuffered());
}

TEST_F(WiredTigerKeyValueBatchTest, DrainsAllRecordsInOrderAcrossRefreshes) {
    WT_CURSOR* c = openCursor();
    WiredTigerKeyValueBatch batch;

    size_t i = 0;
    static constexpr size_t kMaxBatch{3};
    while (batch.fill(_opCtx.get(), *_ru, c, kMaxBatch) > 0) {
        while (batch.hasBuffered()) {
            auto kv = batch.nextFromBatch();
            ASSERT_GT(kv.key.size(), 0u);
            ASSERT_LT(i, kNumRecords);
            ASSERT_EQ(valueView(*kv.value.get()), docView(i++));
        }
    }
    EXPECT_EQ(i, kNumRecords);
    EXPECT_FALSE(batch.hasBuffered());
}

TEST_F(WiredTigerKeyValueBatchTest, RefreshWithRowsRemainingReturnsRemainingWithoutAdvancing) {
    WT_CURSOR* c = openCursor();
    WiredTigerKeyValueBatch batch;

    const size_t first = batch.fill(_opCtx.get(), *_ru, c, kNumRecords);
    ASSERT_GE(first, 1u);

    WT_ITEM positionBefore;
    ASSERT_EQ(0, c->get_raw_key_value(c, &positionBefore, nullptr));
    const std::string savedPosition(valueView(positionBefore));

    ASSERT_EQ(first, batch.fill(_opCtx.get(), *_ru, c, kNumRecords));

    WT_ITEM positionAfter;
    ASSERT_EQ(0, c->get_raw_key_value(c, &positionAfter, nullptr));
    ASSERT_EQ(std::string_view(savedPosition), valueView(positionAfter));

    auto kv = batch.nextFromBatch();
    ASSERT_EQ(valueView(*kv.value.get()), docView(0));
    if (first > 1) {
        ASSERT_EQ(first - 1, batch.fill(_opCtx.get(), *_ru, c, kNumRecords));
    }
}

TEST_F(WiredTigerKeyValueBatchTest, ClearDiscardsBufferedRows) {
    WT_CURSOR* c = openCursor();
    WiredTigerKeyValueBatch batch;

    static constexpr size_t kMaxBatch{4};
    ASSERT_GE(batch.fill(_opCtx.get(), *_ru, c, kMaxBatch), 1u);
    ASSERT_TRUE(batch.hasBuffered());
    batch.clear();
    ASSERT_FALSE(batch.hasBuffered());
}

TEST_F(WiredTigerKeyValueBatchTest, NotExpiredWhileSnapshotUnchanged) {
    WT_CURSOR* c = openCursor();
    WiredTigerKeyValueBatch batch;

    ASSERT_GE(batch.fill(_opCtx.get(), *_ru, c, 4), 1u);
    ASSERT_TRUE(batch.hasBuffered());
    ASSERT_FALSE(batch.isExpired(*_ru));
}

TEST_F(WiredTigerKeyValueBatchTest, ExpiredAfterSnapshotChange) {
    WT_CURSOR* c = openCursor();
    WiredTigerKeyValueBatch batch;

    ASSERT_GE(batch.fill(_opCtx.get(), *_ru, c, 4), 1u);
    ASSERT_FALSE(batch.isExpired(*_ru));

    StorageWriteTransaction(*_ru).commit();

    ASSERT_TRUE(batch.isExpired(*_ru));
}

TEST_F(WiredTigerKeyValueBatchTest, ClearResetsSnapshotId) {
    WT_CURSOR* c = openCursor();
    WiredTigerKeyValueBatch batch;

    ASSERT_GE(batch.fill(_opCtx.get(), *_ru, c, 4), 1u);
    ASSERT_FALSE(batch.isExpired(*_ru));
    batch.clear();
    ASSERT_TRUE(batch.isExpired(*_ru));
}

TEST_F(WiredTigerKeyValueBatchTest, ReturnsZeroAtEofWithNothingBuffered) {
    WT_CURSOR* c = openCursor();
    WiredTigerKeyValueBatch batch;

    size_t last = kNumRecords;
    static constexpr size_t kMaxBatch{4};
    while (last > 0) {
        last = batch.fill(_opCtx.get(), *_ru, c, kMaxBatch);
        while (batch.hasBuffered()) {
            static_cast<void>(batch.nextFromBatch());
        }
    }
    EXPECT_EQ(0u, last);
    EXPECT_FALSE(batch.hasBuffered());
}

}  // namespace
}  // namespace mongo
