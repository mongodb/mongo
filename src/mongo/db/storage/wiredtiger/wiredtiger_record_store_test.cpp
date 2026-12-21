// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/storage/wiredtiger/wiredtiger_record_store.h"

#include "mongo/base/checked_cast.h"
#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/json.h"
#include "mongo/db/admission/write_throttler_admission_context.h"
#include "mongo/db/client.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/kv/kv_engine.h"
#include "mongo/db/storage/record_store_test_harness.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/storage/storage_oplog_manager.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_global_options.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_kv_engine.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_record_store_test_harness.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_recovery_unit.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_util.h"
#include "mongo/stdx/thread.h"
#include "mongo/unittest/barrier.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"

#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <wiredtiger.h>

#include <boost/optional/optional.hpp>
#include <fmt/format.h>

namespace mongo {
namespace {

TEST(WiredTigerRecordStoreTest, GenerateCreateStringEmptyDocument) {
    BSONObj spec = fromjson("{}");
    StatusWith<std::string> result = WiredTigerRecordStore::parseOptionsField(spec);
    ASSERT_OK(result.getStatus());
    ASSERT_EQ(result.getValue(), "");  // "," would also be valid.
}

TEST(WiredTigerRecordStoreTest, GenerateCreateStringUnknownField) {
    BSONObj spec = fromjson("{unknownField: 1}");
    StatusWith<std::string> result = WiredTigerRecordStore::parseOptionsField(spec);
    const Status& status = result.getStatus();
    ASSERT_NOT_OK(status);
    ASSERT_EQUALS(ErrorCodes::InvalidOptions, status);
}

TEST(WiredTigerRecordStoreTest, GenerateCreateStringNonStringConfig) {
    BSONObj spec = fromjson("{configString: 12345}");
    StatusWith<std::string> result = WiredTigerRecordStore::parseOptionsField(spec);
    const Status& status = result.getStatus();
    ASSERT_NOT_OK(status);
    ASSERT_EQUALS(ErrorCodes::TypeMismatch, status);
}

TEST(WiredTigerRecordStoreTest, GenerateCreateStringEmptyConfigString) {
    BSONObj spec = fromjson("{configString: ''}");
    StatusWith<std::string> result = WiredTigerRecordStore::parseOptionsField(spec);
    ASSERT_OK(result.getStatus());
    ASSERT_EQ(result.getValue(), ",");  // "" would also be valid.
}

TEST(WiredTigerRecordStoreTest, GenerateCreateStringInvalidConfigStringOption) {
    BSONObj spec = fromjson("{configString: 'abc=def'}");
    ASSERT_EQ(WiredTigerRecordStore::parseOptionsField(spec), ErrorCodes::BadValue);
}

TEST(WiredTigerRecordStoreTest, GenerateCreateStringValidConfigStringOption) {
    BSONObj spec = fromjson("{configString: 'prefix_compression=true'}");
    ASSERT_EQ(WiredTigerRecordStore::parseOptionsField(spec),
              std::string("prefix_compression=true,"));
}

std::string_view getConfigString(const WiredTigerConfigParser& parser, const char* key) {
    WT_CONFIG_ITEM item;
    ASSERT_EQ(0, parser.get(key, &item));
    return std::string_view(item.str, item.len);
}

TEST(WiredTigerRecordStoreTest, GenerateCreateStringCustomOptionsOverrideDefaults) {
    const auto harnessHelper(newRecordStoreHarnessHelper());

    WiredTigerRecordStore::WiredTigerTableConfig wtTableConfig;
    wtTableConfig.customOptions =
        "memory_page_max=1GB,split_pct=50,leaf_value_max=1MB,"
        "checksum=off,block_compressor=none,prefix_compression=true";

    auto configString =
        WiredTigerRecordStore::generateCreateString("collection-test", wtTableConfig);
    WiredTigerConfigParser parser(configString);
    EXPECT_EQ("1GB", getConfigString(parser, "memory_page_max"));
    EXPECT_EQ("50", getConfigString(parser, "split_pct"));
    EXPECT_EQ("1MB", getConfigString(parser, "leaf_value_max"));
    EXPECT_EQ("off", getConfigString(parser, "checksum"));
    EXPECT_EQ("none", getConfigString(parser, "block_compressor"));
    EXPECT_EQ("true", getConfigString(parser, "prefix_compression"));
}

TEST(WiredTigerRecordStoreTest, GenerateCreateStringLeafPageMaxDefault) {
    const auto harnessHelper(newRecordStoreHarnessHelper());

    WiredTigerRecordStore::WiredTigerTableConfig wtTableConfig;
    EXPECT_EQ(std::string::npos,
              WiredTigerRecordStore::generateCreateString("collection-test", wtTableConfig)
                  .find("leaf_page_max"));

    wtTableConfig.leafPageMax = "16KB";
    const auto configString =
        WiredTigerRecordStore::generateCreateString("collection-test", wtTableConfig);
    WiredTigerConfigParser parser(configString);
    EXPECT_EQ("16KB", getConfigString(parser, "leaf_page_max"));
}

TEST(WiredTigerRecordStoreTest, GenerateCreateStringCustomOptionsOverrideLeafPageMaxDefault) {
    const auto harnessHelper(newRecordStoreHarnessHelper());

    WiredTigerRecordStore::WiredTigerTableConfig wtTableConfig;
    wtTableConfig.leafPageMax = "16KB";
    wtTableConfig.customOptions = "leaf_page_max=128KB";
    const auto configString =
        WiredTigerRecordStore::generateCreateString("collection-test", wtTableConfig);
    WiredTigerConfigParser parser(configString);
    EXPECT_EQ("128KB", getConfigString(parser, "leaf_page_max"));
}

TEST(WiredTigerRecordStoreTest, GenerateCreateStringCustomOptionsOverrideServerParameterOptions) {
    const auto harnessHelper(newRecordStoreHarnessHelper());

    WiredTigerRecordStore::WiredTigerTableConfig wtTableConfig;
    wtTableConfig.serverParameterOptions = "prefix_compression=false";
    wtTableConfig.customOptions = "prefix_compression=true";
    const std::string createString =
        WiredTigerRecordStore::generateCreateString("collection-test", wtTableConfig);
    WiredTigerConfigParser parser(createString);
    EXPECT_EQ("true", getConfigString(parser, "prefix_compression"));
}

TEST(WiredTigerRecordStoreTest, GenerateCreateStringCustomOptionsCannotOverrideInternals) {
    const auto harnessHelper(newRecordStoreHarnessHelper());

    WiredTigerRecordStore::WiredTigerTableConfig wtTableConfig;
    wtTableConfig.keyFormat = KeyFormat::Long;
    wtTableConfig.logEnabled = true;
    wtTableConfig.customOptions =
        "key_format=S,value_format=Q,exclusive=false,app_metadata=(formatVersion=99),"
        "log=(enabled=false),type=lsm";

    const std::string createString =
        WiredTigerRecordStore::generateCreateString("collection-test", wtTableConfig);
    WiredTigerConfigParser parser(createString);
    EXPECT_EQ("q", getConfigString(parser, "key_format"));
    EXPECT_EQ("u", getConfigString(parser, "value_format"));
    EXPECT_EQ("true", getConfigString(parser, "exclusive"));
    EXPECT_EQ("file", getConfigString(parser, "type"));
    EXPECT_EQ("(formatVersion=1)", getConfigString(parser, "app_metadata"));
    const auto loggingEnabled = parser.isTableLoggingEnabled();
    ASSERT(loggingEnabled);
    EXPECT_EQ(true, *loggingEnabled);
}

TEST(WiredTigerRecordStoreTest, ConfigStringValueFormatOverridesUserSuppliedFormat) {
    // The server overrides a user-supplied value_format.
    unittest::ServerParameterGuard disabled{"wiredTigerDisableSecureConfigStringHandling", true};
    const auto harnessHelper(newRecordStoreHarnessHelper());

    // User-supplied 'value_format' must be silently overridden to 'u' by generateCreateString -
    // it must not affect the on-disk format.
    RecordStore::Options options;
    options.storageEngineCollectionOptions =
        BSON(std::string{kWiredTigerEngineName} << BSON("configString" << "value_format=Q"));
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore("a.b", options));

    ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());

    BSONObj doc = BSON("x" << "hello");
    RecordId id;
    {
        StorageWriteTransaction txn(ru);
        StatusWith<RecordId> res =
            rs->insertRecord(opCtx.get(), ru, doc.objdata(), doc.objsize(), Timestamp());
        ASSERT_OK(res.getStatus());
        id = res.getValue();
        txn.commit();
    }

    BSONObj readBack;
    ASSERT_DOES_NOT_THROW(readBack = rs->dataFor(opCtx.get(), ru, id).toBson());
    ASSERT_BSONOBJ_EQ(doc, readBack);
}

TEST(WiredTigerRecordStoreTest, ApproxNumLeafPagesUnavailableUntilTreeSplits) {
    const auto harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());

    // An empty tree has never split a leaf page, so the count is the "unavailable" sentinel.
    ASSERT_EQ(rs->approxNumLeafPages(ru), boost::none);

    // A single small document still fits on one leaf page: the WT counter stays 0 even after a
    // checkpoint reconciles the tree, and 0 is reported as unavailable.
    BSONObj doc = BSON("x" << "hello");
    {
        StorageWriteTransaction txn(ru);
        ASSERT_OK(rs->insertRecord(opCtx.get(), ru, doc.objdata(), doc.objsize(), Timestamp())
                      .getStatus());
        txn.commit();
    }
    harnessHelper->getEngine()->checkpoint();
    ASSERT_EQ(rs->approxNumLeafPages(ru), boost::none);

    // Write well past one 32KB leaf page of data; once a checkpoint reconciles the tree into
    // multiple leaf pages, the count becomes available and positive. Insert one record per
    // transaction and retry on transient rollbacks (e.g. TemporarilyUnavailable under cache
    // pressure on slow machines), which production write paths retry but a test must handle.
    BSONObj bigDoc = BSON("pad" << std::string(10 * 1024, 'x'));
    for (int i = 0; i < 40; ++i) {
        for (int attempt = 0;; ++attempt) {
            try {
                StorageWriteTransaction txn(ru);
                ASSERT_OK(rs->insertRecord(
                                opCtx.get(), ru, bigDoc.objdata(), bigDoc.objsize(), Timestamp())
                              .getStatus());
                txn.commit();
                break;
            } catch (const ExceptionFor<ErrorCodes::TemporarilyUnavailable>&) {
                ASSERT_LT(attempt, 100) << "insert kept rolling back transiently";
            }
        }
    }
    harnessHelper->getEngine()->checkpoint();
    const auto pages = rs->approxNumLeafPages(ru);
    ASSERT_TRUE(pages.has_value());
    ASSERT_GT(*pages, 1);
}

