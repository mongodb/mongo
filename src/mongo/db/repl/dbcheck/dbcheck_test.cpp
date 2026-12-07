// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/bson/bson_validate_gen.h"
#include "mongo/db/repl/dbcheck/dbcheck_test_fixture.h"
#include "mongo/db/repl/dbcheck/health_log.h"
#include "mongo/db/repl/dbcheck/health_log_gen.h"
#include "mongo/db/repl/dbcheck/health_log_interface.h"
#include "mongo/db/shard_role/shard_role.h"

#include <boost/optional/optional.hpp>

namespace mongo {

TEST_F(DbCheckTest, DbCheckHasherErrorsOnCollectionCheckTimeout) {
    auto opCtx = operationContext();
    std::vector<std::string> fieldNames = {"a"};

    createIndex(opCtx, BSON("a" << 1));
    insertDocs(opCtx, 0, 5000, fieldNames);

    auto params = createSecondaryIndexCheckParams(
        DbCheckValidationModeEnum::dataConsistencyAndMissingIndexKeysCheck,
        /*secondaryIndex=*/"");
    ASSERT_EQ(ErrorCodes::DbCheckSecondaryBatchTimeout,
              runHashForCollectionCheck(opCtx,
                                        docMinKey,
                                        docMaxKey,
                                        params,
                                        /*maxCount=*/std::numeric_limits<int64_t>::max(),
                                        /*maxBytes=*/std::numeric_limits<int64_t>::max(),
                                        /*deadlineOnSecondary=*/Date_t::now() - Milliseconds(1))
                  .code());
}

TEST_F(DbCheckTest, DbCheckHasherErrorsOnExtraIndexKeysCheckTimeout) {
    auto opCtx = operationContext();
    std::vector<std::string> fieldNames = {"a"};

    createIndex(opCtx, BSON("a" << 1));
    insertDocs(opCtx, 0, 5000, fieldNames);

    auto params = createSecondaryIndexCheckParams(
        DbCheckValidationModeEnum::dataConsistencyAndMissingIndexKeysCheck,
        /*secondaryIndex=*/"a_1");
    ASSERT_EQ(ErrorCodes::DbCheckSecondaryBatchTimeout,
              runHashForExtraIndexKeysCheck(opCtx,
                                            docMinKey,
                                            docMaxKey,
                                            docMaxKey,
                                            params,
                                            /*maxCount=*/std::numeric_limits<int64_t>::max(),
                                            /*maxBytes=*/std::numeric_limits<int64_t>::max(),
                                            /*deadlineOnSecondary=*/Date_t::now() - Milliseconds(1))
                  .code());
}

TEST_F(DbCheckTest, DbCheckHasherNoMissingKeys) {
    auto opCtx = operationContext();
    std::vector<std::string> fieldNames = {"a"};

    createIndex(opCtx, BSON("a" << 1));
    insertDocs(opCtx, 0, 10, fieldNames);

    auto params = createSecondaryIndexCheckParams(
        DbCheckValidationModeEnum::dataConsistencyAndMissingIndexKeysCheck,
        /*secondaryIndex=*/"");
    ASSERT_OK(runHashForCollectionCheck(opCtx, docMinKey, docMaxKey, params));

    // Shut down the health log writer so that the writes get flushed to the health log collection.
    auto service = getServiceContext();
    HealthLogInterface::get(service)->shutdown();

    // Verify that no error health log entries were logged.
    ASSERT_EQ(0, getNumDocsFoundInHealthLog(opCtx, errQuery));
}

TEST_F(DbCheckTest, DbCheckHasherMissingKeys) {
    auto opCtx = operationContext();
    std::vector<std::string> fieldNames = {"a"};

    createIndex(opCtx, BSON("a" << 1));
    insertDocs(opCtx, 0, 10, fieldNames);

    // Turn on failpoint.
    const auto numErrDocs = 5;
    insertDocsWithMissingIndexKeys(opCtx, 10, numErrDocs, fieldNames);

    auto params = createSecondaryIndexCheckParams(
        DbCheckValidationModeEnum::dataConsistencyAndMissingIndexKeysCheck,
        /*secondaryIndex=*/"");
    ASSERT_OK(runHashForCollectionCheck(opCtx, docMinKey, docMaxKey, params));

    // Shut down the health log writer so that the writes get flushed to the health log collection.
    auto service = getServiceContext();
    HealthLogInterface::get(service)->shutdown();

    // Verify that the correct number of health log error entries were logged.
    ASSERT_EQ(numErrDocs, getNumDocsFoundInHealthLog(opCtx, errQuery));
    ASSERT_EQ(numErrDocs, getNumDocsFoundInHealthLog(opCtx, missingKeyQuery));
}

TEST_F(DbCheckTest, DbCheckDocumentWithDuplicateFieldNames) {
    auto opCtx = operationContext();
    std::vector<std::string> fieldNames = {"a", "b", "c"};

    createIndex(opCtx, BSON("a" << 1));
    const auto numWarningDocs = 10;
    insertDocs(opCtx, /*startIdNum=*/0, numWarningDocs, fieldNames, /*duplicateFieldNames=*/true);

    auto params = createSecondaryIndexCheckParams(
        DbCheckValidationModeEnum::dataConsistencyAndMissingIndexKeysCheck,
        /*secondaryIndex=*/"",
        /*skipLookupForExtraKeys=*/false,
        BSONValidateModeEnum::kFull);
    ASSERT_OK(runHashForCollectionCheck(opCtx, docMinKey, docMaxKey, params));

    // Shut down the health log writer so that the writes get flushed to the health log collection.
    auto service = getServiceContext();
    HealthLogInterface::get(service)->shutdown();

    // Verify that the correct number of health log warning entries were logged.
    ASSERT_EQ(numWarningDocs, getNumDocsFoundInHealthLog(opCtx, BSONWarningQuery));
    ASSERT_EQ(numWarningDocs, getNumDocsFoundInHealthLog(opCtx, warningQuery));
    ASSERT_EQ(0, getNumDocsFoundInHealthLog(opCtx, errQuery));
}

TEST_F(DbCheckTest, DbCheckDocumentWithInvalidUuid) {
    auto opCtx = operationContext();
    std::vector<std::string> fieldNames = {"a", "b", "c"};

    createIndex(opCtx, BSON("a" << 1));
    const auto numWarningDocs = 1;
    insertInvalidUuid(opCtx, /*startIdNum=*/0, fieldNames);

    auto params = createSecondaryIndexCheckParams(
        DbCheckValidationModeEnum::dataConsistencyAndMissingIndexKeysCheck,
        /*secondaryIndex=*/"",
        /*skipLookupForExtraKeys=*/false,
        BSONValidateModeEnum::kFull);
    ASSERT_OK(runHashForCollectionCheck(opCtx, docMinKey, docMaxKey, params));

    // Shut down the health log writer so that the writes get flushed to the health log collection.
    auto service = getServiceContext();
    HealthLogInterface::get(service)->shutdown();

    // Verify that the correct number of health log warning entries were logged.
    ASSERT_EQ(numWarningDocs, getNumDocsFoundInHealthLog(opCtx, BSONWarningQuery));
    ASSERT_EQ(numWarningDocs, getNumDocsFoundInHealthLog(opCtx, warningQuery));
    ASSERT_EQ(0, getNumDocsFoundInHealthLog(opCtx, errQuery));
}

TEST_F(DbCheckTest, DbCheckStructurallyInvalidBsonIsValidatedInDataConsistencyMode) {
    auto opCtx = operationContext();
    std::vector<std::string> fieldNames = {"a"};
    insertDocs(opCtx, /*startIDNum=*/0, /*numDocs=*/1, fieldNames);

    // Replace the stored record with one whose string length field is corrupt, while keeping the
    // object size and trailing EOO intact so that constructing a BSONObj from it succeeds.
    {
        const auto goodObj = BSON("_id" << 0 << "s"
                                        << "abcd");
        std::vector<char> corrupt(goodObj.objdata(), goodObj.objdata() + goodObj.objsize());
        const auto lenOffset = goodObj["s"].value() - goodObj.objdata();
        const int32_t badLen = 0x7fffff00;
        memcpy(corrupt.data() + lenOffset, &badLen, sizeof(badLen));

        auto coll = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest::fromOpCtx(opCtx, kNss, AcquisitionPrerequisites::kWrite),
            MODE_IX);
        auto* rs = coll.getCollectionPtr()->getRecordStore();
        auto& ru = *shard_role_details::getRecoveryUnit(opCtx);
        auto record = rs->getCursor(opCtx, ru)->next();
        ASSERT_TRUE(record);
        WriteUnitOfWork wuow(opCtx);
        ASSERT_OK(rs->updateRecord(
            opCtx, ru, record->id, corrupt.data(), static_cast<int>(corrupt.size())));
        wuow.commit();
    }

