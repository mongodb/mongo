// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/oid.h"
#include "mongo/db/record_id.h"
#include "mongo/db/record_id_helpers.h"
#include "mongo/db/service_context.h"
#include "mongo/db/storage/damage_vector.h"
#include "mongo/db/storage/record_data.h"
#include "mongo/db/storage/record_store.h"
#include "mongo/db/storage/record_store_test_harness.h"
#include "mongo/db/storage/record_store_write_conflict_fail_points.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

#include <boost/move/utility_core.hpp>
#include <boost/optional/optional.hpp>
#include <gmock/gmock.h>

namespace mongo {
namespace {

TEST(RecordStoreTest, Simple1) {
    const auto harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    ASSERT_EQUALS(0, rs->approximateNumRecords());

    std::string s = "eliot was here";

    RecordId loc1;

    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
        {
            StorageWriteTransaction txn(ru);
            StatusWith<RecordId> res =
                rs->insertRecord(opCtx.get(),
                                 *shard_role_details::getRecoveryUnit(opCtx.get()),
                                 s.c_str(),
                                 s.size() + 1,
                                 Timestamp());
            ASSERT_OK(res.getStatus());
            loc1 = res.getValue();
            txn.commit();
        }

        ASSERT_EQUALS(s, rs->dataFor(opCtx.get(), ru, loc1).data());
    }

    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        ASSERT_EQUALS(
            s,
            rs->dataFor(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), loc1)
                .data());
        ASSERT_EQUALS(1, rs->approximateNumRecords());

        RecordData rd;
        ASSERT(!rs->findRecord(opCtx.get(),
                               *shard_role_details::getRecoveryUnit(opCtx.get()),
                               RecordId(111, 17),
                               &rd));
        ASSERT(rd.data() == nullptr);

        ASSERT(rs->findRecord(
            opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), loc1, &rd));
        ASSERT_EQUALS(s, rd.data());
    }

    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
        {
            StorageWriteTransaction txn(ru);
            StatusWith<RecordId> res =
                rs->insertRecord(opCtx.get(),
                                 *shard_role_details::getRecoveryUnit(opCtx.get()),
                                 s.c_str(),
                                 s.size() + 1,
                                 Timestamp());
            ASSERT_OK(res.getStatus());
            txn.commit();
        }
    }

    ASSERT_EQUALS(2, rs->approximateNumRecords());
}

TEST(RecordStoreTest, Delete1) {
    const auto harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    ASSERT_EQUALS(0, rs->approximateNumRecords());

    std::string s = "eliot was here";

    RecordId loc;
    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());

        {
            StorageWriteTransaction txn(ru);
            StatusWith<RecordId> res =
                rs->insertRecord(opCtx.get(),
                                 *shard_role_details::getRecoveryUnit(opCtx.get()),
                                 s.c_str(),
                                 s.size() + 1,
                                 Timestamp());
            ASSERT_OK(res.getStatus());
            loc = res.getValue();
            txn.commit();
        }

        ASSERT_EQUALS(s, rs->dataFor(opCtx.get(), ru, loc).data());
    }

    ASSERT_EQUALS(1, rs->approximateNumRecords());

    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());

        {
            StorageWriteTransaction txn(ru);
            rs->deleteRecord(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), loc);
            txn.commit();
        }

        ASSERT_EQUALS(0, rs->approximateNumRecords());
    }
}

TEST(RecordStoreTest, Delete2) {
    const auto harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    ASSERT_EQUALS(0, rs->approximateNumRecords());

    std::string s = "eliot was here";

    RecordId loc;
    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());

        {
            StorageWriteTransaction txn(ru);
            StatusWith<RecordId> res =
                rs->insertRecord(opCtx.get(),
                                 *shard_role_details::getRecoveryUnit(opCtx.get()),
                                 s.c_str(),
                                 s.size() + 1,
                                 Timestamp());
            ASSERT_OK(res.getStatus());
            res = rs->insertRecord(opCtx.get(),
                                   *shard_role_details::getRecoveryUnit(opCtx.get()),
                                   s.c_str(),
                                   s.size() + 1,
                                   Timestamp());
            ASSERT_OK(res.getStatus());
            loc = res.getValue();
            txn.commit();
        }
    }

    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        ASSERT_EQUALS(
            s,
            rs->dataFor(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), loc)
                .data());
        ASSERT_EQUALS(2, rs->approximateNumRecords());
    }

    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
        {
            StorageWriteTransaction txn(ru);
            rs->deleteRecord(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), loc);
            txn.commit();
        }
    }
}