TEST(WiredTigerRecordStoreTest, WriteThrottlerStorageWriteCountedOnInsert) {
    // Each successful record write is counted on WriteThrottlerAdmissionContext when the op was
    // write-throttle admitted. A record store with no indexes writes exactly one key per inserted
    // document.
    const auto harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
    auto& admCtx = WriteThrottlerAdmissionContext::get(opCtx.get());
    admCtx.recordAdmission();

    ASSERT_EQ(admCtx.getStorageWrites(), 0);

    BSONObj doc = BSON("x" << "hello");
    {
        StorageWriteTransaction txn(ru);
        ASSERT_OK(rs->insertRecord(opCtx.get(), ru, doc.objdata(), doc.objsize(), Timestamp())
                      .getStatus());
        txn.commit();
    }
    ASSERT_EQ(admCtx.getStorageWrites(), 1);

    {
        StorageWriteTransaction txn(ru);
        ASSERT_OK(rs->insertRecord(opCtx.get(), ru, doc.objdata(), doc.objsize(), Timestamp())
                      .getStatus());
        txn.commit();
    }
    ASSERT_EQ(admCtx.getStorageWrites(), 2);
}

TEST(WiredTigerRecordStoreTest, WriteThrottlerStorageWriteNotCountedWithoutAdmission) {
    const auto harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
    auto& admCtx = WriteThrottlerAdmissionContext::get(opCtx.get());

    BSONObj doc = BSON("x" << "hello");
    {
        StorageWriteTransaction txn(ru);
        ASSERT_OK(rs->insertRecord(opCtx.get(), ru, doc.objdata(), doc.objsize(), Timestamp())
                      .getStatus());
        txn.commit();
    }
    ASSERT_EQ(admCtx.getStorageWrites(), 0);
}

// A write that WiredTiger rejects with a write-conflict must NOT be counted: it never took effect.
TEST(WiredTigerRecordStoreTest, WriteThrottlerStorageWriteNotCountedOnWriteConflict) {
    const auto harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    RecordId id;
    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
        StorageWriteTransaction txn(ru);
        auto res = rs->insertRecord(opCtx.get(), ru, "a", 2, Timestamp());
        ASSERT_OK(res.getStatus());
        id = res.getValue();
        txn.commit();
    }

    auto client1 = harnessHelper->serviceContext()->getService()->makeClient("c1");
    auto t1 = harnessHelper->newOperationContext(client1.get());
    auto& ru1 = *shard_role_details::getRecoveryUnit(t1.get());
    WriteThrottlerAdmissionContext::get(t1.get()).recordAdmission();

    auto client2 = harnessHelper->serviceContext()->getService()->makeClient("c2");
    auto t2 = harnessHelper->newOperationContext(client2.get());
    auto& ru2 = *shard_role_details::getRecoveryUnit(t2.get());
    WriteThrottlerAdmissionContext::get(t2.get()).recordAdmission();

    auto w1 = std::make_unique<StorageWriteTransaction>(ru1);
    auto w2 = std::make_unique<StorageWriteTransaction>(ru2);

    rs->dataFor(t1.get(), ru1, id);
    rs->dataFor(t2.get(), ru2, id);

    ASSERT_OK(rs->updateRecord(t1.get(), ru1, id, "b", 2));
    ASSERT_EQ(WriteThrottlerAdmissionContext::get(t1.get()).getStorageWrites(), 1);

    ASSERT_THROWS(rs->updateRecord(t2.get(), ru2, id, "c", 2).transitional_ignore(),
                  StorageUnavailableException);
    ASSERT_EQ(WriteThrottlerAdmissionContext::get(t2.get()).getStorageWrites(), 0);

    w2.reset();
    w1->commit();
}

TEST(WiredTigerRecordStoreTest, Isolation1) {
    const auto harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());
    RecordId id1;
    RecordId id2;

    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
        {
            StorageWriteTransaction txn(ru);

            StatusWith<RecordId> res =
                rs->insertRecord(opCtx.get(),
                                 *shard_role_details::getRecoveryUnit(opCtx.get()),
                                 "a",
                                 2,
                                 Timestamp());
            ASSERT_OK(res.getStatus());
            id1 = res.getValue();

            res = rs->insertRecord(opCtx.get(),
                                   *shard_role_details::getRecoveryUnit(opCtx.get()),
                                   "a",
                                   2,
                                   Timestamp());
            ASSERT_OK(res.getStatus());
            id2 = res.getValue();

            txn.commit();
        }
    }

    {
        auto client1 = harnessHelper->serviceContext()->getService()->makeClient("c1");
        auto t1 = harnessHelper->newOperationContext(client1.get());
        auto& ru1 = *shard_role_details::getRecoveryUnit(t1.get());

        auto client2 = harnessHelper->serviceContext()->getService()->makeClient("c2");
        auto t2 = harnessHelper->newOperationContext(client2.get());
        auto& ru2 = *shard_role_details::getRecoveryUnit(t2.get());

        auto w1 = std::make_unique<StorageWriteTransaction>(ru1);
        auto w2 = std::make_unique<StorageWriteTransaction>(ru2);

        rs->dataFor(t1.get(), ru1, id1);
        rs->dataFor(t2.get(), ru2, id1);

        ASSERT_OK(rs->updateRecord(
            t1.get(), *shard_role_details::getRecoveryUnit(t1.get()), id1, "b", 2));
        ASSERT_OK(rs->updateRecord(
            t1.get(), *shard_role_details::getRecoveryUnit(t1.get()), id2, "B", 2));

        try {
            // this should fail
            rs->updateRecord(t2.get(), *shard_role_details::getRecoveryUnit(t2.get()), id1, "c", 2)
                .transitional_ignore();
            ASSERT(0);
        } catch (const StorageUnavailableException&) {
            w2.reset();
            t2.reset();
        }

        w1->commit();  // this should succeed
    }
}

TEST(WiredTigerRecordStoreTest, Isolation2) {
    const auto harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    RecordId id1;
    RecordId id2;

    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
        {
            StorageWriteTransaction txn(ru);

            StatusWith<RecordId> res =
                rs->insertRecord(opCtx.get(),
                                 *shard_role_details::getRecoveryUnit(opCtx.get()),
                                 "a",
                                 2,
                                 Timestamp());
            ASSERT_OK(res.getStatus());
            id1 = res.getValue();

            res = rs->insertRecord(opCtx.get(),
                                   *shard_role_details::getRecoveryUnit(opCtx.get()),
                                   "a",
                                   2,
                                   Timestamp());
            ASSERT_OK(res.getStatus());
            id2 = res.getValue();

            txn.commit();
        }
    }

    {
        auto client1 = harnessHelper->serviceContext()->getService()->makeClient("c1");
        auto t1 = harnessHelper->newOperationContext(client1.get());
        auto& ru1 = *shard_role_details::getRecoveryUnit(t1.get());

        auto client2 = harnessHelper->serviceContext()->getService()->makeClient("c2");
        auto t2 = harnessHelper->newOperationContext(client2.get());
        auto& ru2 = *shard_role_details::getRecoveryUnit(t2.get());

        // ensure we start transactions
        rs->dataFor(t1.get(), ru1, id2);
        rs->dataFor(t2.get(), ru2, id2);

        {
            StorageWriteTransaction w(ru1);
            ASSERT_OK(rs->updateRecord(
                t1.get(), *shard_role_details::getRecoveryUnit(t1.get()), id1, "b", 2));
            w.commit();
        }

        {
            StorageWriteTransaction w(ru2);
            ASSERT_EQUALS(std::string("a"), rs->dataFor(t2.get(), ru2, id1).data());
            try {
                // this should fail as our version of id1 is too old
                rs->updateRecord(
                      t2.get(), *shard_role_details::getRecoveryUnit(t2.get()), id1, "c", 2)
                    .transitional_ignore();
                ASSERT(0);
            } catch (const StorageUnavailableException&) {
            }
        }
    }
}

RecordId oplogOrderInsertOplog(OperationContext* opCtx,
                               KVEngine* engine,
                               RecordStore* rs,
                               int inc) {
    Timestamp opTime = Timestamp(5, inc);
    Status status = engine->oplogDiskLocRegister(
        *shard_role_details::getRecoveryUnit(opCtx), rs, opTime, false);
    ASSERT_OK(status);
    BSONObj obj = BSON("ts" << opTime);
    StatusWith<RecordId> res = rs->insertRecord(
        opCtx, *shard_role_details::getRecoveryUnit(opCtx), obj.objdata(), obj.objsize(), opTime);
    ASSERT_OK(res.getStatus());
    return res.getValue();
}

/**
 * Test that even when the oplog durability loop is paused, we can still advance the commit point as
 * long as the commit for each insert comes before the next insert starts.
 */
TEST(WiredTigerRecordStoreTest, OplogDurableVisibilityInOrder) {
    std::unique_ptr<RecordStoreHarnessHelper> harnessHelper(newRecordStoreHarnessHelper());
    auto rs = &harnessHelper->oplogRecordStore();
    auto engine = static_cast<WiredTigerKVEngine*>(harnessHelper->getEngine());
    engine->getOplogManager()->stop(nullptr);

    auto isOpHidden = [&engine](const RecordId& id) {
        return engine->getOplogManager()->getOplogReadTimestamp() <
            static_cast<std::uint64_t>(id.getLong());
    };

    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
        StorageWriteTransaction txn(ru);
        RecordId id = oplogOrderInsertOplog(opCtx.get(), engine, rs, 1);
        ASSERT(isOpHidden(id));
        txn.commit();
        ASSERT(isOpHidden(id));
    }

    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
        StorageWriteTransaction txn(ru);
        RecordId id = oplogOrderInsertOplog(opCtx.get(), engine, rs, 2);
        ASSERT(isOpHidden(id));
        txn.commit();
        ASSERT(isOpHidden(id));
    }
}

/**
 * Test that Oplog entries inserted while there are hidden entries do not become visible until the
 * op and all earlier ops are durable.
 */