    // Validation of the record must happen even when the stricter missing index keys check is not
    // requested.
    auto params = createSecondaryIndexCheckParams(DbCheckValidationModeEnum::dataConsistency,
                                                  /*secondaryIndex=*/"");
    ASSERT_OK(runHashForCollectionCheck(opCtx, docMinKey, docMaxKey, params));
    ASSERT_OK(runHashForCollectionCheck(opCtx, docMinKey, docMaxKey, boost::none));

    HealthLogInterface::get(getServiceContext())->shutdown();
    ASSERT_EQ(2, getNumDocsFoundInHealthLog(opCtx, BSONErrorQuery));
}

TEST_F(DbCheckClusteredCollectionTest, DbCheckIdRecordIdMismatch) {
    auto opCtx = operationContext();
    const auto coll = acquireCollection(
        opCtx,
        CollectionAcquisitionRequest::fromOpCtx(opCtx, kNss, AcquisitionPrerequisites::kWrite),
        MODE_IX);
    // The test fixture setUp() will make the collection a clustered collection.
    const auto& collection = coll.getCollectionPtr();
    ASSERT_TRUE(collection->isClustered());
    auto doc = BSON("_id" << 1 << "a" << 1);
    auto docToGenerateWrongRecordId = BSON("_id" << 2);
    auto mismatchedRecordId =
        uassertStatusOK(record_id_helpers::keyForDoc(docToGenerateWrongRecordId,
                                                     collection->getClusteredInfo()->getIndexSpec(),
                                                     collection->getDefaultCollator()));
    auto ts = Timestamp();
    WriteUnitOfWork wuow(opCtx);
    auto recordIdStatus =
        collection->getRecordStore()->insertRecord(opCtx,
                                                   *shard_role_details::getRecoveryUnit(opCtx),
                                                   mismatchedRecordId,
                                                   doc.objdata(),
                                                   doc.objsize(),
                                                   ts);
    wuow.commit();
    ASSERT_OK(recordIdStatus);

    auto params = createSecondaryIndexCheckParams(
        DbCheckValidationModeEnum::dataConsistencyAndMissingIndexKeysCheck,
        /*secondaryIndex=*/"",
        /*skipLookupForExtraKeys=*/false,
        BSONValidateModeEnum::kExtended);
    ASSERT_OK(runHashForCollectionCheck(opCtx, docMinKey, docMaxKey, params));
    // Shut down the health log writer so that the writes get flushed to the health log collection.
    auto service = getServiceContext();
    HealthLogInterface::get(service)->shutdown();
    ASSERT_EQ(1, getNumDocsFoundInHealthLog(opCtx, idRecordIdMismatchQuery));
    ASSERT_EQ(1, getNumDocsFoundInHealthLog(opCtx, errQuery));
}