TEST(RecordStoreTest, Update1) {
    const auto harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        ASSERT_EQUALS(0, rs->approximateNumRecords());
    }

    std::string s1 = "eliot was here";
    std::string s2 = "eliot was here again";

    RecordId loc;
    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
        {
            StorageWriteTransaction txn(ru);
            StatusWith<RecordId> res =
                rs->insertRecord(opCtx.get(),
                                 *shard_role_details::getRecoveryUnit(opCtx.get()),
                                 s1.c_str(),
                                 s1.size() + 1,
                                 Timestamp());
            ASSERT_OK(res.getStatus());
            loc = res.getValue();
            txn.commit();
        }
    }

    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        ASSERT_EQUALS(
            s1,
            rs->dataFor(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), loc)
                .data());
    }

    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
        {
            StorageWriteTransaction txn(ru);
            Status status = rs->updateRecord(opCtx.get(), ru, loc, s2.c_str(), s2.size() + 1);
            ASSERT_OK(status);

            txn.commit();
        }
    }

    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        ASSERT_EQUALS(1, rs->approximateNumRecords());
        ASSERT_EQUALS(
            s2,
            rs->dataFor(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), loc)
                .data());
    }
}

TEST(RecordStoreTest, UpdateInPlace1) {
    const auto harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    if (!rs->updateWithDamagesSupported())
        return;

    std::string s1 = "aaa111bbb";
    std::string s2 = "aaa222bbb";

    RecordId loc;
    const RecordData s1Rec(s1.c_str(), s1.size() + 1);
    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
        {
            StorageWriteTransaction txn(ru);
            StatusWith<RecordId> res =
                rs->insertRecord(opCtx.get(),
                                 *shard_role_details::getRecoveryUnit(opCtx.get()),
                                 s1Rec.data(),
                                 s1Rec.size(),
                                 Timestamp());
            ASSERT_OK(res.getStatus());
            loc = res.getValue();
            txn.commit();
        }
    }

    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        ASSERT_EQUALS(
            s1,
            rs->dataFor(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), loc)
                .data());
    }

    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
        {
            StorageWriteTransaction txn(ru);
            const char* damageSource = "222";
            DamageVector dv;
            dv.push_back(DamageEvent());
            dv[0].sourceOffset = 0;
            dv[0].sourceSize = 3;
            dv[0].targetOffset = 3;
            dv[0].targetSize = 3;

            auto newRecStatus =
                rs->updateWithDamages(opCtx.get(),
                                      *shard_role_details::getRecoveryUnit(opCtx.get()),
                                      loc,
                                      s1Rec,
                                      damageSource,
                                      dv,
                                      /*cursor=*/nullptr);
            ASSERT_OK(newRecStatus.getStatus());
            ASSERT_EQUALS(s2, newRecStatus.getValue().data());
            txn.commit();
        }
    }

    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        ASSERT_EQUALS(
            s2,
            rs->dataFor(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), loc)
                .data());
    }
}

TEST(RecordStoreTest, Truncate1) {
    const auto harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    ASSERT_EQUALS(0, rs->approximateNumRecords());

    std::string s = "eliot was here";

    RecordId loc;
    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
        {
            StorageWriteTransaction txn(ru);
            StatusWith<RecordId> res =
                rs->insertRecord(opCtx.get(),
                                 *shard_role_details::getRecoveryUnit(opCtx.get()),
                                 s.c_str(),
                                 s.size() + 1,
                                 Timestamp());
            ASSERT_OK(res.getStatus());
            loc = res.getValue();
            txn.commit();
        }
    }


    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        ASSERT_EQUALS(
            s,
            rs->dataFor(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), loc)
                .data());
    }

    ASSERT_EQUALS(1, rs->approximateNumRecords());

    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
        {
            StorageWriteTransaction txn(ru);
            rs->truncate(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()))
                .transitional_ignore();
            txn.commit();
        }
    }

    ASSERT_EQUALS(0, rs->approximateNumRecords());
}