TEST(WiredTigerRecordStoreTest, OplogDurableVisibilityOutOfOrder) {
    std::unique_ptr<RecordStoreHarnessHelper> harnessHelper(newRecordStoreHarnessHelper());
    auto rs = &harnessHelper->oplogRecordStore();
    auto engine = static_cast<WiredTigerKVEngine*>(harnessHelper->getEngine());
    engine->getOplogManager()->stop(nullptr);

    auto isOpHidden = [&engine](const RecordId& id) {
        return engine->getOplogManager()->getOplogReadTimestamp() <
            static_cast<std::uint64_t>(id.getLong());
    };

    ServiceContext::UniqueOperationContext longLivedOp(harnessHelper->newOperationContext());
    auto& longLivedRu = *shard_role_details::getRecoveryUnit(longLivedOp.get());
    StorageWriteTransaction txn(longLivedRu);
    RecordId id1 = oplogOrderInsertOplog(longLivedOp.get(), engine, rs, 1);
    ASSERT(isOpHidden(id1));


    RecordId id2;
    {
        auto innerClient = harnessHelper->serviceContext()->getService()->makeClient("inner");
        ServiceContext::UniqueOperationContext opCtx(
            harnessHelper->newOperationContext(innerClient.get()));
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
        StorageWriteTransaction txn(ru);
        id2 = oplogOrderInsertOplog(opCtx.get(), engine, rs, 2);
        ASSERT(isOpHidden(id2));
        txn.commit();
    }

    ASSERT(isOpHidden(id1));
    ASSERT(isOpHidden(id2));

    txn.commit();

    ASSERT(isOpHidden(id1));
    ASSERT(isOpHidden(id2));

    engine->getOplogManager()->start(longLivedOp.get(), *engine, *rs);
    engine->waitForAllEarlierOplogWritesToBeVisible(longLivedOp.get(), rs);

    ASSERT_FALSE(isOpHidden(id1));
    ASSERT_FALSE(isOpHidden(id2));
}

/**
 * Tests that a forward oplog cursor reading at the kLastApplied read source does not return oplog
 * entries beyond the oplog visibility timestamp, even when lastApplied has advanced past it. This
 * models the SERVER-120205 step-up race: a node stepping up writes a no-op that advances
 * lastApplied directly, before the asynchronous oplog visibility thread catches up. A chained
 * secondary reading from that node at kLastApplied must not observe the no-op past the visibility
 * point.
 */
TEST(WiredTigerRecordStoreTest, OplogReadAtLastAppliedClampsToVisibilityTimestamp) {
    std::unique_ptr<RecordStoreHarnessHelper> harnessHelper(newRecordStoreHarnessHelper());
    auto rs = &harnessHelper->oplogRecordStore();
    auto engine = static_cast<WiredTigerKVEngine*>(harnessHelper->getEngine());
    // Stop the visibility thread so the oplog visibility timestamp can be controlled manually.
    engine->getOplogManager()->stop(nullptr);

    auto insertOplogEntry = [&](int inc) {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
        StorageWriteTransaction txn(ru);
        RecordId id = oplogOrderInsertOplog(opCtx.get(), engine, rs, inc);
        txn.commit();
        return id;
    };

    // Insert three oplog entries at increasing timestamps.
    const RecordId id1 = insertOplogEntry(1);
    const RecordId id2 = insertOplogEntry(2);
    const RecordId id3 = insertOplogEntry(3);

    // Reads the entire oplog forward at the kLastApplied read source. setTimestampReadSource caches
    // lastApplied, so callers must set it (and the oplog visibility timestamp) beforehand.
    auto readForwardAtLastApplied = [&]() {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
        ru.setTimestampReadSource(RecoveryUnit::ReadSource::kLastApplied);
        auto cursor = rs->getCursor(opCtx.get(), ru, /*forward=*/true);
        std::vector<RecordId> seen;
        while (auto record = cursor->next()) {
            seen.push_back(record->id);
        }
        return seen;
    };

    // Visibility lags lastApplied: the third entry is applied (lastApplied = id3's timestamp) but
    // not yet visible (visibility = id2's timestamp). The oplog read must be clamped to the
    // visibility point and stop before id3. Without the fix it would return id3, exposing an entry
    // past oplog visibility.
    engine->getOplogManager()->setOplogReadTimestamp(
        Timestamp(static_cast<unsigned long long>(id2.getLong())));
    engine->getSnapshotManager()->setLastApplied(
        Timestamp(static_cast<unsigned long long>(id3.getLong())));
    ASSERT_EQ(readForwardAtLastApplied(), (std::vector<RecordId>{id1, id2}));

    // Once visibility advances to include id3, the same read returns all three entries, confirming
    // the clamp is inert when visibility is at or ahead of lastApplied.
    engine->getOplogManager()->setOplogReadTimestamp(
        Timestamp(static_cast<unsigned long long>(id3.getLong())));
    engine->getSnapshotManager()->setLastApplied(
        Timestamp(static_cast<unsigned long long>(id3.getLong())));
    ASSERT_EQ(readForwardAtLastApplied(), (std::vector<RecordId>{id1, id2, id3}));

    // The read remains bounded by lastApplied when lastApplied is behind visibility, so the added
    // visibility bound does not regress the existing lastApplied clamp.
    engine->getOplogManager()->setOplogReadTimestamp(
        Timestamp(static_cast<unsigned long long>(id3.getLong())));
    engine->getSnapshotManager()->setLastApplied(
        Timestamp(static_cast<unsigned long long>(id2.getLong())));
    ASSERT_EQ(readForwardAtLastApplied(), (std::vector<RecordId>{id1, id2}));
}

TEST(WiredTigerRecordStoreTest, AppendCustomStatsMetadata) {
    std::unique_ptr<RecordStoreHarnessHelper> harnessHelper = newRecordStoreHarnessHelper();
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore("a.b"));

    ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
    BSONObjBuilder builder;
    rs->appendAllCustomStats(ru, &builder, 1.0);
    BSONObj customStats = builder.obj();

    BSONElement wiredTigerElement = customStats.getField(kWiredTigerEngineName);
    ASSERT_TRUE(wiredTigerElement.isABSONObj());
    BSONObj wiredTiger = wiredTigerElement.Obj();

    BSONElement metadataElement = wiredTiger.getField("metadata");
    ASSERT_TRUE(metadataElement.isABSONObj());
    BSONObj metadata = metadataElement.Obj();

    BSONElement versionElement = metadata.getField("formatVersion");
    ASSERT_TRUE(versionElement.isNumber());

    BSONElement creationStringElement = wiredTiger.getField("creationString");
    ASSERT_EQUALS(creationStringElement.type(), BSONType::string);
}

TEST(WiredTigerRecordStoreTest, AppendCustomNumericStats) {
    std::unique_ptr<RecordStoreHarnessHelper> harnessHelper = newRecordStoreHarnessHelper();
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore("a.c"));

    ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());
    BSONObjBuilder builder;
    rs->appendNumericCustomStats(ru, &builder, 1.0);
    BSONObj customStats = builder.obj();

    BSONElement wiredTigerElement = customStats.getField(kWiredTigerEngineName);
    ASSERT_TRUE(wiredTigerElement.isABSONObj());
    BSONObj wiredTiger = wiredTigerElement.Obj();

    ASSERT_FALSE(wiredTiger.hasField("metadata"));
    ASSERT_FALSE(wiredTiger.hasField("creationString"));

    BSONElement cacheElement = wiredTiger.getField("cache");
    ASSERT_TRUE(cacheElement.isABSONObj());
    BSONObj cache = cacheElement.Obj();

    BSONElement bytesElement = cache.getField("bytes currently in the cache");
    ASSERT_TRUE(bytesElement.isNumber());
}

void testTruncateRange(KeyFormat keyFormat,
                       int64_t numRecordsToInsert,
                       boost::optional<int64_t> deletionPosBegin,
                       int64_t deletionPosEnd) {
    auto harnessHelper = newRecordStoreHarnessHelper(RecordStoreHarnessHelper::Options::Standalone);
    RecordStore::Options rsOptions;
    if (keyFormat == KeyFormat::String) {
        rsOptions = harnessHelper->clusteredRecordStoreOptions();
    }
    auto rs = harnessHelper->newRecordStore(rsOptions);
    auto wtRS = checked_cast<WiredTigerRecordStore*>(rs.get());

    auto opCtx = harnessHelper->newOperationContext();
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());

    std::vector<RecordId> recordIds;
    for (int64_t i = 0; i < numRecordsToInsert; i++) {
        recordIds.push_back(keyFormat == KeyFormat::Long
                                ? RecordId(i + 1)
                                : RecordId(std::string_view{fmt::format("key{:03}", i)}));
    }

    const auto data = "data"sv;
    const auto sizePerRecord = static_cast<int64_t>(data.size());
    {
        StorageWriteTransaction txn(ru);
        for (const auto& rid : recordIds) {
            ASSERT_OK(
                rs->insertRecord(opCtx.get(), ru, rid, data.data(), data.size(), Timestamp()));
        }
        txn.commit();
    }

    const int64_t first = deletionPosBegin.value_or(0);
    const int64_t numRecordsDeleted = deletionPosEnd - first + 1;
    {
        StorageWriteTransaction txn(ru);
        ASSERT_OK(wtRS->rangeTruncate(opCtx.get(),
                                      ru,
                                      deletionPosBegin ? recordIds[*deletionPosBegin] : RecordId(),
                                      recordIds[deletionPosEnd],
                                      -(sizePerRecord * numRecordsDeleted),
                                      -numRecordsDeleted));

        ASSERT_EQ(wtRS->approximateDataSize(),
                  sizePerRecord * (numRecordsToInsert - numRecordsDeleted));
        ASSERT_EQ(wtRS->approximateNumRecords(), numRecordsToInsert - numRecordsDeleted);

        txn.commit();
    }

    auto expectedRemainingRecordIds = recordIds;
    expectedRemainingRecordIds.erase(expectedRemainingRecordIds.begin() + first,
                                     expectedRemainingRecordIds.begin() + deletionPosEnd + 1);

    std::vector<RecordId> actualRemainingRecordIds;
    auto cursor = wtRS->getCursor(opCtx.get(), ru, true);
    while (auto record = cursor->next()) {
        actualRemainingRecordIds.push_back(record->id);
    }
    ASSERT_EQ(expectedRemainingRecordIds, actualRemainingRecordIds);
}
TEST(WiredTigerRecordStoreTest, RangeTruncateTest) {
    testTruncateRange(KeyFormat::Long, 100, 3, 50);
}
TEST(WiredTigerRecordStoreTest, RangeTruncateSameValueTest) {
    testTruncateRange(KeyFormat::Long, 100, 3, 3);
}
DEATH_TEST(WiredTigerRecordStoreTestDeathTest,
           RangeTruncateIncorrectOrderTest,
           "Start position cannot be after end position") {
    testTruncateRange(KeyFormat::Long, 100, 4, 3);
}
TEST(WiredTigerRecordStoreTest, RangeTruncateUnboundedStartLong) {
    testTruncateRange(KeyFormat::Long, 20, boost::none, 7);
}
TEST(WiredTigerRecordStoreTest, RangeTruncateBothBoundsString) {
    testTruncateRange(KeyFormat::String, 20, 3, 12);
}
TEST(WiredTigerRecordStoreTest, RangeTruncateUnboundedStartString) {
    testTruncateRange(KeyFormat::String, 20, boost::none, 7);
}