TEST(DbCheckHelperTest, IsIndexOrderAndUniquenessPreservedCorrectOrder) {
    RecordId recordId1(1);
    RecordId recordId2(2);
    key_string::HeapBuilder keyString1(
        key_string::Version::kLatestVersion, BSON("a" << 1), Ordering::make(BSONObj()), recordId1);
    key_string::HeapBuilder keyString2(
        key_string::Version::kLatestVersion, BSON("a" << 2), Ordering::make(BSONObj()), recordId2);
    KeyStringEntry entry1(keyString1.release(), recordId1);
    KeyStringEntry entry2(keyString2.release(), recordId2);

    ASSERT_TRUE(isIndexOrderAndUniquenessPreserved(entry1, entry2, /*isUnique=*/false));
    ASSERT_TRUE(isIndexOrderAndUniquenessPreserved(entry1, entry2, /*isUnique=*/true));
}

TEST(DbCheckHelperTest, IsIndexOrderAndUniquenessPreservedKeyOrderViolation) {
    RecordId recordId1(1);
    RecordId recordId2(2);
    key_string::HeapBuilder keyString1(
        key_string::Version::kLatestVersion, BSON("a" << 2), Ordering::make(BSONObj()), recordId1);
    key_string::HeapBuilder keyString2(
        key_string::Version::kLatestVersion, BSON("a" << 1), Ordering::make(BSONObj()), recordId2);
    KeyStringEntry entry1(keyString1.release(), recordId1);
    KeyStringEntry entry2(keyString2.release(), recordId2);

    // The check should fail when the key order is violated regardless of index type and recordId.
    ASSERT_FALSE(isIndexOrderAndUniquenessPreserved(entry1, entry2, /*isUnique=*/false));
    ASSERT_FALSE(isIndexOrderAndUniquenessPreserved(entry1, entry2, /*isUnique=*/true));
}