TEST(RecordStoreTest, Cursor1) {
    const int N = 10;

    const auto harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    ASSERT_EQUALS(0, rs->approximateNumRecords());

    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
        {
            StorageWriteTransaction txn(ru);
            for (int i = 0; i < N; i++) {
                std::string s = str::stream() << "eliot" << i;
                ASSERT_OK(rs->insertRecord(opCtx.get(),
                                           *shard_role_details::getRecoveryUnit(opCtx.get()),
                                           s.c_str(),
                                           s.size() + 1,
                                           Timestamp())
                              .getStatus());
            }
            txn.commit();
        }
    }

    ASSERT_EQUALS(N, rs->approximateNumRecords());

    {
        int x = 0;
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto cursor = rs->getCursor(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()));
        while (auto record = cursor->next()) {
            std::string s = str::stream() << "eliot" << x++;
            ASSERT_EQUALS(s, record->data.data());
        }
        ASSERT_EQUALS(N, x);
        ASSERT(!cursor->next());
    }

    {
        int x = N;
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto cursor =
            rs->getCursor(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), false);
        while (auto record = cursor->next()) {
            std::string s = str::stream() << "eliot" << --x;
            ASSERT_EQUALS(s, record->data.data());
        }
        ASSERT_EQUALS(0, x);
        ASSERT(!cursor->next());
    }
}

TEST(RecordStoreTest, CursorRestoreForward) {
    const auto harnessHelper = newRecordStoreHarnessHelper();
    const std::string ns = "test.a";

    auto rs = harnessHelper->newRecordStore(ns, {});
    ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());


    auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
    {
        StorageWriteTransaction txn(ru);
        std::string s = "test";
        for (int i = 1; i <= 3; i++) {
            ASSERT_OK(rs->insertRecord(opCtx.get(),
                                       *shard_role_details::getRecoveryUnit(opCtx.get()),
                                       RecordId(i),
                                       s.c_str(),
                                       s.size() + 1,
                                       Timestamp())
                          .getStatus());
        }
        txn.commit();
    }

    auto cursor = rs->getCursor(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()));
    auto r1 = cursor->next();
    ASSERT(r1);
    ASSERT_EQ(RecordId(1), r1->id);

    cursor->save();
    ru.abandonSnapshot();
    cursor->restore(ru);

    auto r2 = cursor->next();
    ASSERT(r2);
    ASSERT_EQ(RecordId(2), r2->id);

    cursor->save();
    ru.abandonSnapshot();
    cursor->restore(ru);

    auto r3 = cursor->next();
    ASSERT(r3);
    ASSERT_EQ(RecordId(3), r3->id);

    auto end = cursor->next();
    ASSERT_EQ(boost::none, end);
}

TEST(RecordStoreTest, CursorRestoreReverse) {
    const auto harnessHelper = newRecordStoreHarnessHelper();
    const std::string ns = "test.a";

    auto rs = harnessHelper->newRecordStore(ns, {});
    ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());

    {
        StorageWriteTransaction txn(ru);
        std::string s = "test";
        for (int i = 1; i <= 3; i++) {
            ASSERT_OK(rs->insertRecord(opCtx.get(),
                                       *shard_role_details::getRecoveryUnit(opCtx.get()),
                                       RecordId(i),
                                       s.c_str(),
                                       s.size() + 1,
                                       Timestamp())
                          .getStatus());
        }
        txn.commit();
    }

    auto cursor =
        rs->getCursor(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), false);
    auto r1 = cursor->next();
    ASSERT(r1);
    ASSERT_EQ(RecordId(3), r1->id);

    cursor->save();
    ru.abandonSnapshot();
    cursor->restore(ru);

    auto r2 = cursor->next();
    ASSERT(r2);
    ASSERT_EQ(RecordId(2), r2->id);

    cursor->save();
    ru.abandonSnapshot();
    cursor->restore(ru);

    auto r3 = cursor->next();
    ASSERT(r3);
    ASSERT_EQ(RecordId(1), r3->id);

    auto end = cursor->next();
    ASSERT_EQ(boost::none, end);
}