TEST(WiredTigerRecordStoreTest, GetLatestOplogTest) {
    std::unique_ptr<RecordStoreHarnessHelper> harnessHelper(newRecordStoreHarnessHelper());
    auto rs = &harnessHelper->oplogRecordStore();
    auto engine = harnessHelper->getEngine();

    auto wtRS = checked_cast<WiredTigerRecordStore::Oplog*>(rs);

    // 1) Initialize the top of oplog to "1".
    ServiceContext::UniqueOperationContext op1(harnessHelper->newOperationContext());
    auto& ru1 = *shard_role_details::getRecoveryUnit(op1.get());

    Timestamp tsOne = [&] {
        StorageWriteTransaction op1Txn(ru1);
        Timestamp tsOne = Timestamp(static_cast<unsigned long long>(
            oplogOrderInsertOplog(op1.get(), engine, rs, 1).getLong()));
        op1Txn.commit();
        return tsOne;
    }();
    // Asserting on a recovery unit without a snapshot.
    ASSERT_EQ(tsOne, wtRS->getLatestTimestamp(ru1));

    // 2) Open a hole at time "2".
    boost::optional<StorageWriteTransaction> op1txn(ru1);
    // Don't save the return value because the compiler complains about unused variables.
    oplogOrderInsertOplog(op1.get(), engine, rs, 2);

    // Store the client with an uncommitted transaction. Create a new, concurrent client.
    auto client1 = Client::releaseCurrent();
    Client::initThread("client2", getGlobalServiceContext()->getService());

    ServiceContext::UniqueOperationContext op2(harnessHelper->newOperationContext());
    auto& ru2 = *shard_role_details::getRecoveryUnit(op2.get());
    // Should not see uncommitted write from op1.
    ASSERT_EQ(tsOne, wtRS->getLatestTimestamp(ru2));

    Timestamp tsThree = [&] {
        StorageWriteTransaction op2Txn(ru2);
        Timestamp tsThree = Timestamp(static_cast<unsigned long long>(
            oplogOrderInsertOplog(op2.get(), engine, rs, 3).getLong()));
        op2Txn.commit();
        return tsThree;
    }();
    // After committing, three is the top of oplog.
    ASSERT_EQ(tsThree, wtRS->getLatestTimestamp(ru2));

    // Switch to client 1.
    op2.reset();
    auto client2 = Client::releaseCurrent();
    Client::setCurrent(std::move(client1));

    op1txn->commit();
    // Committing the write at timestamp "2" does not change the top of oplog result. A new query
    // with client 1 will see timestamp "3".
    ASSERT_EQ(tsThree, wtRS->getLatestTimestamp(ru1));
}

TEST(WiredTigerRecordStoreTest, CachedEarliestOplogTimestamp) {
    std::unique_ptr<RecordStoreHarnessHelper> harnessHelper(newRecordStoreHarnessHelper());
    auto rs = &harnessHelper->oplogRecordStore();
    auto engine = harnessHelper->getEngine();

    auto wtRS = checked_cast<WiredTigerRecordStore::Oplog*>(rs);

    ServiceContext::UniqueOperationContext op(harnessHelper->newOperationContext());
    auto& ru = *shard_role_details::getRecoveryUnit(op.get());

    // An aborted insert does not seed the cache.
    {
        StorageWriteTransaction txn(ru);
        oplogOrderInsertOplog(op.get(), engine, rs, 1);
        txn.abort();
    }
    ASSERT_TRUE(wtRS->getCachedEarliestTimestamp().isNull());

    // Commits out of order: the later record commits first and seeds the cache, then the earlier
    // record commits and lowers it.
    RecordId rid2, rid3;
    Timestamp ts2, ts3;
    {
        boost::optional<StorageWriteTransaction> txnA(ru);
        rid2 = oplogOrderInsertOplog(op.get(), engine, rs, 2);
        ts2 = Timestamp(static_cast<unsigned long long>(rid2.getLong()));
        {
            auto innerClient = harnessHelper->serviceContext()->getService()->makeClient("inner");
            ServiceContext::UniqueOperationContext opB(
                harnessHelper->newOperationContext(innerClient.get()));
            auto& ruB = *shard_role_details::getRecoveryUnit(opB.get());
            StorageWriteTransaction txnB(ruB);
            rid3 = oplogOrderInsertOplog(opB.get(), engine, rs, 3);
            ts3 = Timestamp(static_cast<unsigned long long>(rid3.getLong()));
            txnB.commit();
        }
        ASSERT_EQ(ts3, wtRS->getCachedEarliestTimestamp());
        txnA->commit();
    }
    ASSERT_EQ(ts2, wtRS->getCachedEarliestTimestamp());

    // A later in-order insert does not move the cache.
    Timestamp ts4;
    {
        StorageWriteTransaction txn(ru);
        auto rid4 = oplogOrderInsertOplog(op.get(), engine, rs, 4);
        ts4 = Timestamp(static_cast<unsigned long long>(rid4.getLong()));
        txn.commit();
    }
    ASSERT_EQ(ts2, wtRS->getCachedEarliestTimestamp());

    auto swTs = wtRS->getEarliestTimestamp(ru);
    ASSERT_OK(swTs);
    ASSERT_EQ(ts2, swTs.getValue());
    ASSERT_EQ(ts2, wtRS->getCachedEarliestTimestamp());

    // Committed truncation updates the cache.
    {
        StorageWriteTransaction txn(ru);
        ASSERT_OK(wtRS->rangeTruncate(op.get(), ru, RecordId(), rid2, 0, -1));
        txn.commit();
    }
    ASSERT_EQ(ts3, wtRS->getCachedEarliestTimestamp());

    // Rolled-back truncation does not change the cache.
    {
        StorageWriteTransaction txn(ru);
        ASSERT_OK(wtRS->rangeTruncate(op.get(), ru, RecordId(), rid3, 0, -1));
        txn.abort();
    }
    ASSERT_EQ(ts3, wtRS->getCachedEarliestTimestamp());

    // Truncation applied while replaying another node's writes (e.g. on standby) must update the
    // cache.
    {
        repl::UnreplicatedWritesBlock writesNotReplicated(op.get());
        StorageWriteTransaction txn(ru);
        ASSERT_OK(wtRS->rangeTruncate(op.get(), ru, RecordId(), rid3, 0, -1));
        txn.commit();
    }
    ASSERT_EQ(ts4, wtRS->getCachedEarliestTimestamp());

    // A full truncation clears the cache on commit. The next insert seeds it again.
    {
        StorageWriteTransaction txn(ru);
        oplogOrderInsertOplog(op.get(), engine, rs, 5);
        txn.commit();
    }
    ASSERT_EQ(ts4, wtRS->getCachedEarliestTimestamp());
    {
        StorageWriteTransaction txn(ru);
        ASSERT_OK(wtRS->truncate(op.get(), ru));
        txn.abort();
    }
    ASSERT_EQ(ts4, wtRS->getCachedEarliestTimestamp());
    {
        StorageWriteTransaction txn(ru);
        ASSERT_OK(wtRS->truncate(op.get(), ru));
        txn.commit();
    }
    ASSERT_TRUE(wtRS->getCachedEarliestTimestamp().isNull());

    RecordId rid6, rid7;
    Timestamp ts6, ts7;
    {
        StorageWriteTransaction txn(ru);
        rid6 = oplogOrderInsertOplog(op.get(), engine, rs, 6);
        ts6 = Timestamp(static_cast<unsigned long long>(rid6.getLong()));
        txn.commit();
    }
    ASSERT_EQ(ts6, wtRS->getCachedEarliestTimestamp());
    {
        StorageWriteTransaction txn(ru);
        rid7 = oplogOrderInsertOplog(op.get(), engine, rs, 7);
        ts7 = Timestamp(static_cast<unsigned long long>(rid7.getLong()));
        txn.commit();
    }
    ASSERT_EQ(ts6, wtRS->getCachedEarliestTimestamp());

    // A reader holding an older snapshot does not move the cache.
    {
        auto rawCursor = wtRS->getRawCursor(op.get(), ru, true);
        ASSERT_TRUE(rawCursor->next().has_value());
    }
    auto clientB = harnessHelper->serviceContext()->getService()->makeClient("truncate-client");
    auto opB = harnessHelper->newOperationContext(clientB.get());
    auto& ruB = *shard_role_details::getRecoveryUnit(opB.get());
    {
        StorageWriteTransaction txnB(ruB);
        ASSERT_OK(wtRS->rangeTruncate(opB.get(), ruB, RecordId(), rid6, 0, -1));
        txnB.commit();
    }
    ASSERT_EQ(ts7, wtRS->getCachedEarliestTimestamp());
    auto swStale = wtRS->getEarliestTimestamp(ru);
    ASSERT_OK(swStale);
    ASSERT_EQ(ts6, swStale.getValue());
    ASSERT_EQ(ts7, wtRS->getCachedEarliestTimestamp());

    // Two range truncations in one transaction advance the cache past both ranges.
    RecordId rid8, rid9;
    Timestamp ts8, ts9;
    {
        StorageWriteTransaction txn(ru);
        rid8 = oplogOrderInsertOplog(op.get(), engine, rs, 8);
        ts8 = Timestamp(static_cast<unsigned long long>(rid8.getLong()));
        txn.commit();
    }
    {
        StorageWriteTransaction txn(ru);
        rid9 = oplogOrderInsertOplog(op.get(), engine, rs, 9);
        ts9 = Timestamp(static_cast<unsigned long long>(rid9.getLong()));
        txn.commit();
    }
    ASSERT_EQ(ts7, wtRS->getCachedEarliestTimestamp());
    {
        StorageWriteTransaction txn(ru);
        ASSERT_OK(wtRS->rangeTruncate(op.get(), ru, RecordId(), rid7, 0, -1));
        ASSERT_OK(wtRS->rangeTruncate(op.get(), ru, RecordId(), rid8, 0, -1));
        txn.commit();
    }
    ASSERT_EQ(ts9, wtRS->getCachedEarliestTimestamp());

    // A full truncation and an insert in one transaction leave the cache at the insert.
    Timestamp ts10;
    {
        StorageWriteTransaction txn(ru);
        ASSERT_OK(wtRS->truncate(op.get(), ru));
        auto rid10 = oplogOrderInsertOplog(op.get(), engine, rs, 10);
        ts10 = Timestamp(static_cast<unsigned long long>(rid10.getLong()));
        txn.commit();
    }
    ASSERT_EQ(ts10, wtRS->getCachedEarliestTimestamp());

    // An insert followed by a full truncation in one transaction does not seed the cache.
    {
        StorageWriteTransaction txn(ru);
        ASSERT_OK(wtRS->truncate(op.get(), ru));
        txn.commit();
    }
    ASSERT_TRUE(wtRS->getCachedEarliestTimestamp().isNull());
    {
        StorageWriteTransaction txn(ru);
        oplogOrderInsertOplog(op.get(), engine, rs, 11);
        ASSERT_OK(wtRS->truncate(op.get(), ru));
        txn.commit();
    }
    ASSERT_TRUE(wtRS->getCachedEarliestTimestamp().isNull());
    {
        StorageWriteTransaction txn(ru);
        auto rid12 = oplogOrderInsertOplog(op.get(), engine, rs, 12);
        auto ts12 = Timestamp(static_cast<unsigned long long>(rid12.getLong()));
        txn.commit();
        ASSERT_EQ(ts12, wtRS->getCachedEarliestTimestamp());
    }
}