TEST(DbCheckHelperTest, IsIndexOrderAndUniquenessPreservedSameKeyDifferentRecordId) {
    RecordId recordId1(1);
    RecordId recordId2(2);
    key_string::HeapBuilder keyString1(
        key_string::Version::kLatestVersion, BSON("a" << 1), Ordering::make(BSONObj()), recordId1);
    key_string::HeapBuilder keyString2(
        key_string::Version::kLatestVersion, BSON("a" << 1), Ordering::make(BSONObj()), recordId2);
    KeyStringEntry entry1(keyString1.release(), recordId1);
    KeyStringEntry entry2(keyString2.release(), recordId2);

    // The check should only fail when it is on unique index because unique index should not have
    // the same key string.
    ASSERT_TRUE(isIndexOrderAndUniquenessPreserved(entry1, entry2, /*isUnique=*/false));
    ASSERT_FALSE(isIndexOrderAndUniquenessPreserved(entry1, entry2, /*isUnique=*/true));
}

TEST(DbCheckHelperTest, IsIndexOrderAndUniquenessPreservedSameKeySameRecordId) {
    RecordId recordId1(1);
    RecordId recordId2(1);
    key_string::HeapBuilder keyString1(
        key_string::Version::kLatestVersion, BSON("a" << 1), Ordering::make(BSONObj()), recordId1);
    key_string::HeapBuilder keyString2(
        key_string::Version::kLatestVersion, BSON("a" << 1), Ordering::make(BSONObj()), recordId2);
    KeyStringEntry entry1(keyString1.release(), recordId1);
    KeyStringEntry entry2(keyString2.release(), recordId2);

    // The check should fail for both unique and non-unique indexes because (key string + recordId)
    // should always be unique.
    ASSERT_FALSE(isIndexOrderAndUniquenessPreserved(entry1, entry2, /*isUnique=*/false));
    ASSERT_FALSE(isIndexOrderAndUniquenessPreserved(entry1, entry2, /*isUnique=*/true));
}

}  // namespace mongo
