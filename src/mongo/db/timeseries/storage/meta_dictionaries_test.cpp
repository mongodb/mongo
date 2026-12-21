// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/timeseries/storage/meta_dictionaries.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/container.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/kv/kv_engine.h"
#include "mongo/db/storage/record_store.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/scopeguard.h"

#include <array>
#include <functional>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <variant>
#include <vector>

#include <boost/optional.hpp>

namespace mongo::timeseries::storage {

class MetaDictionariesTest : public CatalogTestFixture {
protected:
    void setUp() override {
        CatalogTestFixture::setUp();
        _dbLock.emplace(operationContext(),
                        nss.dbName(),
                        MODE_IX,
                        Date_t::max(),
                        Lock::DBLockSkipOptions{
                            .explicitIntent = rss::consensus::IntentRegistry::Intent::LocalWrite});
        _collectionLock.emplace(operationContext(), nss, MODE_IX);
    }

    void tearDown() override {
        _collectionLock.reset();
        _dbLock.reset();
        CatalogTestFixture::tearDown();
    }

    const NamespaceString nss = NamespaceString::createNamespaceString_forTest("test.ts");
    const UUID uuid = UUID::gen();

    std::string ident(bool forward, const UUID& collectionUUID) {
        return std::string(forward ? "internal-timeseriesMetaForward-"
                                   : "internal-timeseriesMetaReverse-") +
            collectionUUID.toString();
    }

    RecoveryUnit& ru() {
        return *shard_role_details::getRecoveryUnit(operationContext());
    }

    StorageEngine* storageEngine() {
        return getServiceContext()->getStorageEngine();
    }

    KVEngine* engine() {
        return storageEngine()->getEngine();
    }

    MetaDictionaries create() {
        return unittest::assertGet(MetaDictionaries::create(operationContext(), nss, uuid));
    }

    std::unique_ptr<RecordStore> open(bool forward, const UUID& collectionUUID) {
        return engine()->getRecordStore(operationContext(),
                                        nss,
                                        ident(forward, collectionUUID),
                                        RecordStore::Options{.keyFormat = KeyFormat::String},
                                        boost::none);
    }

    void precreate(bool forward, bool nonEmpty = false) {
        Lock::GlobalLock lock(operationContext(), MODE_IX);
        auto& provider =
            rss::ReplicatedStorageService::get(operationContext()).getPersistenceProvider();
        {
            WriteUnitOfWork wuow(operationContext());
            ASSERT_OK(
                engine()->createRecordStore(provider,
                                            ru(),
                                            nss,
                                            ident(forward, uuid),
                                            RecordStore::Options{.keyFormat = KeyFormat::String}));
            wuow.commit();
        }
        if (nonEmpty) {
            auto rs = open(forward, uuid);
            WriteUnitOfWork wuow(operationContext());
            auto& container =
                std::get<std::reference_wrapper<StringKeyedContainer>>(rs->getContainer()).get();
            const std::string value = "existing";
            ASSERT_OK(container.insert(ru(), value, value, container::ExistingKeyPolicy::reject));
            wuow.commit();
        }
    }

    void assertPairExists(bool expected) {
        for (bool forward : {true, false}) {
            ASSERT_EQ(engine()->hasIdent(ru(), ident(forward, uuid)), expected);
        }
    }

    void completeDrops() {
        ru().abandonSnapshot();
        for (bool forward : {true, false}) {
            ASSERT_OK(storageEngine()->immediatelyCompletePendingDrop(operationContext(),
                                                                      ident(forward, uuid)));
        }
    }

    size_t count(RecordStore& rs) {
        Lock::GlobalLock lock(operationContext(), MODE_IS);
        auto cursor = rs.getCursor(operationContext(), ru());
        size_t result = 0;
        while (cursor->next()) {
            ++result;
        }
        return result;
    }

    size_t count(bool forward, const UUID& collectionUUID) {
        Lock::GlobalLock lock(operationContext(), MODE_IS);
        auto rs = open(forward, collectionUUID);
        return count(*rs);
    }