TEST(WiredTigerRecordStoreTest, CachedEarliestOplogTimestampNeverMovesBackward) {
    // A caller reading through a snapshot that predates a truncation sees the oplog as it was, and
    // its read returns a timestamp that is no longer the front. The cache must refuse that value.
    std::unique_ptr<RecordStoreHarnessHelper> harnessHelper(newRecordStoreHarnessHelper());
    auto rs = &harnessHelper->oplogRecordStore();
    auto engine = harnessHelper->getEngine();

    auto wtRS = checked_cast<WiredTigerRecordStore::Oplog*>(rs);

    ServiceContext::UniqueOperationContext opA(harnessHelper->newOperationContext());
    auto& ruA = *shard_role_details::getRecoveryUnit(opA.get());

    RecordId rid1;
    Timestamp ts1 = [&] {
        StorageWriteTransaction txn(ruA);
        rid1 = oplogOrderInsertOplog(opA.get(), engine, rs, 1);
        Timestamp ts(static_cast<unsigned long long>(rid1.getLong()));
        txn.commit();
        return ts;
    }();
    Timestamp ts2 = [&] {
        StorageWriteTransaction txn(ruA);
        auto rid2 = oplogOrderInsertOplog(opA.get(), engine, rs, 2);
        Timestamp ts(static_cast<unsigned long long>(rid2.getLong()));
        txn.commit();
        return ts;
    }();

    // Hold a read snapshot on this operation context that predates the truncate below.
    {
        auto rawCursor = wtRS->getRawCursor(opA.get(), ruA, true);
        ASSERT_TRUE(rawCursor->next().has_value());
    }

    // A second client truncates records the held snapshot can still see.
    auto clientB = harnessHelper->serviceContext()->getService()->makeClient("truncate-client");
    auto opB = harnessHelper->newOperationContext(clientB.get());
    auto& ruB = *shard_role_details::getRecoveryUnit(opB.get());
    {
        StorageWriteTransaction txn(ruB);
        ASSERT_OK(wtRS->rangeTruncate(opB.get(), ruB, RecordId(), rid1, 0, -1));
        txn.commit();
    }
    ASSERT_EQ(ts2, wtRS->getCachedEarliestTimestamp());

    // The stale reader still sees the old front through its snapshot, but the cache must keep the
    // newer value.
    auto swStale = wtRS->getEarliestTimestamp(ruA);
    ASSERT_OK(swStale);
    ASSERT_EQ(swStale.getValue(), ts1);
    ASSERT_EQ(wtRS->getCachedEarliestTimestamp(), ts2);
}

TEST(WiredTigerRecordStoreTest, CachedEarliestOplogTimestampRefreshUsesABoundedCursor) {
    // The cache refresh must read starting just past the removed range instead of from the very
    // beginning of the table, so that its cost does not grow with the number of pages earlier
    // truncates deleted but have not yet reclaimed.
    std::unique_ptr<RecordStoreHarnessHelper> harnessHelper(newRecordStoreHarnessHelper());
    auto rs = &harnessHelper->oplogRecordStore();
    auto engine = harnessHelper->getEngine();

    auto wtRS = checked_cast<WiredTigerRecordStore::Oplog*>(rs);

    ServiceContext::UniqueOperationContext op(harnessHelper->newOperationContext());
    auto& ru = *shard_role_details::getRecoveryUnit(op.get());
    auto wtRu = WiredTigerRecoveryUnit::get(&ru);

    const int kNumRecords = 200;
    RecordId lastTruncated;
    for (int i = 1; i <= kNumRecords; i++) {
        StorageWriteTransaction txn(ru);
        lastTruncated = oplogOrderInsertOplog(op.get(), engine, rs, i);
        txn.commit();
    }
    {
        // The truncate range must leave at least one record behind.
        StorageWriteTransaction txn(ru);
        oplogOrderInsertOplog(op.get(), engine, rs, kNumRecords + 1);
        txn.commit();
    }

    const std::string statsUri = "statistics:" + wtRS->getURI();
    auto readStat = [&](int key) {
        auto sw = WiredTigerUtil::getStatisticsValue(
            *wtRu->getSessionNoTxn(), statsUri, "statistics=(fast)", key);
        ASSERT_OK(sw);
        return sw.getValue();
    };

    auto boundedNextsBefore = readStat(WT_STAT_DSRC_CURSOR_BOUNDS_NEXT_UNPOSITIONED);
    auto skipsBefore = readStat(WT_STAT_DSRC_CURSOR_NEXT_SKIP_TOTAL);
    {
        StorageWriteTransaction txn(ru);
        ASSERT_OK(wtRS->rangeTruncate(op.get(), ru, RecordId(), lastTruncated, 0, -kNumRecords));
        txn.commit();
    }
    auto boundedNexts = readStat(WT_STAT_DSRC_CURSOR_BOUNDS_NEXT_UNPOSITIONED) - boundedNextsBefore;
    auto skips = readStat(WT_STAT_DSRC_CURSOR_NEXT_SKIP_TOTAL) - skipsBefore;

    // The refresh must not have stepped over any of the records the truncate just removed.
    ASSERT_EQ(skips, 0);
    // Exactly one read that started from the removed range's end.
    ASSERT_EQ(boundedNexts, 1);
}

TEST(WiredTigerRecordStoreTest, CursorInActiveTxnAfterNext) {
    std::unique_ptr<RecordStoreHarnessHelper> harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    RecordId rid1;
    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());

        StorageWriteTransaction txn(ru);
        StatusWith<RecordId> res = rs->insertRecord(
            opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), "a", 2, Timestamp());
        ASSERT_OK(res.getStatus());
        rid1 = res.getValue();

        res = rs->insertRecord(
            opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), "b", 2, Timestamp());
        ASSERT_OK(res.getStatus());

        txn.commit();
    }

    // Cursors should always ensure they are in an active transaction when next() is called.
    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());

        auto& ru = *WiredTigerRecoveryUnit::get(shard_role_details::getRecoveryUnit(opCtx.get()));

        auto cursor = rs->getCursor(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()));
        ASSERT(cursor->next());
        ASSERT_TRUE(ru.isActive());

        // Committing a StorageWriteTransaction will end the current transaction.
        StorageWriteTransaction txn(ru);
        ASSERT_TRUE(ru.isActive());
        txn.commit();
        ASSERT_FALSE(ru.isActive());

        // If a cursor is used after a WUOW commits, it should implicitly start a new transaction.
        ASSERT(cursor->next());
        ASSERT_TRUE(ru.isActive());
    }
}

TEST(WiredTigerRecordStoreTest, CursorInActiveTxnAfterSeek) {
    std::unique_ptr<RecordStoreHarnessHelper> harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    RecordId rid1;
    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());

        StorageWriteTransaction txn(ru);
        StatusWith<RecordId> res = rs->insertRecord(
            opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), "a", 2, Timestamp());
        ASSERT_OK(res.getStatus());
        rid1 = res.getValue();

        res = rs->insertRecord(
            opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), "b", 2, Timestamp());
        ASSERT_OK(res.getStatus());

        txn.commit();
    }

    // Cursors should always ensure they are in an active transaction when seekExact() or seek() is
    // called.
    {
        ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());

        auto& ru = *WiredTigerRecoveryUnit::get(shard_role_details::getRecoveryUnit(opCtx.get()));

        auto cursor = rs->getCursor(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()));
        ASSERT(cursor->seekExact(rid1));
        ASSERT_TRUE(ru.isActive());

        // Committing a StorageWriteTransaction will end the current transaction.
        StorageWriteTransaction txn(ru);
        ASSERT_TRUE(ru.isActive());
        txn.commit();
        ASSERT_FALSE(ru.isActive());

        // If a cursor is used after a WUOW commits, it should implicitly start a new transaction.
        ASSERT(cursor->seekExact(rid1));
        ASSERT_TRUE(ru.isActive());

        // End the transaction and test seek()
        {
            StorageWriteTransaction txn(ru);
            txn.commit();
        }
        ASSERT_FALSE(ru.isActive());
        ASSERT(cursor->seek(rid1, SeekableRecordCursor::BoundInclusion::kInclude));
        ASSERT_TRUE(ru.isActive());
    }
}

class WiredTigerRecordStoreBatchDiscardTest : public unittest::Test {
protected:
    static constexpr size_t kMaxBatch = 64;
    const RecordId kInsertedRid{15};

