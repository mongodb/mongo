// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/record_id.h"
#include "mongo/db/repl/oplog_applier_impl_test_fixture.h"
#include "mongo/db/repl/oplog_entry_test_helpers.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_manager.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/key_format.h"
#include "mongo/db/storage/kv/kv_engine.h"
#include "mongo/db/storage/record_store.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/unittest/unittest.h"

#include <string>
#include <string_view>

namespace mongo {
namespace repl {
namespace {

BSONObj makeInitReplicatedFastCountO2(std::string_view metadataIdent,
                                      int metadataKeyFormat,
                                      std::string_view timestampsIdent,
                                      int timestampsKeyFormat) {
    return BSON("fastCountMetadataStoreIdent"
                << metadataIdent << "fastCountMetadataStoreKeyFormat" << metadataKeyFormat
                << "fastCountMetadataStoreTimestampsIdent" << timestampsIdent
                << "fastCountMetadataStoreTimestampsKeyFormat" << timestampsKeyFormat);
}

TEST_F(OplogApplierImplTest, InitReplicatedFastCountCreatesRecordStores) {
    auto storageEngine = serviceContext->getStorageEngine();
    constexpr auto metadataIdent = ident::kFastCountMetadataStore;
    constexpr auto timestampsIdent = ident::kFastCountMetadataStoreTimestamps;

    // Verify idents do not exist before applying the oplog entry.
    {
        auto ru = storageEngine->newRecoveryUnit();
        EXPECT_FALSE(storageEngine->getEngine()->hasIdent(*ru, metadataIdent));
        EXPECT_FALSE(storageEngine->getEngine()->hasIdent(*ru, timestampsIdent));
    }

    auto& manager = replicated_fast_count::ReplicatedFastCountManager::get(serviceContext);
    {
        auto [sizeCountStore, timestampStore] = manager.getSizeCountStores_ForTest();
        EXPECT_FALSE(sizeCountStore);
        EXPECT_FALSE(timestampStore);
    }

    auto op =
        makeCommandOplogEntry(nextOpTime(),
                              NamespaceString::makeCommandNamespace(DatabaseName::kAdmin),
                              BSON("initReplicatedFastCount" << 1),
                              makeInitReplicatedFastCountO2(metadataIdent,
                                                            static_cast<int>(KeyFormat::String),
                                                            timestampsIdent,
                                                            static_cast<int>(KeyFormat::Long)));

    ASSERT_OK(runOpSteadyState(op));

    // Verify both idents now exist and the container stores are bound on
    // ReplicatedFastCountManager.
    {
        auto ru = storageEngine->newRecoveryUnit();
        EXPECT_TRUE(storageEngine->getEngine()->hasIdent(*ru, metadataIdent));
        EXPECT_TRUE(storageEngine->getEngine()->hasIdent(*ru, timestampsIdent));
    }
    {
        auto [sizeCountStore, timestampStore] = manager.getSizeCountStores_ForTest();
        EXPECT_TRUE(sizeCountStore);
        EXPECT_TRUE(timestampStore);
    }
}

TEST_F(OplogApplierImplTest, InitReplicatedFastCountRejectsNonStringMetadataKeyFormat) {
    auto storageEngine = serviceContext->getStorageEngine();
    constexpr auto metadataIdent = ident::kFastCountMetadataStore;
    constexpr auto timestampsIdent = ident::kFastCountMetadataStoreTimestamps;

    auto op =
        makeCommandOplogEntry(nextOpTime(),
                              NamespaceString::makeCommandNamespace(DatabaseName::kAdmin),
                              BSON("initReplicatedFastCount" << 1),
                              makeInitReplicatedFastCountO2(metadataIdent,
                                                            static_cast<int>(KeyFormat::Long),
                                                            timestampsIdent,
                                                            static_cast<int>(KeyFormat::Long)));

    ASSERT_NOT_OK(runOpSteadyState(op));

    {
        auto ru = storageEngine->newRecoveryUnit();
        EXPECT_FALSE(storageEngine->getEngine()->hasIdent(*ru, metadataIdent));
        EXPECT_FALSE(storageEngine->getEngine()->hasIdent(*ru, timestampsIdent));
    }
    {
        auto& manager = replicated_fast_count::ReplicatedFastCountManager::get(serviceContext);
        auto [sizeCountStore, timestampStore] = manager.getSizeCountStores_ForTest();
        EXPECT_FALSE(sizeCountStore);
        EXPECT_FALSE(timestampStore);
    }
}

TEST_F(OplogApplierImplTest, InitReplicatedFastCountRejectsNonLongTimestampsKeyFormat) {
    auto storageEngine = serviceContext->getStorageEngine();
    constexpr auto metadataIdent = ident::kFastCountMetadataStore;
    constexpr auto timestampsIdent = ident::kFastCountMetadataStoreTimestamps;

    auto op =
        makeCommandOplogEntry(nextOpTime(),
                              NamespaceString::makeCommandNamespace(DatabaseName::kAdmin),
                              BSON("initReplicatedFastCount" << 1),
                              makeInitReplicatedFastCountO2(metadataIdent,
                                                            static_cast<int>(KeyFormat::String),
                                                            timestampsIdent,
                                                            static_cast<int>(KeyFormat::String)));

    ASSERT_NOT_OK(runOpSteadyState(op));

    {
        auto ru = storageEngine->newRecoveryUnit();
        EXPECT_FALSE(storageEngine->getEngine()->hasIdent(*ru, metadataIdent));
        EXPECT_FALSE(storageEngine->getEngine()->hasIdent(*ru, timestampsIdent));
    }
    {
        auto& manager = replicated_fast_count::ReplicatedFastCountManager::get(serviceContext);
        auto [sizeCountStore, timestampStore] = manager.getSizeCountStores_ForTest();
        EXPECT_FALSE(sizeCountStore);
        EXPECT_FALSE(timestampStore);
    }
}

TEST_F(OplogApplierImplTest, InitReplicatedFastCountSucceedsWhenEmptyIdentsAlreadyExist) {
    auto storageEngine = serviceContext->getStorageEngine();
    constexpr auto metadataIdent = ident::kFastCountMetadataStore;
    constexpr auto timestampsIdent = ident::kFastCountMetadataStoreTimestamps;

    // Pre-create the idents before applying the oplog entry.
    {
        auto& provider = rss::ReplicatedStorageService::get(_opCtx.get()).getPersistenceProvider();
        auto& ru = *shard_role_details::getRecoveryUnit(_opCtx.get());
        WriteUnitOfWork wuow(_opCtx.get());
        ASSERT_OK(storageEngine->getEngine()->createRecordStore(
            provider,
            ru,
            NamespaceString::kAdminCommandNamespace,
            metadataIdent,
            RecordStore::Options{.keyFormat = KeyFormat::String}));
        ASSERT_OK(storageEngine->getEngine()->createRecordStore(
            provider,
            ru,
            NamespaceString::kAdminCommandNamespace,
            timestampsIdent,
            RecordStore::Options{.keyFormat = KeyFormat::Long}));
        wuow.commit();
    }

    {
        auto ru = storageEngine->newRecoveryUnit();
        EXPECT_TRUE(storageEngine->getEngine()->hasIdent(*ru, metadataIdent));
        EXPECT_TRUE(storageEngine->getEngine()->hasIdent(*ru, timestampsIdent));
    }

    // Applying the oplog entry should succeed even though idents already exist.
    auto op =
        makeCommandOplogEntry(nextOpTime(),
                              NamespaceString::makeCommandNamespace(DatabaseName::kAdmin),
                              BSON("initReplicatedFastCount" << 1),
                              makeInitReplicatedFastCountO2(metadataIdent,
                                                            static_cast<int>(KeyFormat::String),
                                                            timestampsIdent,
                                                            static_cast<int>(KeyFormat::Long)));

    ASSERT_OK(runOpSteadyState(op));

    {
        auto ru = storageEngine->newRecoveryUnit();
        EXPECT_TRUE(storageEngine->getEngine()->hasIdent(*ru, metadataIdent));
        EXPECT_TRUE(storageEngine->getEngine()->hasIdent(*ru, timestampsIdent));
    }
    {
        auto& manager = replicated_fast_count::ReplicatedFastCountManager::get(serviceContext);
        auto [sizeCountStore, timestampStore] = manager.getSizeCountStores_ForTest();
        EXPECT_TRUE(sizeCountStore);
        EXPECT_TRUE(timestampStore);
    }
}

TEST_F(OplogApplierImplTest, InitReplicatedFastCountCreatesTimestampsWhenOnlyEmptyMetadataExists) {
    auto storageEngine = serviceContext->getStorageEngine();
    constexpr auto metadataIdent = ident::kFastCountMetadataStore;
    constexpr auto timestampsIdent = ident::kFastCountMetadataStoreTimestamps;

    // Pre-create only the metadata ident to simulate partial state.
    {
        auto& provider = rss::ReplicatedStorageService::get(_opCtx.get()).getPersistenceProvider();
        auto& ru = *shard_role_details::getRecoveryUnit(_opCtx.get());
        WriteUnitOfWork wuow(_opCtx.get());
        ASSERT_OK(storageEngine->getEngine()->createRecordStore(
            provider,
            ru,
            NamespaceString::kAdminCommandNamespace,
            metadataIdent,
            RecordStore::Options{.keyFormat = KeyFormat::String}));
        wuow.commit();
    }

    {
        auto ru = storageEngine->newRecoveryUnit();
        EXPECT_TRUE(storageEngine->getEngine()->hasIdent(*ru, metadataIdent));
        EXPECT_FALSE(storageEngine->getEngine()->hasIdent(*ru, timestampsIdent));
    }

    auto op =
        makeCommandOplogEntry(nextOpTime(),
                              NamespaceString::makeCommandNamespace(DatabaseName::kAdmin),
                              BSON("initReplicatedFastCount" << 1),
                              makeInitReplicatedFastCountO2(metadataIdent,
                                                            static_cast<int>(KeyFormat::String),
                                                            timestampsIdent,
                                                            static_cast<int>(KeyFormat::Long)));

    ASSERT_OK(runOpSteadyState(op));

    // Both idents should exist after we reuse the empty metadata ident and create the timestamps
    // ident.
    {
        auto ru = storageEngine->newRecoveryUnit();
        EXPECT_TRUE(storageEngine->getEngine()->hasIdent(*ru, metadataIdent));
        EXPECT_TRUE(storageEngine->getEngine()->hasIdent(*ru, timestampsIdent));
    }
    {
        auto& manager = replicated_fast_count::ReplicatedFastCountManager::get(serviceContext);
        auto [sizeCountStore, timestampStore] = manager.getSizeCountStores_ForTest();
        EXPECT_TRUE(sizeCountStore);
        EXPECT_TRUE(timestampStore);
    }
}

TEST_F(OplogApplierImplTest, InitReplicatedFastCountCreatesMetadataWhenOnlyEmptyTimestampsExists) {
    auto storageEngine = serviceContext->getStorageEngine();
    constexpr auto metadataIdent = ident::kFastCountMetadataStore;
    constexpr auto timestampsIdent = ident::kFastCountMetadataStoreTimestamps;

    // Pre-create only the timestamps ident to simulate partial state.
    {
        auto& provider = rss::ReplicatedStorageService::get(_opCtx.get()).getPersistenceProvider();
        auto& ru = *shard_role_details::getRecoveryUnit(_opCtx.get());
        WriteUnitOfWork wuow(_opCtx.get());
        ASSERT_OK(storageEngine->getEngine()->createRecordStore(
            provider,
            ru,
            NamespaceString::kAdminCommandNamespace,
            timestampsIdent,
            RecordStore::Options{.keyFormat = KeyFormat::Long}));
        wuow.commit();
    }

    {
        auto ru = storageEngine->newRecoveryUnit();
        EXPECT_FALSE(storageEngine->getEngine()->hasIdent(*ru, metadataIdent));
        EXPECT_TRUE(storageEngine->getEngine()->hasIdent(*ru, timestampsIdent));
    }

    auto op =
        makeCommandOplogEntry(nextOpTime(),
                              NamespaceString::makeCommandNamespace(DatabaseName::kAdmin),
                              BSON("initReplicatedFastCount" << 1),
                              makeInitReplicatedFastCountO2(metadataIdent,
                                                            static_cast<int>(KeyFormat::String),
                                                            timestampsIdent,
                                                            static_cast<int>(KeyFormat::Long)));

    ASSERT_OK(runOpSteadyState(op));

    // Both idents should exist after since we create the metadata ident and reuse the empty
    // timestamps ident.
    {
        auto ru = storageEngine->newRecoveryUnit();
        EXPECT_TRUE(storageEngine->getEngine()->hasIdent(*ru, metadataIdent));
        EXPECT_TRUE(storageEngine->getEngine()->hasIdent(*ru, timestampsIdent));
    }
    {
        auto& manager = replicated_fast_count::ReplicatedFastCountManager::get(serviceContext);
        auto [sizeCountStore, timestampStore] = manager.getSizeCountStores_ForTest();
        EXPECT_TRUE(sizeCountStore);
        EXPECT_TRUE(timestampStore);
    }
}

TEST_F(OplogApplierImplTest, InitReplicatedFastCountFailsWhenBothIdentsExistAndNonEmpty) {
    auto storageEngine = serviceContext->getStorageEngine();
    constexpr auto metadataIdent = ident::kFastCountMetadataStore;
    constexpr auto timestampsIdent = ident::kFastCountMetadataStoreTimestamps;

    // Pre-create both idents.
    {
        auto& provider = rss::ReplicatedStorageService::get(_opCtx.get()).getPersistenceProvider();
        auto& ru = *shard_role_details::getRecoveryUnit(_opCtx.get());
        WriteUnitOfWork wuow(_opCtx.get());
        ASSERT_OK(storageEngine->getEngine()->createRecordStore(
            provider,
            ru,
            NamespaceString::kAdminCommandNamespace,
            metadataIdent,
            RecordStore::Options{.keyFormat = KeyFormat::String}));
        ASSERT_OK(storageEngine->getEngine()->createRecordStore(
            provider,
            ru,
            NamespaceString::kAdminCommandNamespace,
            timestampsIdent,
            RecordStore::Options{.keyFormat = KeyFormat::Long}));
        wuow.commit();
    }

    // Insert a record into each ident to make them non-empty.
    {
        auto& ru = *shard_role_details::getRecoveryUnit(_opCtx.get());
        auto metadataRs = storageEngine->getEngine()->getRecordStore(
            _opCtx.get(),
            NamespaceString::kAdminCommandNamespace,
            metadataIdent,
            RecordStore::Options{.keyFormat = KeyFormat::String},
            boost::none);
        auto timestampsRs = storageEngine->getEngine()->getRecordStore(
            _opCtx.get(),
            NamespaceString::kAdminCommandNamespace,
            timestampsIdent,
            RecordStore::Options{.keyFormat = KeyFormat::Long},
            boost::none);
        WriteUnitOfWork wuow(_opCtx.get());
        std::string key = "test_key";
        RecordId rid(std::span<const char>(key.data(), key.size()));
        const char data[] = "value";
        ASSERT_OK(metadataRs->insertRecord(_opCtx.get(), ru, rid, data, sizeof(data), Timestamp{}));
        ASSERT_OK(timestampsRs->insertRecord(_opCtx.get(), ru, data, sizeof(data), Timestamp{}));
        wuow.commit();
    }

    {
        auto ru = storageEngine->newRecoveryUnit();
        EXPECT_TRUE(storageEngine->getEngine()->hasIdent(*ru, metadataIdent));
        EXPECT_TRUE(storageEngine->getEngine()->hasIdent(*ru, timestampsIdent));
    }

    auto op =
        makeCommandOplogEntry(nextOpTime(),
                              NamespaceString::makeCommandNamespace(DatabaseName::kAdmin),
                              BSON("initReplicatedFastCount" << 1),
                              makeInitReplicatedFastCountO2(metadataIdent,
                                                            static_cast<int>(KeyFormat::String),
                                                            timestampsIdent,
                                                            static_cast<int>(KeyFormat::Long)));

    // Application should fail because both idents are non-empty.
    ASSERT_NOT_OK(runOpSteadyState(op));
    {
        auto& manager = replicated_fast_count::ReplicatedFastCountManager::get(serviceContext);
        auto [sizeCountStore, timestampStore] = manager.getSizeCountStores_ForTest();
        EXPECT_FALSE(sizeCountStore);
        EXPECT_FALSE(timestampStore);
    }
}

TEST_F(OplogApplierImplTest, InitReplicatedFastCountFailsWhenOnlyMetadataExistsAndNonEmpty) {
    auto storageEngine = serviceContext->getStorageEngine();
    constexpr auto metadataIdent = ident::kFastCountMetadataStore;
    constexpr auto timestampsIdent = ident::kFastCountMetadataStoreTimestamps;

    // Pre-create only the metadata ident.
    {
        auto& provider = rss::ReplicatedStorageService::get(_opCtx.get()).getPersistenceProvider();
        auto& ru = *shard_role_details::getRecoveryUnit(_opCtx.get());
        WriteUnitOfWork wuow(_opCtx.get());
        ASSERT_OK(storageEngine->getEngine()->createRecordStore(
            provider,
            ru,
            NamespaceString::kAdminCommandNamespace,
            metadataIdent,
            RecordStore::Options{.keyFormat = KeyFormat::String}));
        wuow.commit();
    }

    // Insert a record to make it non-empty.
    {
        auto& ru = *shard_role_details::getRecoveryUnit(_opCtx.get());
        auto metadataRs = storageEngine->getEngine()->getRecordStore(
            _opCtx.get(),
            NamespaceString::kAdminCommandNamespace,
            metadataIdent,
            RecordStore::Options{.keyFormat = KeyFormat::String},
            boost::none);
        WriteUnitOfWork wuow(_opCtx.get());
        std::string key = "test_key";
        RecordId rid(std::span<const char>(key.data(), key.size()));
        const char data[] = "value";
        ASSERT_OK(metadataRs->insertRecord(_opCtx.get(), ru, rid, data, sizeof(data), Timestamp{}));
        wuow.commit();
    }

    {
        auto ru = storageEngine->newRecoveryUnit();
        EXPECT_TRUE(storageEngine->getEngine()->hasIdent(*ru, metadataIdent));
        EXPECT_FALSE(storageEngine->getEngine()->hasIdent(*ru, timestampsIdent));
    }

    auto op =
        makeCommandOplogEntry(nextOpTime(),
                              NamespaceString::makeCommandNamespace(DatabaseName::kAdmin),
                              BSON("initReplicatedFastCount" << 1),
                              makeInitReplicatedFastCountO2(metadataIdent,
                                                            static_cast<int>(KeyFormat::String),
                                                            timestampsIdent,
                                                            static_cast<int>(KeyFormat::Long)));

    // Application should fail because the existing metadata ident is non-empty.
    ASSERT_NOT_OK(runOpSteadyState(op));
    {
        auto& manager = replicated_fast_count::ReplicatedFastCountManager::get(serviceContext);
        auto [sizeCountStore, timestampStore] = manager.getSizeCountStores_ForTest();
        EXPECT_FALSE(sizeCountStore);
        EXPECT_FALSE(timestampStore);
    }
}

TEST_F(OplogApplierImplTest, InitReplicatedFastCountFailsWhenOnlyTimestampsExistsAndNonEmpty) {
    auto storageEngine = serviceContext->getStorageEngine();
    constexpr auto metadataIdent = ident::kFastCountMetadataStore;
    constexpr auto timestampsIdent = ident::kFastCountMetadataStoreTimestamps;

    // Pre-create only the timestamps ident.
    {
        auto& provider = rss::ReplicatedStorageService::get(_opCtx.get()).getPersistenceProvider();
        auto& ru = *shard_role_details::getRecoveryUnit(_opCtx.get());
        WriteUnitOfWork wuow(_opCtx.get());
        ASSERT_OK(storageEngine->getEngine()->createRecordStore(
            provider,
            ru,
            NamespaceString::kAdminCommandNamespace,
            timestampsIdent,
            RecordStore::Options{.keyFormat = KeyFormat::Long}));
        wuow.commit();
    }

    // Insert a record to make it non-empty.
    {
        auto& ru = *shard_role_details::getRecoveryUnit(_opCtx.get());
        auto timestampsRs = storageEngine->getEngine()->getRecordStore(
            _opCtx.get(),
            NamespaceString::kAdminCommandNamespace,
            timestampsIdent,
            RecordStore::Options{.keyFormat = KeyFormat::Long},
            boost::none);
        WriteUnitOfWork wuow(_opCtx.get());
        const char data[] = "value";
        ASSERT_OK(timestampsRs->insertRecord(_opCtx.get(), ru, data, sizeof(data), Timestamp{}));
        wuow.commit();
    }

    {
        auto ru = storageEngine->newRecoveryUnit();
        EXPECT_FALSE(storageEngine->getEngine()->hasIdent(*ru, metadataIdent));
        EXPECT_TRUE(storageEngine->getEngine()->hasIdent(*ru, timestampsIdent));
    }

    auto op =
        makeCommandOplogEntry(nextOpTime(),
                              NamespaceString::makeCommandNamespace(DatabaseName::kAdmin),
                              BSON("initReplicatedFastCount" << 1),
                              makeInitReplicatedFastCountO2(metadataIdent,
                                                            static_cast<int>(KeyFormat::String),
                                                            timestampsIdent,
                                                            static_cast<int>(KeyFormat::Long)));

    // Application should fail because the existing timestamps ident is non-empty.
    ASSERT_NOT_OK(runOpSteadyState(op));
    {
        auto& manager = replicated_fast_count::ReplicatedFastCountManager::get(serviceContext);
        auto [sizeCountStore, timestampStore] = manager.getSizeCountStores_ForTest();
        EXPECT_FALSE(sizeCountStore);
        EXPECT_FALSE(timestampStore);
    }
}

TEST_F(OplogApplierImplTest, InitReplicatedFastCountRejectsInvalidMetadataKeyFormat) {
    auto storageEngine = serviceContext->getStorageEngine();
    constexpr auto metadataIdent = ident::kFastCountMetadataStore;
    constexpr auto timestampsIdent = ident::kFastCountMetadataStoreTimestamps;

    // keyFormat value 99 is not a valid KeyFormat enum value.
    auto op = makeCommandOplogEntry(
        nextOpTime(),
        NamespaceString::makeCommandNamespace(DatabaseName::kAdmin),
        BSON("initReplicatedFastCount" << 1),
        makeInitReplicatedFastCountO2(
            metadataIdent, 99, timestampsIdent, static_cast<int>(KeyFormat::Long)));

    ASSERT_NOT_OK(runOpSteadyState(op));

    // Neither ident should have been created.
    auto ru = storageEngine->newRecoveryUnit();
    EXPECT_FALSE(storageEngine->getEngine()->hasIdent(*ru, metadataIdent));
    EXPECT_FALSE(storageEngine->getEngine()->hasIdent(*ru, timestampsIdent));
}

TEST_F(OplogApplierImplTest, InitReplicatedFastCountRejectsInvalidTimestampsKeyFormat) {
    auto storageEngine = serviceContext->getStorageEngine();
    constexpr auto metadataIdent = ident::kFastCountMetadataStore;
    constexpr auto timestampsIdent = ident::kFastCountMetadataStoreTimestamps;

    // metadata keyFormat is valid, but timestamps keyFormat value 100 is invalid.
    auto op = makeCommandOplogEntry(
        nextOpTime(),
        NamespaceString::makeCommandNamespace(DatabaseName::kAdmin),
        BSON("initReplicatedFastCount" << 1),
        makeInitReplicatedFastCountO2(
            metadataIdent, static_cast<int>(KeyFormat::String), timestampsIdent, 100));

    ASSERT_NOT_OK(runOpSteadyState(op));

    // Metadata ident should not exist because KeyFormats are validated before creation.
    auto ru = storageEngine->newRecoveryUnit();
    EXPECT_FALSE(storageEngine->getEngine()->hasIdent(*ru, metadataIdent));
    EXPECT_FALSE(storageEngine->getEngine()->hasIdent(*ru, timestampsIdent));
}

TEST_F(OplogApplierImplTest, InitReplicatedFastCountRejectsNonDefaultMetadataIdent) {
    auto storageEngine = serviceContext->getStorageEngine();
    const std::string bogusMetadataIdent = storageEngine->generateNewInternalIdent();

    auto op = makeCommandOplogEntry(
        nextOpTime(),
        NamespaceString::makeCommandNamespace(DatabaseName::kAdmin),
        BSON("initReplicatedFastCount" << 1),
        makeInitReplicatedFastCountO2(bogusMetadataIdent,
                                      static_cast<int>(KeyFormat::String),
                                      ident::kFastCountMetadataStoreTimestamps,
                                      static_cast<int>(KeyFormat::Long)));

    ASSERT_EQ(runOpSteadyState(op).code(), ErrorCodes::BadValue);

    {
        auto ru = storageEngine->newRecoveryUnit();
        EXPECT_FALSE(storageEngine->getEngine()->hasIdent(*ru, bogusMetadataIdent));
        EXPECT_FALSE(
            storageEngine->getEngine()->hasIdent(*ru, ident::kFastCountMetadataStoreTimestamps));
    }
    {
        auto& manager = replicated_fast_count::ReplicatedFastCountManager::get(serviceContext);
        auto [sizeCountStore, timestampStore] = manager.getSizeCountStores_ForTest();
        EXPECT_FALSE(sizeCountStore);
        EXPECT_FALSE(timestampStore);
    }
}

TEST_F(OplogApplierImplTest, InitReplicatedFastCountRejectsNonDefaultTimestampsIdent) {
    auto storageEngine = serviceContext->getStorageEngine();
    const std::string bogusTimestampsIdent = storageEngine->generateNewInternalIdent();

    auto op =
        makeCommandOplogEntry(nextOpTime(),
                              NamespaceString::makeCommandNamespace(DatabaseName::kAdmin),
                              BSON("initReplicatedFastCount" << 1),
                              makeInitReplicatedFastCountO2(ident::kFastCountMetadataStore,
                                                            static_cast<int>(KeyFormat::String),
                                                            bogusTimestampsIdent,
                                                            static_cast<int>(KeyFormat::Long)));

    ASSERT_EQ(runOpSteadyState(op).code(), ErrorCodes::BadValue);

    {
        auto ru = storageEngine->newRecoveryUnit();
        EXPECT_FALSE(storageEngine->getEngine()->hasIdent(*ru, ident::kFastCountMetadataStore));
        EXPECT_FALSE(storageEngine->getEngine()->hasIdent(*ru, bogusTimestampsIdent));
    }
    {
        auto& manager = replicated_fast_count::ReplicatedFastCountManager::get(serviceContext);
        auto [sizeCountStore, timestampStore] = manager.getSizeCountStores_ForTest();
        EXPECT_FALSE(sizeCountStore);
        EXPECT_FALSE(timestampStore);
    }
}

TEST_F(OplogApplierImplTest, InitReplicatedFastCountMissingO2Field) {
    auto op = makeCommandOplogEntry(nextOpTime(),
                                    NamespaceString::makeCommandNamespace(DatabaseName::kAdmin),
                                    BSON("initReplicatedFastCount" << 1));

    ASSERT_NOT_OK(runOpSteadyState(op));
}

TEST_F(OplogApplierImplTest, InitReplicatedFastCountMissingMetadataIdentField) {
    auto storageEngine = serviceContext->getStorageEngine();
    const std::string timestampsIdent = storageEngine->generateNewInternalIdent();

    auto op = makeCommandOplogEntry(
        nextOpTime(),
        NamespaceString::makeCommandNamespace(DatabaseName::kAdmin),
        BSON("initReplicatedFastCount" << 1),
        BSON("fastCountMetadataStoreKeyFormat"
             << static_cast<int>(KeyFormat::Long) << "fastCountMetadataStoreTimestampsIdent"
             << timestampsIdent << "fastCountMetadataStoreTimestampsKeyFormat"
             << static_cast<int>(KeyFormat::Long)));

    ASSERT_NOT_OK(runOpSteadyState(op));

    // Timestamp ident should not have been created.
    auto ru = storageEngine->newRecoveryUnit();
    EXPECT_FALSE(storageEngine->getEngine()->hasIdent(*ru, timestampsIdent));
}

TEST_F(OplogApplierImplTest, InitReplicatedFastCountMissingTimestampsIdentField) {
    auto storageEngine = serviceContext->getStorageEngine();
    const std::string metadataIdent = storageEngine->generateNewInternalIdent();

    auto op = makeCommandOplogEntry(nextOpTime(),
                                    NamespaceString::makeCommandNamespace(DatabaseName::kAdmin),
                                    BSON("initReplicatedFastCount" << 1),
                                    BSON("fastCountMetadataStoreIdent"
                                         << metadataIdent << "fastCountMetadataStoreKeyFormat"
                                         << static_cast<int>(KeyFormat::Long)
                                         << "fastCountMetadataStoreTimestampsKeyFormat"
                                         << static_cast<int>(KeyFormat::Long)));

    ASSERT_NOT_OK(runOpSteadyState(op));

    // Metadata ident should not have been created.
    auto ru = storageEngine->newRecoveryUnit();
    EXPECT_FALSE(storageEngine->getEngine()->hasIdent(*ru, metadataIdent));
}

TEST_F(OplogApplierImplTest, InitReplicatedFastCountRejectsDuplicateIdents) {
    auto storageEngine = serviceContext->getStorageEngine();
    const std::string sharedIdent = storageEngine->generateNewInternalIdent();

    auto op =
        makeCommandOplogEntry(nextOpTime(),
                              NamespaceString::makeCommandNamespace(DatabaseName::kAdmin),
                              BSON("initReplicatedFastCount" << 1),
                              makeInitReplicatedFastCountO2(sharedIdent,
                                                            static_cast<int>(KeyFormat::Long),
                                                            sharedIdent,
                                                            static_cast<int>(KeyFormat::Long)));

    ASSERT_NOT_OK(runOpSteadyState(op));

    // Neither ident should have been created.
    auto ru = storageEngine->newRecoveryUnit();
    EXPECT_FALSE(storageEngine->getEngine()->hasIdent(*ru, sharedIdent));
}

}  // namespace
}  // namespace repl
}  // namespace mongo