TEST(RecordStoreTest, CursorRestoreDeletedDoc) {
    const auto harnessHelper = newRecordStoreHarnessHelper();
    const std::string ns = "test.a";

    auto rs = harnessHelper->newRecordStore(ns, {});
    ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());

    {
        StorageWriteTransaction txn(ru);
        std::string s = "test";
        for (int i = 1; i <= 3; i++) {
            ASSERT_OK(rs->insertRecord(opCtx.get(),
                                       *shard_role_details::getRecoveryUnit(opCtx.get()),
                                       RecordId(i),
                                       s.c_str(),
                                       s.size() + 1,
                                       Timestamp())
                          .getStatus());
        }
        txn.commit();
    }

    auto cursor = rs->getCursor(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()));
    auto r1 = cursor->next();
    ASSERT(r1);
    ASSERT_EQ(RecordId(1), r1->id);

    cursor->save();
    ru.abandonSnapshot();

    {
        StorageWriteTransaction txn(ru);
        rs->deleteRecord(
            opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), RecordId(1));
        txn.commit();
    }
    cursor->restore(ru);

    auto r2 = cursor->next();
    ASSERT(r2);
    ASSERT_EQ(RecordId(2), r2->id);

    cursor->save();
    ru.abandonSnapshot();

    {
        StorageWriteTransaction txn(ru);
        rs->deleteRecord(
            opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), RecordId(2));
        txn.commit();
    }
    cursor->restore(ru);

    auto r3 = cursor->next();
    ASSERT(r3);
    ASSERT_EQ(RecordId(3), r3->id);

    cursor->save();
    ru.abandonSnapshot();

    {
        StorageWriteTransaction txn(ru);
        rs->deleteRecord(
            opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), RecordId(3));
        txn.commit();
    }
    cursor->restore(ru);

    auto end = cursor->next();
    ASSERT_EQ(boost::none, end);
}

TEST(RecordStoreTest, CursorSaveRestoreSeek) {
    const auto harnessHelper = newRecordStoreHarnessHelper();
    const std::string ns = "test.a";

    auto rs = harnessHelper->newRecordStore(ns, {});
    ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());

    {
        StorageWriteTransaction txn(ru);
        std::string s = "test";
        for (int i = 1; i <= 2; i++) {
            ASSERT_OK(rs->insertRecord(opCtx.get(),
                                       *shard_role_details::getRecoveryUnit(opCtx.get()),
                                       RecordId(i),
                                       s.c_str(),
                                       s.size() + 1,
                                       Timestamp())
                          .getStatus());
        }
        txn.commit();
    }

    auto cursor = rs->getCursor(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()));
    auto r1 = cursor->next();
    ASSERT(r1);
    ASSERT_EQ(RecordId(1), r1->id);

    auto r2 = cursor->next();
    ASSERT(r2);
    ASSERT_EQ(RecordId(2), r2->id);

    cursor->save();
    cursor->restore(ru);

    r1 = cursor->seekExact(RecordId(1));
    ASSERT(r1);
    ASSERT_EQ(RecordId(1), r1->id);
}

TEST(RecordStoreTest, CursorSaveUnpositionedRestoreSeek) {
    const auto harnessHelper = newRecordStoreHarnessHelper();
    const std::string ns = "test.a";

    auto rs = harnessHelper->newRecordStore(ns, {});
    ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());

    {
        StorageWriteTransaction txn(ru);
        std::string s = "test";
        for (int i = 1; i <= 2; i++) {
            ASSERT_OK(rs->insertRecord(opCtx.get(),
                                       *shard_role_details::getRecoveryUnit(opCtx.get()),
                                       RecordId(i),
                                       s.c_str(),
                                       s.size() + 1,
                                       Timestamp())
                          .getStatus());
        }
        txn.commit();
    }

    auto cursor = rs->getCursor(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()));
    auto r1 = cursor->next();
    ASSERT(r1);
    ASSERT_EQ(RecordId(1), r1->id);

    auto r2 = cursor->next();
    ASSERT(r2);
    ASSERT_EQ(RecordId(2), r2->id);

    cursor->saveUnpositioned();
    cursor->restore(ru);

    r1 = cursor->seekExact(RecordId(1));
    ASSERT(r1);
    ASSERT_EQ(RecordId(1), r1->id);
}

