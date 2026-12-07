// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/query/compiler/ce/persistence/psame_staleness_tracker.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/oid.h"
#include "mongo/db/curop.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/op_debug.h"
#include "mongo/db/query/compiler/ce/persistence/psame_task.h"
#include "mongo/db/query/compiler/ce/persistence/refresh_collection_stats_task.h"
#include "mongo/db/query/compiler/ce/sampling/sampling_test_utils.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/server_options.h"
#include "mongo/db/shard_role/shard_catalog/catalog_test_fixture.h"
#include "mongo/db/shard_role/shard_catalog/collection_catalog.h"
#include "mongo/db/shard_role/shard_catalog/collection_options.h"
#include "mongo/unittest/tassert_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/uuid.h"
#include "mongo/util/version/releases.h"

#include <memory>
#include <stdexcept>
#include <vector>

namespace mongo {
namespace {

using ce::MockPSAMEQueue;
using ce::ScopedEnablePSAME;
using ::testing::_;
using ::testing::Return;
using ::testing::StrictMock;

class PSAMEStalenessTrackerTest : public CatalogTestFixture {
protected:
    void setUp() override {
        // (Generic FCV reference): PSAME is gated on the FCV-gated featureFlagPersistentStats.
        serverGlobalParams.mutableFCV.setVersion(multiversion::GenericFCV::kLatest);
        CatalogTestFixture::setUp();
    }
};

void insertDocs(OperationContext* opCtx,
                repl::StorageInterface* storage,
                const NamespaceString& nss,
                int numDocs) {
    std::vector<InsertStatement> docs;
    for (int i = 0; i < numDocs; ++i) {
        docs.emplace_back(BSON("_id" << OID::gen()));
    }
    ASSERT_OK(storage->insertDocuments(opCtx, nss, docs));
}

UUID createCollection(OperationContext* opCtx,
                      repl::StorageInterface* storage,
                      const NamespaceString& nss,
                      int numDocs) {
    ASSERT_OK(storage->createCollection(opCtx, nss, CollectionOptions()));
    insertDocs(opCtx, storage, nss, numDocs);
    return CollectionCatalog::get(opCtx)->lookupUUIDByNSS(opCtx, nss).value();
}

void recordInserts(PSAMEStalenessTracker& tracker,
                   OperationContext* opCtx,
                   const NamespaceString& nss,
                   long long numDocs) {
    OpDebug& opDebug = CurOp::get(opCtx)->debug();
    opDebug.getAdditiveMetrics().ninserted = numDocs;
    tracker.onWrite(opCtx, nss, opDebug);
}

testing::Matcher<std::unique_ptr<PSAMETask>> IsRefreshOf(const UUID& collectionUuid) {
    return testing::Pointee(
        testing::WhenDynamicCastTo<const RefreshCollectionStatsTask&>(testing::Property(
            "collectionUuid", &RefreshCollectionStatsTask::collectionUuid, collectionUuid)));
}

TEST_F(PSAMEStalenessTrackerTest, SchedulesARefreshOnceMoreThanATenthOfTheCollectionIsWritten) {
    ScopedEnablePSAME psameEnabled;
    const auto nss = NamespaceString::createNamespaceString_forTest("TestDB", "Coll");
    const UUID uuid = createCollection(operationContext(), storageInterface(), nss, 100);
    StrictMock<MockPSAMEQueue> psameQueue;
    PSAMEStalenessTracker tracker(psameQueue);

    recordInserts(tracker, operationContext(), nss, 10);

    EXPECT_CALL(psameQueue, tryPush(IsRefreshOf(uuid))).WillOnce(Return(true));
    recordInserts(tracker, operationContext(), nss, 1);
}

TEST_F(PSAMEStalenessTrackerTest, TracksEachCollectionSeparately) {
    ScopedEnablePSAME psameEnabled;
    const auto first = NamespaceString::createNamespaceString_forTest("TestDB", "First");
    const auto second = NamespaceString::createNamespaceString_forTest("TestDB", "Second");
    createCollection(operationContext(), storageInterface(), first, 100);
    const UUID secondUuid = createCollection(operationContext(), storageInterface(), second, 100);
    StrictMock<MockPSAMEQueue> psameQueue;
    PSAMEStalenessTracker tracker(psameQueue);

    recordInserts(tracker, operationContext(), first, 10);
    recordInserts(tracker, operationContext(), second, 10);

    EXPECT_CALL(psameQueue, tryPush(IsRefreshOf(secondUuid))).WillOnce(Return(true));
    recordInserts(tracker, operationContext(), second, 1);
}

TEST_F(PSAMEStalenessTrackerTest, MeasuresStalenessAgainstTheDocsTheCollectionHadWhenFirstTracked) {
    ScopedEnablePSAME psameEnabled;
    const auto nss = NamespaceString::createNamespaceString_forTest("TestDB", "Coll");
    const UUID uuid = createCollection(operationContext(), storageInterface(), nss, 100);
    StrictMock<MockPSAMEQueue> psameQueue;
    PSAMEStalenessTracker tracker(psameQueue);

    recordInserts(tracker, operationContext(), nss, 1);
    insertDocs(operationContext(), storageInterface(), nss, 100);

    EXPECT_CALL(psameQueue, tryPush(IsRefreshOf(uuid))).WillOnce(Return(true));
    recordInserts(tracker, operationContext(), nss, 10);
}

TEST_F(PSAMEStalenessTrackerTest, ResetsTheDocsWrittenOnceItSchedulesARefresh) {
    ScopedEnablePSAME psameEnabled;
    const auto nss = NamespaceString::createNamespaceString_forTest("TestDB", "Coll");
    const UUID uuid = createCollection(operationContext(), storageInterface(), nss, 100);
    StrictMock<MockPSAMEQueue> psameQueue;
    PSAMEStalenessTracker tracker(psameQueue);

    EXPECT_CALL(psameQueue, tryPush(IsRefreshOf(uuid))).WillOnce(Return(true));
    recordInserts(tracker, operationContext(), nss, 11);
    recordInserts(tracker, operationContext(), nss, 10);

    EXPECT_CALL(psameQueue, tryPush(IsRefreshOf(uuid))).WillOnce(Return(true));
    recordInserts(tracker, operationContext(), nss, 1);
}

TEST_F(PSAMEStalenessTrackerTest, ResetsTheDocsWrittenEvenWhenThePSAMEQueueDropsTheRefresh) {
    ScopedEnablePSAME psameEnabled;
    const auto nss = NamespaceString::createNamespaceString_forTest("TestDB", "Coll");
    const UUID uuid = createCollection(operationContext(), storageInterface(), nss, 100);
    StrictMock<MockPSAMEQueue> psameQueue;
    PSAMEStalenessTracker tracker(psameQueue);

    EXPECT_CALL(psameQueue, tryPush(IsRefreshOf(uuid))).WillOnce(Return(false));
    recordInserts(tracker, operationContext(), nss, 11);
    recordInserts(tracker, operationContext(), nss, 10);
}

TEST_F(PSAMEStalenessTrackerTest, MeasuresStalenessAgainstTheDocsTheCollectionHadAtTheLastRefresh) {
    ScopedEnablePSAME psameEnabled;
    const auto nss = NamespaceString::createNamespaceString_forTest("TestDB", "Coll");
    const UUID uuid = createCollection(operationContext(), storageInterface(), nss, 100);
    StrictMock<MockPSAMEQueue> psameQueue;
    PSAMEStalenessTracker tracker(psameQueue);

    recordInserts(tracker, operationContext(), nss, 1);
    insertDocs(operationContext(), storageInterface(), nss, 100);
    EXPECT_CALL(psameQueue, tryPush(IsRefreshOf(uuid))).WillOnce(Return(true));
    recordInserts(tracker, operationContext(), nss, 10);
    recordInserts(tracker, operationContext(), nss, 20);

    EXPECT_CALL(psameQueue, tryPush(IsRefreshOf(uuid))).WillOnce(Return(true));
    recordInserts(tracker, operationContext(), nss, 1);
}

TEST_F(PSAMEStalenessTrackerTest, KeepsCountingWithoutSchedulingWhilePSAMEIsDisabled) {
    const auto nss = NamespaceString::createNamespaceString_forTest("TestDB", "Coll");
    const UUID uuid = createCollection(operationContext(), storageInterface(), nss, 100);
    StrictMock<MockPSAMEQueue> psameQueue;
    PSAMEStalenessTracker tracker(psameQueue);

    {
        ScopedEnablePSAME psameDisabled(/*automationEnabled=*/false);
        recordInserts(tracker, operationContext(), nss, 11);
        recordInserts(tracker, operationContext(), nss, 6);
    }

    ScopedEnablePSAME psameEnabled;
    recordInserts(tracker, operationContext(), nss, 4);

    EXPECT_CALL(psameQueue, tryPush(IsRefreshOf(uuid))).WillOnce(Return(true));
    recordInserts(tracker, operationContext(), nss, 1);
}

TEST_F(PSAMEStalenessTrackerTest, DoesNotScheduleRefreshesWhileTheFCVIsUninitialized) {
    ScopedEnablePSAME psameEnabled;
    const auto nss = NamespaceString::createNamespaceString_forTest("TestDB", "Coll");
    createCollection(operationContext(), storageInterface(), nss, 10);
    StrictMock<MockPSAMEQueue> psameQueue;
    PSAMEStalenessTracker tracker(psameQueue);

    serverGlobalParams.mutableFCV.reset();
    unittest::TassertGuard noTasserts(/*expected=*/0);
    recordInserts(tracker, operationContext(), nss, 2);
}

TEST_F(PSAMEStalenessTrackerTest, IgnoresWritesToUnreplicatedCollections) {
    ScopedEnablePSAME psameEnabled;
    const auto nss = NamespaceString::createNamespaceString_forTest("local", "Coll");
    createCollection(operationContext(), storageInterface(), nss, 10);
    StrictMock<MockPSAMEQueue> psameQueue;
    PSAMEStalenessTracker tracker(psameQueue);

    recordInserts(tracker, operationContext(), nss, 2);
}

TEST_F(PSAMEStalenessTrackerTest, IgnoresWritesToACollectionThatDoesNotExist) {
    ScopedEnablePSAME psameEnabled;
    StrictMock<MockPSAMEQueue> psameQueue;
    PSAMEStalenessTracker tracker(psameQueue);

    recordInserts(tracker,
                  operationContext(),
                  NamespaceString::createNamespaceString_forTest("TestDB", "Coll"),
                  10);
}

TEST_F(PSAMEStalenessTrackerTest, NeverThrows) {
    ScopedEnablePSAME psameEnabled;
    const auto nss = NamespaceString::createNamespaceString_forTest("TestDB", "Coll");
    createCollection(operationContext(), storageInterface(), nss, 10);
    StrictMock<MockPSAMEQueue> psameQueue;
    PSAMEStalenessTracker tracker(psameQueue);

    EXPECT_CALL(psameQueue, tryPush(_)).WillOnce([](std::unique_ptr<PSAMETask>) -> bool {
        throw std::runtime_error("Failed to push");
    });
    recordInserts(tracker, operationContext(), nss, 2);
    recordInserts(tracker, operationContext(), nss, 1);
}

}  // namespace
}  // namespace mongo