    std::unique_ptr<RecordStoreHarnessHelper> _harnessHelper{newRecordStoreHarnessHelper()};
    std::unique_ptr<RecordStore> _rs{_harnessHelper->newRecordStore()};
    ServiceContext::UniqueOperationContext _opCtx{_harnessHelper->newOperationContext()};
    RecoveryUnit& _ru{*shard_role_details::getRecoveryUnit(_opCtx.get())};

    std::deque<RecordId> _rids;
    std::unique_ptr<SeekableRecordCursor> _cursor;

    void setUp() override {
        for (int i = 10; i <= 100; i += 10) {
            _rids.emplace_back(i);
        }
        StorageWriteTransaction txn(_ru);
        for (const auto& rid : _rids) {
            ASSERT_OK(_rs->insertRecord(_opCtx.get(), _ru, rid, "a", 2, Timestamp()));
        }
        txn.commit();

        // Position cursor at the first inserted row
        _cursor = _rs->getCursor(_opCtx.get(), _ru);
        EXPECT_EQ(assertNext().id, _rids[0]);
        _rids.pop_front();

        // Insert a record immediately after the cursor's position from a separate client which
        // isn't contained in the buffered batch
        {
            auto client = _harnessHelper->serviceContext()->getService()->makeClient("writer");
            auto writerOpCtx = _harnessHelper->newOperationContext(client.get());
            auto& writerRu = *shard_role_details::getRecoveryUnit(writerOpCtx.get());
            StorageWriteTransaction txn(writerRu);
            ASSERT_OK(
                _rs->insertRecord(writerOpCtx.get(), writerRu, kInsertedRid, "b", 2, Timestamp()));
            txn.commit();
        }
    }

    Record assertNext(size_t maxBatch = kMaxBatch) {
        auto record = _cursor->next(maxBatch);
        ASSERT_TRUE(record);
        return *record;
    }
};

TEST_F(WiredTigerRecordStoreBatchDiscardTest, AbandonSnapshotAbort) {
    _ru.setAbandonSnapshotMode(RecoveryUnit::AbandonSnapshotMode::kAbort);
    _ru.abandonSnapshot();

    // Should discard the existing batch and fetch a new one in the new snapshot, making the new row
    // appear in the results
    EXPECT_EQ(assertNext().id, kInsertedRid);
    for (const auto& id : _rids)
        EXPECT_EQ(assertNext().id, id);
    ASSERT_FALSE(_cursor->next(kMaxBatch));
}

TEST_F(WiredTigerRecordStoreBatchDiscardTest, AbandonSnapshotCommit) {
    _ru.setAbandonSnapshotMode(RecoveryUnit::AbandonSnapshotMode::kCommit);
    _ru.abandonSnapshot();
    _ru.setAbandonSnapshotMode(RecoveryUnit::AbandonSnapshotMode::kAbort);

    // Should discard the existing batch and fetch a new one in the new snapshot, making the new row
    // appear in the results
    EXPECT_EQ(assertNext().id, kInsertedRid);
    for (const auto& id : _rids)
        EXPECT_EQ(assertNext().id, id);
    ASSERT_FALSE(_cursor->next(kMaxBatch));
}

TEST_F(WiredTigerRecordStoreBatchDiscardTest, CommitWriteTransaction) {
    StorageWriteTransaction txn(_ru);
    txn.commit();

    // Should discard the existing batch and fetch a new one in the new snapshot, making the new row
    // appear in the results
    EXPECT_EQ(assertNext().id, kInsertedRid);
    for (const auto& id : _rids)
        EXPECT_EQ(assertNext().id, id);
    ASSERT_FALSE(_cursor->next(kMaxBatch));
}

TEST_F(WiredTigerRecordStoreBatchDiscardTest, MaxBatchSizeZero) {
    // maxBatch=0 should discard the buffered batch and refetch, but it still doesn't see the
    // inserted row because it wasn't present in the snapshot
    for (const auto& id : _rids)
        EXPECT_EQ(assertNext(0).id, id);
    ASSERT_FALSE(_cursor->next(0));
}

TEST(WiredTigerRecordStoreTest, CreateOnExistingIdentFails) {
    const std::unique_ptr<RecordStoreHarnessHelper> harnessHelper(newRecordStoreHarnessHelper());
    const ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
    Lock::GlobalLock globalLock(opCtx.get(), MODE_X);

    const std::string ns = "testRecordStore";
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest(ns);
    const std::string uri = std::string(WiredTigerUtil::kTableUriPrefix) + ns;
    bool isReplSet = false;
    bool shouldRecoverFromOplogAsStandalone =
        repl::ReplSettings::shouldRecoverFromOplogAsStandalone();
    WiredTigerRecordStore::WiredTigerTableConfig wtTableConfig;
    auto& provider = rss::ReplicatedStorageService::get(opCtx.get()).getPersistenceProvider();
    wtTableConfig.logEnabled = WiredTigerUtil::useTableLogging(
        provider, nss, isReplSet, shouldRecoverFromOplogAsStandalone);
    const std::string config = WiredTigerRecordStore::generateCreateString(
        NamespaceStringUtil::serializeForCatalog(nss), wtTableConfig);
    {
        WriteUnitOfWork uow(opCtx.get());
        WiredTigerRecoveryUnit* ru =
            checked_cast<WiredTigerRecoveryUnit*>(shard_role_details::getRecoveryUnit(opCtx.get()));
        WiredTigerSession* s = ru->getSession();
        invariantWTOK(s->create(uri.c_str(), config.c_str()), *s);
        uow.commit();
    }

    {
        WriteUnitOfWork uow(opCtx.get());
        WiredTigerRecoveryUnit* ru =
            checked_cast<WiredTigerRecoveryUnit*>(shard_role_details::getRecoveryUnit(opCtx.get()));
        WiredTigerSession* s = ru->getSession();
        const auto ret = s->create(uri.c_str(), config.c_str());
        ASSERT_EQ(EEXIST, ret);
        const auto status = wtRCToStatus(ret, *s);
        ASSERT_NOT_OK(status);
        uow.commit();
    }
}

// Verify clustered record stores.
// This test case complements StorageEngineTest:TemporaryRecordStoreClustered which verifies
// clustered temporary record stores.
TEST(WiredTigerRecordStoreTest, ClusteredRecordStore) {
    const std::unique_ptr<RecordStoreHarnessHelper> harnessHelper(newRecordStoreHarnessHelper());
    const ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
    auto& ru = *shard_role_details::getRecoveryUnit(opCtx.get());

    const std::string ns = "testRecordStore";
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest(ns);
    const std::string uri = std::string(WiredTigerUtil::kTableUriPrefix) + ns;
    WiredTigerRecordStore::WiredTigerTableConfig wtTableConfig;
    wtTableConfig.keyFormat = KeyFormat::String;
    wtTableConfig.blockCompressor = wiredTigerGlobalOptions.collectionBlockCompressor;
    bool isReplSet = false;
    bool shouldRecoverFromOplogAsStandalone = false;
    auto& provider = rss::ReplicatedStorageService::get(opCtx.get()).getPersistenceProvider();
    wtTableConfig.logEnabled = WiredTigerUtil::useTableLogging(
        provider, nss, isReplSet, shouldRecoverFromOplogAsStandalone);
    const std::string config = WiredTigerRecordStore::generateCreateString(
        NamespaceStringUtil::serializeForCatalog(nss), wtTableConfig);
    {
        StorageWriteTransaction txn(ru);
        WiredTigerRecoveryUnit* ru =
            checked_cast<WiredTigerRecoveryUnit*>(shard_role_details::getRecoveryUnit(opCtx.get()));
        WiredTigerSession* s = ru->getSession();
        invariantWTOK(s->create(uri.c_str(), config.c_str()), *s);
        txn.commit();
    }

    WiredTigerRecordStore::Params params;
    params.uuid = boost::none;
    params.ident = ns;
    params.engineName = std::string{kWiredTigerEngineName};
    params.keyFormat = KeyFormat::String;
    params.overwrite = false;
    params.isLogged = WiredTigerUtil::useTableLogging(
        provider, nss, isReplSet, shouldRecoverFromOplogAsStandalone);
    params.forceUpdateWithFullDocument = false;
    params.inMemory = false;
    params.tracksSizeAdjustments = true;

    const auto wtKvEngine = static_cast<WiredTigerKVEngine*>(harnessHelper->getEngine());
    WiredTigerSizeStorer sizeStorer(&wtKvEngine->getConnection(),
                                    "table:clusteredRecordStoreSizeStorer");
    params.sizeStorer = &sizeStorer;

    auto rs = std::make_unique<WiredTigerRecordStore>(
        wtKvEngine,
        WiredTigerRecoveryUnit::get(*shard_role_details::getRecoveryUnit(opCtx.get())),
        params);

    const auto id = std::string_view{"1"};
    const auto rid = RecordId(id);
    const auto data = "data";
    {
        StorageWriteTransaction txn(ru);
        StatusWith<RecordId> s = rs->insertRecord(opCtx.get(),
                                                  *shard_role_details::getRecoveryUnit(opCtx.get()),
                                                  rid,
                                                  data,
                                                  strlen(data),
                                                  Timestamp());
        ASSERT_TRUE(s.isOK());
        ASSERT_EQUALS(1, rs->approximateNumRecords());
        txn.commit();
    }
    // Read the record back.
    RecordData rd;
    ASSERT_TRUE(
        rs->findRecord(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), rid, &rd));
    ASSERT_EQ(0, memcmp(data, rd.data(), strlen(data)));
    // Update the record.
    const auto dataUpdated = "updated";
    {
        StorageWriteTransaction txn(ru);
        ASSERT_OK(rs->updateRecord(opCtx.get(),
                                   *shard_role_details::getRecoveryUnit(opCtx.get()),
                                   rid,
                                   dataUpdated,
                                   strlen(dataUpdated)));
        ASSERT_EQUALS(1, rs->approximateNumRecords());
        txn.commit();
    }
    ASSERT_TRUE(
        rs->findRecord(opCtx.get(), *shard_role_details::getRecoveryUnit(opCtx.get()), rid, &rd));
    ASSERT_EQ(0, memcmp(dataUpdated, rd.data(), strlen(dataUpdated)));

    // Clear the dirty buffered SizeInfo before the size storer is destroyed.
    sizeStorer.flush(/*syncToDisk=*/false);
}