TEST(RecordStoreTest, ClusteredRecordStore) {
    const auto harnessHelper = newRecordStoreHarnessHelper();
    const std::string ns = "testDB.clusteredColl";
    RecordStore::Options rsOptions = harnessHelper->clusteredRecordStoreOptions();
    std::unique_ptr<RecordStore> rs = harnessHelper->newRecordStore(ns, rsOptions);
    invariant(rs->keyFormat() == KeyFormat::String);

    const int numRecords = 100;
    std::vector<Record> records;
    std::vector<Timestamp> timestamps(numRecords, Timestamp());

    for (int i = 0; i < numRecords; i++) {
        auto oid = OID::gen();
        BSONObj doc = BSON("_id" << oid << "i" << i);
        RecordData recordData = RecordData(doc.objdata(), doc.objsize());
        recordData.makeOwned();
        auto rid = record_id_helpers::keyForOID(oid);
        records.push_back({rid, recordData});
    }

    // The lower 3 bytes of an OID are a counter, which is incremented for each OID being generated.
    // This counter can wrap around and result in the records in the 'records' vector not being
    // sorted by OID. We sort the vector here so that it matches the order of records returned from
    // the record store, which will be returned in RecordId order.
    std::sort(records.begin(), records.end(), [](const Record& a, const Record& b) {
        return a.id < b.id;
    });

    auto opCtx = harnessHelper->newOperationContext();
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
    {
        StorageWriteTransaction txn(ru);
        ASSERT_OK(rs->insertRecords(
            opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), &records, timestamps));
        txn.commit();
    }

    {
        int currRecord = 0;
        auto cursor = rs->getCursor(
            opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), /*forward=*/true);
        while (auto record = cursor->next()) {
            ASSERT_EQ(record->id, records.at(currRecord).id);
            ASSERT_EQ(0, strcmp(records.at(currRecord).data.data(), record->data.data()));
            currRecord++;
        }

        ASSERT_EQ(numRecords, currRecord);
    }

    if (auto cursor =
            rs->getRandomCursor(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()))) {
        auto record = cursor->next();
        ASSERT(record);

        auto it =
            std::find_if(records.begin(), records.end(), [&](const Record savedRecord) -> bool {
                if (savedRecord.id == record->id) {
                    return true;
                }
                return false;
            });

        ASSERT(it != records.end());
        ASSERT_EQ(0, strcmp(it->data.data(), record->data.data()));
    }

    {
        for (int i = 0; i < numRecords; i += 10) {
            RecordData rd;
            ASSERT_TRUE(rs->findRecord(opCtx.get(),
                                       *shard_role_details::getRecoveryUnit(opCtx.get()),
                                       records.at(i).id,
                                       &rd));
            ASSERT_EQ(0, strcmp(records.at(i).data.data(), rd.data()));
        }


        RecordId minId = record_id_helpers::keyForOID(OID());
        ASSERT_FALSE(rs->findRecord(
            opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), minId, nullptr));

        RecordId maxId = record_id_helpers::keyForOID(OID::max());
        ASSERT_FALSE(rs->findRecord(
            opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), maxId, nullptr));
    }

    {
        BSONObj doc = BSON("i" << "updated");

        StorageWriteTransaction txn(ru);
        for (int i = 0; i < numRecords; i += 10) {
            ASSERT_OK(
                rs->updateRecord(opCtx.get(), ru, records.at(i).id, doc.objdata(), doc.objsize()));
        }
        txn.commit();

        for (int i = 0; i < numRecords; i += 10) {
            RecordData rd;
            ASSERT_TRUE(rs->findRecord(opCtx.get(),
                                       *shard_role_details::getRecoveryUnit(opCtx.get()),
                                       records.at(i).id,
                                       &rd));
            ASSERT_EQ(0, strcmp(doc.objdata(), rd.data()));
        }
    }

    {
        StorageWriteTransaction txn(ru);
        for (int i = 0; i < numRecords; i += 10) {
            rs->deleteRecord(
                opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), records.at(i).id);
        }
        txn.commit();

        ASSERT_EQ(numRecords - 10, rs->approximateNumRecords());
    }
}