    void assertKeyFormats(MetaDictionaries& dictionaries) {
        ASSERT_EQ(dictionaries._forward->keyFormat(), KeyFormat::String);
        ASSERT_EQ(dictionaries._reverse->keyFormat(), KeyFormat::String);
    }

    void assertCount(MetaDictionaries& dictionaries, size_t expected) {
        ASSERT_EQ(count(*dictionaries._forward), expected);
        ASSERT_EQ(count(*dictionaries._reverse), expected);
    }

    void assertCounts(MetaDictionaries& dictionaries, size_t forward, size_t reverse) {
        ASSERT_EQ(count(*dictionaries._forward), forward);
        ASSERT_EQ(count(*dictionaries._reverse), reverse);
    }

    std::string forwardKey(uint32_t partition, const BSONObj& metadata) {
        std::string key;
        key.push_back(static_cast<char>(partition >> 8));
        key.push_back(static_cast<char>(partition));
        key.append(metadata.objdata(), metadata.objsize());
        return key;
    }

    std::array<char, 6> reverseKey(uint32_t partition, uint32_t index) {
        return {static_cast<char>(partition >> 8),
                static_cast<char>(partition),
                static_cast<char>(index >> 24),
                static_cast<char>(index >> 16),
                static_cast<char>(index >> 8),
                static_cast<char>(index)};
    }

    void writeForwardEntry(MetaDictionaries& dictionaries,
                           uint32_t partition,
                           const BSONObj& metadata,
                           uint32_t index) {
        Lock::GlobalLock lock(operationContext(), MODE_IX);
        WriteUnitOfWork wuow(operationContext());
        auto& container = std::get<std::reference_wrapper<StringKeyedContainer>>(
                              dictionaries._forward->getContainer())
                              .get();
        std::array<char, 4> value;
        for (size_t i = 0; i < value.size(); ++i) {
            const auto shift = 8 * (3 - i);
            value[i] = static_cast<char>(index >> shift);
        }
        ASSERT_OK(container.insert(
            ru(), forwardKey(partition, metadata), value, container::ExistingKeyPolicy::overwrite));
        wuow.commit();
    }

    void writeReverseEntry(MetaDictionaries& dictionaries,
                           uint32_t partition,
                           const BSONObj& metadata,
                           uint32_t index) {
        Lock::GlobalLock lock(operationContext(), MODE_IX);
        WriteUnitOfWork wuow(operationContext());
        auto& container = std::get<std::reference_wrapper<StringKeyedContainer>>(
                              dictionaries._reverse->getContainer())
                              .get();
        const std::span<const char> value{metadata.objdata(),
                                          static_cast<size_t>(metadata.objsize())};
        ASSERT_OK(container.insert(
            ru(), reverseKey(partition, index), value, container::ExistingKeyPolicy::overwrite));
        wuow.commit();
    }

    // Construct expected keys/values independently of the implementation, checking the documented
    // byte order as well as both directions of the mapping. Cursor values are unowned.
    void assertForwardEntry(MetaDictionaries& dictionaries,
                            uint32_t partition,
                            const BSONObj& metadata,
                            uint32_t index) {
        Lock::GlobalLock lock(operationContext(), MODE_IS);
        auto& forwardContainer = std::get<std::reference_wrapper<StringKeyedContainer>>(
                                     dictionaries._forward->getContainer())
                                     .get();
        auto cursor = forwardContainer.getCursor(ru());
        const auto value = cursor->find(forwardKey(partition, metadata));
        ASSERT(value);
        ASSERT_EQ(value->size(), 4u);
        for (size_t i = 0; i < 4; ++i) {
            const auto shift = 8 * (3 - i);
            const auto expectedByte = (index >> shift) & 0xff;
            ASSERT_EQ(static_cast<unsigned char>((*value)[i]), expectedByte);
        }
    }