TEST(WiredTigerRecordStoreTest, AdoptSharedSizeState) {
    const std::unique_ptr<RecordStoreHarnessHelper> harnessHelper(newRecordStoreHarnessHelper());
    auto& wtHarness = *checked_cast<WiredTigerHarnessHelper*>(harnessHelper.get());
    auto* engine = static_cast<WiredTigerKVEngine*>(wtHarness.getEngine());
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const RecordStore::Options options;
    const auto uuid = UUID::gen();
    const std::string ident = "collection-adoptSharedSizeState";

    // newRecordStore uses its own internal OperationContext; create ours after it returns.
    auto sourceRs = wtHarness.newRecordStore(nss, ident, options, uuid);
    const ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());
    auto adopterRs = engine->getRecordStore(opCtx.get(), nss, ident, options, uuid);
    auto& source = *checked_cast<WiredTigerRecordStore*>(sourceRs.get());
    auto& adopter = *checked_cast<WiredTigerRecordStore*>(adopterRs.get());

    source.setApproximateSize(10, 100);
    ASSERT_EQ(adopter.approximateNumRecords(), 0);

    adopter.adoptSharedSizeState_forTest(source);
    ASSERT_EQ(adopter.approximateNumRecords(), 10);
    ASSERT_EQ(adopter.approximateDataSize(), 100);

    source.setApproximateSize(42, 420);
    ASSERT_EQ(adopter.approximateNumRecords(), 42);
    ASSERT_EQ(adopter.approximateDataSize(), 420);
}

TEST(WiredTigerRecordStoreTest, AdoptSharedSizeStateRejectsMismatchedUri) {
    const std::unique_ptr<RecordStoreHarnessHelper> harnessHelper(newRecordStoreHarnessHelper());
    auto& wtHarness = *checked_cast<WiredTigerHarnessHelper*>(harnessHelper.get());
    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("a.b");
    const RecordStore::Options options;

    auto aRs = wtHarness.newRecordStore(nss, "collection-adoptA", options, UUID::gen());
    auto bRs = wtHarness.newRecordStore(nss, "collection-adoptB", options, UUID::gen());
    auto& a = *checked_cast<WiredTigerRecordStore*>(aRs.get());
    auto& b = *checked_cast<WiredTigerRecordStore*>(bRs.get());

    ASSERT_THROWS_CODE(b.adoptSharedSizeState_forTest(a), DBException, 12509800);
}

// Make sure numRecords and dataSize are accurate after a delete rolls back and some other
// transaction deletes the same rows before we have a chance of patching up the metadata.
TEST(WiredTigerRecordStoreTest, SizeInfoAccurateAfterRollbackWithDelete) {
    const auto harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    RecordId rid;  // This record will be deleted by two transactions.

    ServiceContext::UniqueOperationContext ctx(harnessHelper->newOperationContext());
    auto& ru = *shard_role_details::getRecoveryUnit(ctx.get());

    {
        StorageWriteTransaction txn(ru);
        rid = rs->insertRecord(
                    ctx.get(), *shard_role_details::getRecoveryUnit(ctx.get()), "a", 2, Timestamp())
                  .getValue();
        txn.commit();
    }

    ASSERT_EQ(1, rs->approximateNumRecords());
    ASSERT_EQ(2, rs->approximateDataSize());

    StorageWriteTransaction txn(ru);

    auto aborted = std::make_shared<unittest::Barrier>(2);
    auto deleted = std::make_shared<unittest::Barrier>(2);

    // This thread will delete the record and then rollback. We'll block the roll back process after
    // rolling back the WT transaction and before running the rest of the registered changes,
    // allowing the main thread to delete the same rows again.
    stdx::thread abortedThread([&harnessHelper, &rs, &rid, aborted, deleted]() {
        auto client = harnessHelper->serviceContext()->getService()->makeClient("c1");
        auto ctx = harnessHelper->newOperationContext(client.get());
        auto& ru = *shard_role_details::getRecoveryUnit(ctx.get());
        StorageWriteTransaction txn(ru);
        // Registered changes are executed in reverse order.
        rs->deleteRecord(ctx.get(), ru, rid);
        ru.onRollback([&](OperationContext*) { deleted->countDownAndWait(); });
        ru.onRollback([&](OperationContext*) { aborted->countDownAndWait(); });
    });

    // Wait for the other thread to abort.
    aborted->countDownAndWait();

    rs->deleteRecord(ctx.get(), ru, rid);

    // Notify the other thread we have deleted, let it complete the rollback.
    deleted->countDownAndWait();

    txn.commit();

    abortedThread.join();
    ASSERT_EQ(0, rs->approximateNumRecords());
    ASSERT_EQ(0, rs->approximateDataSize());
}

// Makes sure that when records are inserted with provided recordIds, the
// WiredTigerRecordStore correctly keeps track of the largest recordId it
// has seen in the in-memory variable.
// TODO (SERVER-88375): Revise / delete this test after the recordId tracking
// problem has been properly solved.
TEST(WiredTigerRecordStoreTest, LargestRecordIdSeenIsCorrectWhenGivenRecordIds) {
    const auto harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    std::vector<RecordId> reservedRids;
    RecordId rid;

    ServiceContext::UniqueOperationContext ctx(harnessHelper->newOperationContext());
    auto& ru = *shard_role_details::getRecoveryUnit(ctx.get());

    {
        // Insert a single record with recordId 7.
        StorageWriteTransaction txn(ru);
        rid = rs->insertRecord(ctx.get(),
                               *shard_role_details::getRecoveryUnit(ctx.get()),
                               RecordId(7),
                               "a",
                               2,
                               Timestamp())
                  .getValue();
        txn.commit();
    }

    // The next recordId reserved is higher than 7.
    rs->reserveRecordIds(
        ctx.get(), *shard_role_details::getRecoveryUnit(ctx.get()), &reservedRids, 1);
    ASSERT_GT(reservedRids[0].getLong(), RecordId(7).getLong());
    ASSERT_EQ(1, rs->approximateNumRecords());

    // Insert a few records at once, where the recordIds are not in order. And ensure that
    // we still reserve recordIds from the right point afterwards.
    std::vector<Record> recordsToInsert;
    std::vector<Timestamp> timestamps{Timestamp(), Timestamp()};
    recordsToInsert.push_back(Record{RecordId(14), RecordData()});
    recordsToInsert.push_back(Record{RecordId(13), RecordData()});
    {
        StorageWriteTransaction txn(ru);
        ASSERT_OK(rs->insertRecords(ctx.get(),
                                    *shard_role_details::getRecoveryUnit(ctx.get()),
                                    &recordsToInsert,
                                    timestamps));
        txn.commit();
    }

    // The next recordId reserved is higher than 14.
    reservedRids.clear();
    rs->reserveRecordIds(
        ctx.get(), *shard_role_details::getRecoveryUnit(ctx.get()), &reservedRids, 1);
    ASSERT_GT(reservedRids[0].getLong(), RecordId(14).getLong());
    ASSERT_EQ(3, rs->approximateNumRecords());

    // Insert a few records at once, where the recordIds are in order. And ensure that
    // we still reserve recordIds from the right point afterwards.
    recordsToInsert.clear();
    recordsToInsert.push_back(Record{RecordId(19), RecordData()});
    recordsToInsert.push_back(Record{RecordId(20), RecordData()});
    {
        StorageWriteTransaction txn(ru);
        ASSERT_OK(rs->insertRecords(ctx.get(),
                                    *shard_role_details::getRecoveryUnit(ctx.get()),
                                    &recordsToInsert,
                                    timestamps));
        txn.commit();
    }

    // The next recordId reserved is higher than 20.
    reservedRids.clear();
    rs->reserveRecordIds(
        ctx.get(), *shard_role_details::getRecoveryUnit(ctx.get()), &reservedRids, 1);
    ASSERT_GT(reservedRids[0].getLong(), RecordId(20).getLong());
    ASSERT_EQ(5, rs->approximateNumRecords());
}

// Test WiredTiger fails to create a table, with the configuration string generated by
// WiredTigerRecordStore::generateCreateString(), if a table already exists with the same ident and
// same table configuration.
TEST(WiredTigerRecordStoreTest, EnforceTableCreateExclusiveSameConfiguration) {
    const std::unique_ptr<RecordStoreHarnessHelper> harnessHelper(newRecordStoreHarnessHelper());
    const ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());

    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("testRecordStore");
    WiredTigerRecordStore::WiredTigerTableConfig wtTableConfig;
    wtTableConfig.blockCompressor = wiredTigerGlobalOptions.collectionBlockCompressor;
    const auto config =
        WiredTigerRecordStore::generateCreateString(nss.toString_forTest(), wtTableConfig);
    const std::string ident = "uniqueIdentifierForTableFile";
    const std::string uri = std::string(WiredTigerUtil::kTableUriPrefix) + ident;

    // First creation of table with the ident succeeds.
    WiredTigerRecoveryUnit* ru =
        checked_cast<WiredTigerRecoveryUnit*>(shard_role_details::getRecoveryUnit(opCtx.get()));
    WiredTigerSession* s = ru->getSession();
    invariantWTOK(s->create(uri.c_str(), config.c_str()), *s);

    // Fail when trying to create the table that already exists.
    const auto createRes = s->create(uri.c_str(), config.c_str());
    ASSERT_EQ(EEXIST, createRes);
}

// Test WiredTiger fails to create a table, with the configuration string generated by
// WiredTigerRecordStore::generateCreateString(), if a table already exists with the same ident and
// different table configurations.
TEST(WiredTigerRecordStoreTest, EnforceTableCreateExclusiveDifferentConfiguration) {
    const std::unique_ptr<RecordStoreHarnessHelper> harnessHelper(newRecordStoreHarnessHelper());
    const ServiceContext::UniqueOperationContext opCtx(harnessHelper->newOperationContext());

    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("testRecordStore");
    WiredTigerRecordStore::WiredTigerTableConfig wtTableConfig;
    wtTableConfig.blockCompressor = wiredTigerGlobalOptions.collectionBlockCompressor;
    const std::string config =
        WiredTigerRecordStore::generateCreateString(nss.toString_forTest(), wtTableConfig);
    const std::string ident = "uniqueIdentifierForTableFile";
    const std::string uri = std::string(WiredTigerUtil::kTableUriPrefix) + ident;

    // First creation of a table with the ident succeeds.
    WiredTigerRecoveryUnit* ru =
        checked_cast<WiredTigerRecoveryUnit*>(shard_role_details::getRecoveryUnit(opCtx.get()));
    WiredTigerSession* s = ru->getSession();
    invariantWTOK(s->create(uri.c_str(), config.c_str()), *s);

    // Generate a different table configuration than the original.
    WiredTigerRecordStore::WiredTigerTableConfig newWtTableConfig = wtTableConfig;
    newWtTableConfig.keyFormat = KeyFormat::String;
    const std::string newConfig =
        WiredTigerRecordStore::generateCreateString(nss.toString_forTest(), newWtTableConfig);
    ASSERT_NE(newConfig, config);

    // The uri for the ident is occupied, fail to create a new table with the ident.
    const auto createRes = s->create(uri.c_str(), newConfig.c_str());
    ASSERT_EQ(EEXIST, createRes);
}