TEST(RecordStoreTest, ClusteredCappedRecordStoreSeek) {
    const auto harnessHelper = newRecordStoreHarnessHelper();
    RecordStore::Options rsOptions = harnessHelper->clusteredRecordStoreOptions();
    rsOptions.isCapped = true;
    const std::string ns = "test.clusteredCappedColl";
    std::unique_ptr<RecordStore> rs = harnessHelper->newRecordStore(ns, rsOptions);
    invariant(rs->keyFormat() == KeyFormat::String);

    auto opCtx = harnessHelper->newOperationContext();
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());

    const int numRecords = 100;
    std::vector<Record> records;
    std::vector<Timestamp> timestamps;
    for (int i = 0; i < numRecords; i++) {
        timestamps.push_back(Timestamp(i, 1));
    }

    // Insert RecordIds where the timestamp part of the OID correlates directly with the seconds in
    // the Timestamp.
    for (int i = 0; i < numRecords; i++) {
        BSONObj doc = BSON("i" << i);
        RecordData recordData = RecordData(doc.objdata(), doc.objsize());
        recordData.makeOwned();

        auto oid = OID::gen();
        oid.setTimestamp(timestamps[i].getSecs());

        auto id = record_id_helpers::keyForOID(oid);
        auto record = Record{id, recordData};
        std::vector<Record> recVec = {record};

        StorageWriteTransaction txn(ru);
        ASSERT_OK(rs->insertRecords(opCtx.get(),
                                    *shard_role_details::getRecoveryUnit(opCtx.get()),
                                    &recVec,
                                    {timestamps[i]}));
        txn.commit();

        records.push_back(record);
    }

    for (int i = 0; i < numRecords - 1; i++) {
        // Generate an OID RecordId with a timestamp part and high bits elsewhere such that it
        // always compares greater than or equal to the OIDs we inserted.


        auto oid = OID::max();
        oid.setTimestamp(i);

        auto rid = record_id_helpers::keyForOID(oid);
        auto cur = rs->getCursor(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()));
        auto rec = cur->seek(rid, SeekableRecordCursor::BoundInclusion::kInclude);
        ASSERT(rec);
        ASSERT_GT(rec->id, rid);
    }

    for (int i = 1; i < numRecords; i++) {
        // Generate an OID RecordId with only a timestamp part and zeroes elsewhere such that it
        // always compares less than or equal to the OIDs we inserted.

        auto oid = OID();
        oid.setTimestamp(i);

        auto rid = record_id_helpers::keyForOID(oid);
        auto cur = rs->getCursor(
            opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), /*forward=*/false);
        auto rec = cur->seek(rid, SeekableRecordCursor::BoundInclusion::kInclude);
        ASSERT(rec);
        ASSERT_LT(rec->id, rid);
    }
}

// Verify that a failed restore leaves the _hasRestored flag unset.
DEATH_TEST_REGEX(RecordStoreTestDeathTest,
                 FailedRestoreDoesNotSetFlag,
                 "Invariant failure.*_hasRestored") {
    const auto harnessHelper(newRecordStoreHarnessHelper());
    auto rs(harnessHelper->newRecordStore());
    {
        auto opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());

        char data[] = "data";
        StorageWriteTransaction txn(ru);
        ASSERT_OK(rs->insertRecord(opCtx.get(),
                                   *shard_role_details::getRecoveryUnit(opCtx.get()),
                                   data,
                                   strlen(data) + 1,
                                   Timestamp()));
        txn.commit();

        auto cursor = rs->getCursor(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()));
        // Positions cursor at first record for save()
        ASSERT(cursor->next());
        // Clears _hasRestored
        cursor->save();
        auto restoreFailed = [&]() {
            try {
                auto failPoint = enableWriteConflictForReads(
                    FailPoint::ModeOptions{.mode = FailPoint::Mode::alwaysOn});
                // Should not set _hasRestored
                cursor->restore(ru);
                return false;
            } catch (const ExceptionFor<ErrorCodes::WriteConflict>&) {
                return true;
            }
        }();
        ASSERT(restoreFailed);
        // Calling next() should fail the invariant(_hasRestored)
        cursor->next();
    }
}

std::vector<RecordId> insertRecordsForPrefetchTest(RecordStoreHarnessHelper* harnessHelper,
                                                   RecordStore* rs,
                                                   int nToInsert) {
    std::vector<RecordId> ids;
    ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
    for (int i = 0; i < nToInsert; ++i) {
        StorageWriteTransaction txn(ru);
        StatusWith<RecordId> res = rs->insertRecord(opCtx.get(), ru, "abc", 4, Timestamp());
        ASSERT_OK(res.getStatus());
        ids.push_back(res.getValue());
        txn.commit();
    }
    return ids;
}