    void assertReverseEntry(MetaDictionaries& dictionaries,
                            uint32_t partition,
                            const BSONObj& metadata,
                            uint32_t index) {
        Lock::GlobalLock lock(operationContext(), MODE_IS);
        auto& reverseContainer = std::get<std::reference_wrapper<StringKeyedContainer>>(
                                     dictionaries._reverse->getContainer())
                                     .get();
        auto reverseCursor = reverseContainer.getCursor(ru());
        const auto meta = reverseCursor->find(reverseKey(partition, index));
        ASSERT(meta);
        ASSERT_EQ(std::string(meta->data(), meta->size()),
                  std::string(metadata.objdata(), metadata.objsize()));
    }

    void assertEntry(MetaDictionaries& dictionaries,
                     uint32_t partition,
                     const BSONObj& metadata,
                     uint32_t index) {
        assertForwardEntry(dictionaries, partition, metadata, index);
        assertReverseEntry(dictionaries, partition, metadata, index);
    }

private:
    boost::optional<Lock::DBLock> _dbLock;
    boost::optional<Lock::CollectionLock> _collectionLock;
};

TEST_F(MetaDictionariesTest, BasicCreation) {
    assertPairExists(/*expected=*/false);
    auto dictionaries = create();
    ASSERT_EQ(dictionaries.collectionUUID(), uuid);
    assertPairExists(/*expected=*/true);
    assertKeyFormats(dictionaries);
    assertCount(dictionaries, /*expected=*/0);
}

TEST_F(MetaDictionariesTest, ReopensPairAndPreservesContents) {
    const auto metadata = BSON("device" << 1);
    {
        auto dictionaries = create();
        ASSERT_OK(dictionaries.addEntry(
            operationContext(), /*timePartition=*/7, metadata, /*metadataIndex=*/0));
    }
    auto reopened = create();
    assertEntry(reopened, /*partition=*/7, metadata, /*index=*/0);
    ASSERT_EQ(
        reopened.addEntry(operationContext(), /*timePartition=*/7, metadata, /*metadataIndex=*/0),
        ErrorCodes::KeyExists);
    ASSERT_OK(reopened.addEntry(
        operationContext(), /*timePartition=*/7, BSON("device" << 2), /*metadataIndex=*/1));
    assertCount(reopened, /*expected=*/2);
}

TEST_F(MetaDictionariesTest, ExistingEmptyForwardDictionary) {
    precreate(/*forward=*/true, /*nonEmpty=*/false);
    auto dictionaries = create();
    assertPairExists(/*expected=*/true);
    assertCount(dictionaries, /*expected=*/0);
    ASSERT_OK(dictionaries.addEntry(
        operationContext(), /*timePartition=*/0, BSONObj(), /*metadataIndex=*/0));
    assertEntry(dictionaries, /*partition=*/0, BSONObj(), /*index=*/0);
}

TEST_F(MetaDictionariesTest, ExistingEmptyReverseDictionary) {
    precreate(/*forward=*/false, /*nonEmpty=*/false);
    auto dictionaries = create();
    assertPairExists(/*expected=*/true);
    assertCount(dictionaries, /*expected=*/0);
    ASSERT_OK(dictionaries.addEntry(
        operationContext(), /*timePartition=*/0, BSONObj(), /*metadataIndex=*/0));
    assertEntry(dictionaries, /*partition=*/0, BSONObj(), /*index=*/0);
}

TEST_F(MetaDictionariesTest, ExistingForwardMissingReverse) {
    precreate(/*forward=*/true, /*nonEmpty=*/true);
    auto result = MetaDictionaries::create(operationContext(), nss, uuid);
    ASSERT_EQ(result.getStatus().code(), 14070800);
    completeDrops();
    ASSERT_TRUE(engine()->hasIdent(ru(), ident(/*forward=*/true, uuid)));
    ASSERT_FALSE(engine()->hasIdent(ru(), ident(/*forward=*/false, uuid)));
    ASSERT_EQ(count(/*forward=*/true, uuid), 1u);
}

TEST_F(MetaDictionariesTest, ExistingReverseMissingForward) {
    precreate(/*forward=*/false, /*nonEmpty=*/true);
    auto result = MetaDictionaries::create(operationContext(), nss, uuid);
    ASSERT_EQ(result.getStatus().code(), 14070800);
    completeDrops();
    ASSERT_FALSE(engine()->hasIdent(ru(), ident(/*forward=*/true, uuid)));
    ASSERT_TRUE(engine()->hasIdent(ru(), ident(/*forward=*/false, uuid)));
    ASSERT_EQ(count(/*forward=*/false, uuid), 1u);
}

TEST_F(MetaDictionariesTest, RetryingAfterFailedCreationSucceeds) {
    {
        FailPointEnableBlock fail("failAfterFirstMetaDictionaryCreation");
        ASSERT_THROWS_CODE(MetaDictionaries::create(operationContext(), nss, uuid),
                           DBException,
                           ErrorCodes::OperationFailed);
    }
    completeDrops();
    assertPairExists(/*expected=*/false);
    auto dictionaries = create();
    assertPairExists(/*expected=*/true);
    assertCount(dictionaries, /*expected=*/0);
}

TEST_F(MetaDictionariesTest, FailCreatingReversePreserveExistingForward) {
    precreate(/*forward=*/true, /*nonEmpty=*/false);
    {
        FailPointEnableBlock fail("failAfterFirstMetaDictionaryCreation");
        ASSERT_THROWS_CODE(MetaDictionaries::create(operationContext(), nss, uuid),
                           DBException,
                           ErrorCodes::OperationFailed);
    }
    completeDrops();
    ASSERT_TRUE(engine()->hasIdent(ru(), ident(/*forward=*/true, uuid)));
    ASSERT_FALSE(engine()->hasIdent(ru(), ident(/*forward=*/false, uuid)));
    ASSERT_EQ(count(/*forward=*/true, uuid), 0u);
}

TEST_F(MetaDictionariesTest, FailCreatingForwardPreserveExistingReverse) {
    precreate(/*forward=*/false, /*nonEmpty=*/false);
    {
        FailPointEnableBlock fail("failAfterFirstMetaDictionaryCreation");
        ASSERT_THROWS_CODE(MetaDictionaries::create(operationContext(), nss, uuid),
                           DBException,
                           ErrorCodes::OperationFailed);
    }
    completeDrops();
    ASSERT_FALSE(engine()->hasIdent(ru(), ident(/*forward=*/true, uuid)));
    ASSERT_TRUE(engine()->hasIdent(ru(), ident(/*forward=*/false, uuid)));
    ASSERT_EQ(count(/*forward=*/false, uuid), 0u);
}

TEST_F(MetaDictionariesTest, CreationPropagatesForwardPendingDropError) {
    precreate(/*forward=*/true, /*nonEmpty=*/false);
    storageEngine()->addDropPendingIdent(StorageEngine::OldestTimestamp{Timestamp(10, 1)},
                                         std::make_shared<Ident>(ident(/*forward=*/true, uuid)));

    const auto result = MetaDictionaries::create(operationContext(), nss, uuid);
    ASSERT_EQ(result.getStatus(), ErrorCodes::ObjectIsBusy);
    ASSERT_TRUE(engine()->hasIdent(ru(), ident(/*forward=*/true, uuid)));
    ASSERT_FALSE(engine()->hasIdent(ru(), ident(/*forward=*/false, uuid)));
    ASSERT_EQ(count(/*forward=*/true, uuid), 0u);
}

TEST_F(MetaDictionariesTest, CreationCleansUpForwardOnReversePendingDropError) {
    precreate(/*forward=*/false, /*nonEmpty=*/false);
    storageEngine()->addDropPendingIdent(StorageEngine::OldestTimestamp{Timestamp(10, 1)},
                                         std::make_shared<Ident>(ident(/*forward=*/false, uuid)));

    const auto result = MetaDictionaries::create(operationContext(), nss, uuid);
    ASSERT_EQ(result.getStatus(), ErrorCodes::ObjectIsBusy);
    ru().abandonSnapshot();
    ASSERT_OK(storageEngine()->immediatelyCompletePendingDrop(operationContext(),
                                                              ident(/*forward=*/true, uuid)));
    ASSERT_FALSE(engine()->hasIdent(ru(), ident(/*forward=*/true, uuid)));
    ASSERT_TRUE(engine()->hasIdent(ru(), ident(/*forward=*/false, uuid)));
    ASSERT_EQ(count(/*forward=*/false, uuid), 0u);
}

TEST_F(MetaDictionariesTest, CreationRetriesWriteConflicts) {
    FailPointEnableBlock fail("failAfterFirstMetaDictionaryCreation",
                              FailPoint::ModeOptions{.mode = FailPoint::nTimes,
                                                     .val = 3,
                                                     .extra = BSON("writeConflict" << true)});
    auto dictionaries = create();
    ASSERT_EQ(fail.wait(3), 3);
    assertPairExists(/*expected=*/true);
    assertCount(dictionaries, /*expected=*/0);
}

TEST_F(MetaDictionariesTest, PreservesExactBsonTypesAndMetadataRepresentations) {
    auto dictionaries = create();
    BSONObjBuilder binary;
    const char bytes[] = {'\0', '\xff', '\0'};
    binary.appendBinData("a", sizeof(bytes), BinDataGeneral, bytes);
    const std::vector<BSONObj> values{
        BSONObj(),
        BSON("a" << BSONNULL),
        BSON("a" << BSONObj()),
        BSON("a" << 1),
        BSON("a" << 1LL),
        BSON("a" << 1.0),
        BSON("a" << "1"),
        BSON("a" << BSON("b" << BSON("c" << 1))),
        BSON("a" << BSON_ARRAY(1 << "two" << BSONNULL)),
        BSON("a" << std::string("x\0y", 3)),
        binary.obj(),
    };
    for (uint32_t i = 0; i < values.size(); ++i) {
        ASSERT_OK(dictionaries.addEntry(
            operationContext(), /*timePartition=*/7, values[i], /*metadataIndex=*/i));
        assertEntry(dictionaries, /*partition=*/7, values[i], /*index=*/i);
    }
    assertCount(dictionaries, /*expected=*/values.size());
}

TEST_F(MetaDictionariesTest, EncodesPartitionAndIndexBoundariesWithoutTruncation) {
    auto dictionaries = create();
    constexpr std::array<uint32_t, 5> partitions{
        0u,      // Minimum partition: both encoded bytes are zero.
        1u,      // Smallest nonzero partition: only the low byte is set.
        255u,    // 0x00ff: largest partition that fits in one byte.
        256u,    // 0x0100: first partition requiring the second byte.
        65535u,  // 0xffff: maximum supported partition; exercises all 16 bits.
    };
    constexpr std::array<uint32_t, 5> indexes{
        0u,                                    // Minimum index.
        1u,                                    // Smallest nonzero index.
        0x01020304u,                           // Four distinct bytes.
        0x80000000u,                           // First above INT32_MAX.
        std::numeric_limits<uint32_t>::max(),  // All 32 bits set.
    };
    for (uint32_t partition : partitions) {
        for (uint32_t index : indexes) {
            const auto metadata = BSON("index" << static_cast<int64_t>(index));
            ASSERT_OK(dictionaries.addEntry(operationContext(), partition, metadata, index));
            assertEntry(dictionaries, partition, metadata, index);
        }
    }
    assertCount(dictionaries, /*expected=*/partitions.size() * indexes.size());
}

TEST_F(MetaDictionariesTest, PartitionLargerThanTwoBytes) {
    auto dictionaries = create();
    constexpr std::array<uint32_t, 2> invalidPartitions{
        65536u,  // 0x00010000: first invalid value; needs three bytes.
        std::numeric_limits<uint32_t>::max(),  // 0xffffffff: four bytes.
    };
    for (uint32_t partition : invalidPartitions) {
        ASSERT_EQ(dictionaries.addEntry(
                      operationContext(), partition, BSON("a" << 1), /*metadataIndex=*/0),
                  ErrorCodes::BadValue);
    }
    assertCount(dictionaries, /*expected=*/0);
}

TEST_F(MetaDictionariesTest, EntryAlreadyExists) {
    auto dictionaries = create();
    const auto metadata = BSON("a" << 1);
    ASSERT_OK(dictionaries.addEntry(
        operationContext(), /*timePartition=*/7, metadata, /*metadataIndex=*/0));
    ASSERT_EQ(dictionaries.addEntry(
                  operationContext(), /*timePartition=*/7, metadata, /*metadataIndex=*/1),
              ErrorCodes::KeyExists);
    assertEntry(dictionaries, /*partition=*/7, metadata, /*index=*/0);
    assertCount(dictionaries, /*expected=*/1);
}

TEST_F(MetaDictionariesTest, ExistingForwardWithMissingReverse) {
    auto dictionaries = create();
    const auto metadata = BSON("a" << 1);
    writeForwardEntry(dictionaries, /*partition=*/7, metadata, /*index=*/0);
    ASSERT_EQ(dictionaries.addEntry(
                  operationContext(), /*timePartition=*/7, metadata, /*metadataIndex=*/0),
              ErrorCodes::KeyExists);
    assertForwardEntry(dictionaries, /*partition=*/7, metadata, /*index=*/0);
    assertCounts(dictionaries, /*forward=*/1, /*reverse=*/0);
}

TEST_F(MetaDictionariesTest, ExistingReverseWithMissingForward) {
    auto dictionaries = create();
    const auto metadata = BSON("a" << 1);
    writeReverseEntry(dictionaries, /*partition=*/7, metadata, /*index=*/0);
    ASSERT_EQ(dictionaries.addEntry(
                  operationContext(), /*timePartition=*/7, metadata, /*metadataIndex=*/0),
              ErrorCodes::KeyExists);
    assertReverseEntry(dictionaries, /*partition=*/7, metadata, /*index=*/0);
    assertCounts(dictionaries, /*forward=*/0, /*reverse=*/1);
}

TEST_F(MetaDictionariesTest, RollbackFailedWriteAndRetry) {
    auto dictionaries = create();
    const auto existingMetadata = BSON("a" << 0);
    ASSERT_OK(dictionaries.addEntry(
        operationContext(), /*timePartition=*/7, existingMetadata, /*metadataIndex=*/0));
    {
        FailPointEnableBlock fail("failAfterFirstMetaDictionaryInsert");
        ASSERT_THROWS_CODE(dictionaries.addEntry(operationContext(),
                                                 /*timePartition=*/7,
                                                 BSON("a" << 1),
                                                 /*metadataIndex=*/1),
                           DBException,
                           ErrorCodes::OperationFailed);
    }
    assertEntry(dictionaries, /*partition=*/7, existingMetadata, /*index=*/0);
    assertCount(dictionaries, /*expected=*/1);
    ASSERT_OK(dictionaries.addEntry(
        operationContext(), /*timePartition=*/7, BSON("a" << 1), /*metadataIndex=*/1));
    assertEntry(dictionaries, /*partition=*/7, BSON("a" << 1), /*index=*/1);
    assertCount(dictionaries, /*expected=*/2);
}

TEST_F(MetaDictionariesTest, InsertRetriesWriteConflicts) {
    auto dictionaries = create();
    FailPointEnableBlock fail("failAfterFirstMetaDictionaryInsert",
                              FailPoint::ModeOptions{.mode = FailPoint::nTimes,
                                                     .val = 3,
                                                     .extra = BSON("writeConflict" << true)});
    ASSERT_OK(dictionaries.addEntry(
        operationContext(), /*timePartition=*/7, BSON("a" << 1), /*metadataIndex=*/0));
    ASSERT_EQ(fail.wait(3), 3);
    assertEntry(dictionaries, /*partition=*/7, BSON("a" << 1), /*index=*/0);
    assertCount(dictionaries, /*expected=*/1);
}

}  // namespace mongo::timeseries::storage