TEST(WiredTigerRecordStoreTest, AccurateSizeCountDefaultsToZero) {
    const auto harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    EXPECT_EQ(rs->numRecords(), 0);
    EXPECT_EQ(rs->dataSize(), 0);
}

TEST(WiredTigerRecordStoreTest, SetAccurateSizeCount) {
    const auto harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    rs->setSizeCount(/*size=*/42, /*count=*/1024);
    EXPECT_EQ(rs->dataSize(), 42);
    EXPECT_EQ(rs->numRecords(), 1024);

    // Overwrite with new values.
    rs->setSizeCount(/*size=*/100, /*count=*/5000);
    EXPECT_EQ(rs->dataSize(), 100);
    EXPECT_EQ(rs->numRecords(), 5000);
}

TEST(WiredTigerRecordStoreTest, AdjustAccurateSizeCount) {
    const auto harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    rs->setSizeCount(/*size=*/10, /*count=*/500);
    rs->adjustSizeCount(/*sizeDelta=*/5, /*countDelta=*/200);
    EXPECT_EQ(rs->dataSize(), 10 + 5);
    EXPECT_EQ(rs->numRecords(), 500 + 200);

    // Negative adjustments.
    rs->adjustSizeCount(/*sizeDelta=*/-3, /*countDelta=*/-100);
    EXPECT_EQ(rs->dataSize(), 10 + 5 - 3);
    EXPECT_EQ(rs->numRecords(), 500 + 200 - 100);
}

TEST(WiredTigerRecordStoreTest, NegativeAccurateSizeCountReadsAreClampedIndependently) {
    const auto harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    rs->setSizeCount(/*size=*/-60, /*count=*/2);
    EXPECT_EQ(rs->dataSize(), 0);
    EXPECT_EQ(rs->numRecords(), 2);

    // The negative size must remain stored, and a negative count must not hide a positive size.
    rs->adjustSizeCount(/*sizeDelta=*/120, /*countDelta=*/-3);
    EXPECT_EQ(rs->dataSize(), 60);
    EXPECT_EQ(rs->numRecords(), 0);

    rs->adjustSizeCount(/*sizeDelta=*/0, /*countDelta=*/1);
    EXPECT_EQ(rs->dataSize(), 60);
    EXPECT_EQ(rs->numRecords(), 0);
}

TEST(WiredTigerRecordStoreTest, NegativeAccurateSizeCountAdjustmentsArePreserved) {
    const auto harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    rs->setSizeCount(/*size=*/60, /*count=*/1);
    rs->adjustSizeCount(/*sizeDelta=*/-120, /*countDelta=*/-2);
    EXPECT_EQ(rs->dataSize(), 0);
    EXPECT_EQ(rs->numRecords(), 0);

    // Reading a negative counter must not discard the deficit before later deltas arrive.
    rs->adjustSizeCount(/*sizeDelta=*/30, /*countDelta=*/0);
    EXPECT_EQ(rs->dataSize(), 0);
    EXPECT_EQ(rs->numRecords(), 0);

    rs->adjustSizeCount(/*sizeDelta=*/30, /*countDelta=*/1);
    EXPECT_EQ(rs->dataSize(), 0);
    EXPECT_EQ(rs->numRecords(), 0);

    rs->adjustSizeCount(/*sizeDelta=*/60, /*countDelta=*/1);
    EXPECT_EQ(rs->dataSize(), 60);
    EXPECT_EQ(rs->numRecords(), 1);
}

TEST(WiredTigerRecordStoreTest, NumRecordsAndDataSizeUseAccurateValuesWhenNoSizeStorer) {
    const auto harnessHelper(newRecordStoreHarnessHelper());
    std::unique_ptr<RecordStore> rs(harnessHelper->newRecordStore());

    auto* wtRS = checked_cast<WiredTigerRecordStore*>(rs.get());
    wtRS->setSizeStorer(nullptr);

    // Accurate values.
    rs->setSizeCount(/*size=*/42, /*count=*/1024);

    // Values stored in _sizeInfo.
    rs->setApproximateSize(/*numRecords=*/24, /*dataSize=*/512);

    // numRecords()/dataSize() return the accurate values.
    EXPECT_EQ(rs->approximateNumRecords(), 1024);
    EXPECT_EQ(rs->approximateDataSize(), 42);

    EXPECT_EQ(rs->numRecords(), 1024);
    EXPECT_EQ(rs->dataSize(), 42);

    // The approximate getters must also clamp accurate counters when there is no size storer.
    rs->adjustSizeCount(/*sizeDelta=*/-102, /*countDelta=*/-1025);
    EXPECT_EQ(rs->approximateNumRecords(), 0);
    EXPECT_EQ(rs->approximateDataSize(), 0);
    EXPECT_EQ(rs->numRecords(), 0);
    EXPECT_EQ(rs->dataSize(), 0);

    rs->adjustSizeCount(/*sizeDelta=*/60, /*countDelta=*/1);
    EXPECT_EQ(rs->approximateNumRecords(), 0);
    EXPECT_EQ(rs->approximateDataSize(), 0);

    rs->adjustSizeCount(/*sizeDelta=*/60, /*countDelta=*/1);
    EXPECT_EQ(rs->approximateNumRecords(), 1);
    EXPECT_EQ(rs->approximateDataSize(), 60);
}

class WiredTigerRecordStorePrefetchTest : public unittest::Test {
protected:
    void setUp() override {
        _harnessHelper = newRecordStoreHarnessHelper();
        _rs = _harnessHelper->newRecordStore();
        _opCtx = _harnessHelper->newOperationContext();

        auto& ru = recoveryUnit();
        for (int i = 0; i < 3; ++i) {
            StorageWriteTransaction txn(ru);
            ASSERT_OK(_rs->insertRecord(_opCtx.get(), ru, "abc", 4, Timestamp()).getStatus());
            txn.commit();
        }
        session()->closeAllCursors(wtRs()->getURI());
    }

    void tearDown() override {
        _opCtx.reset();
        _rs.reset();
        _harnessHelper.reset();
    }

    RecoveryUnit& recoveryUnit() {
        return *shard_role_details::getRecoveryUnit(_opCtx.get());
    }

    WiredTigerRecoveryUnit& wtRu() {
        return WiredTigerRecoveryUnit::get(recoveryUnit());
    }

    WiredTigerRecordStore* wtRs() {
        return checked_cast<WiredTigerRecordStore*>(_rs.get());
    }

    WiredTigerSession* session() {
        return wtRu().getSession();
    }

    WiredTigerCursor::Params normalParams() {
        return getWiredTigerCursorParams(wtRu(), wtRs()->tableId(), /*allowOverwrite=*/true);
    }

    WiredTigerCursor::Params prefetchParams() {
        auto params = normalParams();
        params.prefetch = true;
        return params;
    }

    std::unique_ptr<RecordStoreHarnessHelper> _harnessHelper;
    std::unique_ptr<RecordStore> _rs;
    ServiceContext::UniqueOperationContext _opCtx;
};

// Reopening the storage cursor releases the old one into the session's cache, which is observable
// as a change in cachedCursors(). Setting the value the cursor already has must not reopen it.
TEST_F(WiredTigerRecordStorePrefetchTest, SetPrefetchingEnabledReopensCursorOnlyWhenValueChanges) {
    auto cursor = _rs->getCursor(_opCtx.get(), recoveryUnit());
    const int cachedAtStart = session()->cachedCursors();

    cursor->setPrefetchingEnabled(false);
    ASSERT_EQ(session()->cachedCursors(), cachedAtStart);

    cursor->setPrefetchingEnabled(true);
    ASSERT_EQ(session()->cachedCursors(), cachedAtStart + 1);

    cursor->setPrefetchingEnabled(true);
    ASSERT_EQ(session()->cachedCursors(), cachedAtStart + 1);
}

TEST_F(WiredTigerRecordStorePrefetchTest, PrefetchSettingSurvivesDetachAndRestore) {
    auto cursor = _rs->getCursor(_opCtx.get(), recoveryUnit());
    ASSERT(cursor->next());
    cursor->setPrefetchingEnabled(true);

    // Take the normal cursor released by the setter out of the cache and hold it, so that a restore
    // which wrongly reopens with the normal config cannot be satisfied from the cache.
    boost::optional<WiredTigerCursor> heldNormalCursor;
    heldNormalCursor.emplace(normalParams(), wtRs()->getURI(), *session());

    cursor->save();
    cursor->detachFromOperationContext();
    const int cachedAfterDetach = session()->cachedCursors();
    {
        // The detached cursor was released into the cache with the prefetch config.
        WiredTigerCursor probe(prefetchParams(), wtRs()->getURI(), *session());
        ASSERT_EQ(session()->cachedCursors(), cachedAfterDetach - 1);
    }
    ASSERT_EQ(session()->cachedCursors(), cachedAfterDetach);

    cursor->reattachToOperationContext(_opCtx.get());
    ASSERT(cursor->restore(recoveryUnit()));
    ASSERT_EQ(session()->cachedCursors(), cachedAfterDetach - 1) << "restore() missed the cache";

    cursor->save();
    cursor->detachFromOperationContext();
    ASSERT_EQ(session()->cachedCursors(), cachedAfterDetach)
        << "restore() reopened the cursor without the prefetch config";
}

TEST_F(WiredTigerRecordStorePrefetchTest, SetPrefetchingEnabledMidScanReopensAndKeepsPosition) {
    auto cursor = _rs->getCursor(_opCtx.get(), recoveryUnit());
    auto first = cursor->next();
    ASSERT(first);
    const int cachedBefore = session()->cachedCursors();

    cursor->setPrefetchingEnabled(true);
    ASSERT_EQ(session()->cachedCursors(), cachedBefore + 1);

    auto second = cursor->next();
    ASSERT(second);
    ASSERT_NE(second->id, first->id);
    ASSERT(cursor->next());
    ASSERT_FALSE(cursor->next());
}

}  // namespace
}  // namespace mongo