// Toggling prefetching on a cursor must never change which records it returns, no matter where in
// the scan the toggle happens. Engines without prefetch support treat the setter as a no-op. Each
// test advances the cursor and records in 'consumed' how many records it has read; tearDown()
// checks that the rest of the scan returns exactly the remaining records.
class RecordStorePrefetchTest : public unittest::Test {
protected:
    void setUp() override {
        _harnessHelper = newRecordStoreHarnessHelper();
        _rs = _harnessHelper->newRecordStore(recordStoreOptions());
        _ids = insertRecordsForPrefetchTest(_harnessHelper.get(), _rs.get(), 10);

        _opCtx = _harnessHelper->newOperationContext();
        _cursor = _rs->getCursor(_opCtx.get(), *shard_role_details::getRecoveryUnit(_opCtx.get()));
    }

    void assertRemainingRecords() {
        const std::vector<RecordId> expected(_ids.begin() + _consumed, _ids.end());

        std::vector<RecordId> ids;
        while (auto record = _cursor->next()) {
            ids.push_back(record->id);
        }

        EXPECT_THAT(ids, testing::ContainerEq(expected));
    }

    void tearDown() override {
        _cursor.reset();
        _opCtx.reset();
        _rs.reset();
        _harnessHelper.reset();
    }

    virtual RecordStore::Options recordStoreOptions() const {
        return RecordStore::Options{};
    }

    std::unique_ptr<RecordStoreHarnessHelper> _harnessHelper;
    std::unique_ptr<RecordStore> _rs;
    ServiceContext::UniqueOperationContext _opCtx;
    std::unique_ptr<SeekableRecordCursor> _cursor;
    std::vector<RecordId> _ids;
    size_t _consumed = 0;
};

class CappedRecordStorePrefetchTest : public RecordStorePrefetchTest {
protected:
    RecordStore::Options recordStoreOptions() const override {
        RecordStore::Options options;
        options.isCapped = true;
        return options;
    }
};

TEST_F(RecordStorePrefetchTest, SetPrefetchingEnabledBeforeFirstNextKeepsResults) {
    _cursor->setPrefetchingEnabled(true);
    assertRemainingRecords();
}

TEST_F(RecordStorePrefetchTest, SetPrefetchingEnabledMidScanKeepsResults) {
    for (; _consumed < 3; ++_consumed) {
        ASSERT_EQ(_cursor->next()->id, _ids[_consumed]);
    }
    _cursor->setPrefetchingEnabled(true);
    assertRemainingRecords();
}

TEST_F(RecordStorePrefetchTest, SetPrefetchingEnabledAfterSeekExactKeepsResults) {
    auto record = _cursor->seekExact(_ids[4]);
    ASSERT(record);
    ASSERT_EQ(record->id, _ids[4]);
    _consumed = 5;
    _cursor->setPrefetchingEnabled(true);
    assertRemainingRecords();
}

TEST_F(RecordStorePrefetchTest, SetPrefetchingEnabledOnThenOffMidScanKeepsResults) {
    ASSERT_EQ(_cursor->next()->id, _ids[0]);
    _cursor->setPrefetchingEnabled(true);
    ASSERT_EQ(_cursor->next()->id, _ids[1]);
    _cursor->setPrefetchingEnabled(false);
    _consumed = 2;
    assertRemainingRecords();
}

TEST_F(CappedRecordStorePrefetchTest, SetPrefetchingEnabledMidScanKeepsResults) {
    for (; _consumed < 3; ++_consumed) {
        ASSERT_EQ(_cursor->next()->id, _ids[_consumed]);
    }
    _cursor->setPrefetchingEnabled(true);
    assertRemainingRecords();
}

TEST_F(CappedRecordStorePrefetchTest, SetPrefetchingEnabledAfterSeekExactKeepsResults) {
    auto record = _cursor->seekExact(_ids[4]);
    ASSERT_TRUE(record);
    ASSERT_EQ(record->id, _ids[4]);
    _consumed = 5;
    _cursor->setPrefetchingEnabled(true);
    assertRemainingRecords();
}

}  // namespace
}  // namespace mongo
