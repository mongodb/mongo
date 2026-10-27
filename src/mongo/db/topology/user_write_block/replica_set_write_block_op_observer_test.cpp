// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

// Exercises ReplicaSetWriteBlockOpObserver together with ReplicaSetWriteBlockState: replica-set
// write blocking, optional replica-set deletion blocking, bypass, internal DB exemptions, and
// <db>.system.profile. Helpers split insert/update from delete so range (fromMigrate) and TTL
// (direct client) delete paths can be tested separately.

#include "mongo/db/topology/user_write_block/replica_set_write_block_op_observer.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/crypto/encryption_fields_gen.h"
#include "mongo/db/auth/authorization_session.h"
#include "mongo/db/client.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/index_builds/index_builds_common.h"
#include "mongo/db/op_observer/op_observer_util.h"
#include "mongo/db/repl/member_state.h"
#include "mongo/db/repl/repl_settings.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/replication_coordinator_mock.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/repl/storage_interface_mock.h"
#include "mongo/db/service_context_d_test_fixture.h"
#include "mongo/db/service_context_test_fixture.h"
#include "mongo/db/shard_role/ddl/create_gen.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/shard_catalog/clustered_collection_options_gen.h"
#include "mongo/db/shard_role/shard_catalog/collection_mock.h"
#include "mongo/db/shard_role/shard_catalog/collection_operation_source.h"
#include "mongo/db/shard_role/shard_catalog/create_collection.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/storage_engine_mock.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/db/timeseries/timeseries_gen.h"
#include "mongo/db/topology/user_write_block/global_user_write_block_state.h"
#include "mongo/db/topology/user_write_block/replica_set_write_block_bypass.h"
#include "mongo/db/topology/user_write_block/replica_set_write_block_state.h"
#include "mongo/db/topology/user_write_block/replica_set_writes_critical_section_document_gen.h"
#include "mongo/db/topology/user_write_block/writes_recoverable_critical_section_service.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/str.h"

#include <memory>
#include <string_view>

#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>

namespace mongo {
namespace {

struct DirectClientSetter {
    explicit DirectClientSetter(Client* client) : _client(client) {
        _client->setInDirectClient(true);
    }
    ~DirectClientSetter() {
        _client->setInDirectClient(false);
    }

private:
    Client* _client;
};

CreateCommand createCommandForTest(std::string_view nss) {
    return CreateCommand(NamespaceString::createNamespaceString_forTest(nss));
}

class PauseAutoCompactThrowsStorageEngine final : public StorageEngineMock {
public:
    Status tryPauseAutoCompactForReplicaSetWritesBlock(OperationContext*) override {
        ++_attempts;
        uasserted(ErrorCodes::ObjectIsBusy, "auto-compact reconfigure is busy");
    }

    int attempts() const {
        return _attempts;
    }

private:
    int _attempts = 0;
};

class ReplicaSetWriteBlockSecondaryOpObserverTest : public ServiceContextTest {
public:
    void setUp() override {
        ServiceContextTest::setUp();

        auto* service = getServiceContext();
        auto storageEngine = std::make_unique<PauseAutoCompactThrowsStorageEngine>();
        _storageEngine = storageEngine.get();
        service->setStorageEngine(std::move(storageEngine));

        repl::ReplSettings settings;
        settings.setReplSetString("mySet/node1:12345");
        auto replCoord = std::make_unique<repl::ReplicationCoordinatorMock>(service, settings);
        _replCoord = replCoord.get();
        repl::ReplicationCoordinator::set(service, std::move(replCoord));
        ASSERT_OK(_replCoord->setFollowerMode(repl::MemberState::RS_SECONDARY));
    }

protected:
    PauseAutoCompactThrowsStorageEngine* storageEngine() const {
        return _storageEngine;
    }

private:
    PauseAutoCompactThrowsStorageEngine* _storageEngine;
    repl::ReplicationCoordinatorMock* _replCoord;
};

// Primary on a replset mock so canAcceptWritesFor is true and the op observer applies checks.
class ReplicaSetWriteBlockOpObserverTest : public ServiceContextMongoDTest {
public:
    void setUp() override {
        ServiceContextMongoDTest::setUp();

        auto service = getServiceContext();
        auto opCtx = cc().makeOperationContext();
        repl::StorageInterface::set(service, std::make_unique<repl::StorageInterfaceMock>());

        // Set up ReplicationCoordinator and create oplog.
        repl::ReplicationCoordinator::set(
            service,
            std::make_unique<repl::ReplicationCoordinatorMock>(service, createReplSettings()));
        repl::createOplog(opCtx.get());

        // Ensure that we are primary.
        auto replCoord = repl::ReplicationCoordinator::get(opCtx.get());
        ASSERT_OK(replCoord->setFollowerMode(repl::MemberState::RS_PRIMARY));

        ASSERT_OK(createCollection(opCtx.get(), createCommandForTest("userDB.coll")));
        ASSERT_OK(createCollection(opCtx.get(), createCommandForTest("userDB.system.profile")));
        ASSERT_OK(createCollection(opCtx.get(), createCommandForTest("admin.coll")));
        ASSERT_OK(createCollection(opCtx.get(), createCommandForTest("admin.collForRename")));
        ASSERT_OK(createCollection(opCtx.get(), createCommandForTest("local.coll")));
        ASSERT_OK(createCollection(opCtx.get(), createCommandForTest("config.coll")));
        ASSERT_OK(createCollection(
            opCtx.get(),
            CreateCommand(NamespaceString::kReplicaSetWritesCriticalSectionsNamespace)));
    }

protected:
    // Ensure that insert and update ops with the given opCtx on the given namespace will succeed or
    // fail depending on the value of shouldSucceed.
    void runInsertAndUpdate(OperationContext* opCtx,
                            const NamespaceString& nss,
                            bool fromMigrate,
                            bool shouldSucceed) {
        ASSERT(nss.isValid());

        AutoGetCollection autoColl(opCtx, nss, MODE_IX);
        if (!autoColl)
            FAIL(std::string(str::stream()
                             << "Collection " << nss.toStringForErrorMsg() << " doesn't exist"));

        ReplicaSetWriteBlockOpObserver opObserver;
        std::vector<InsertStatement> inserts;
        const auto criteria = BSON("_id" << 0);
        const auto preImageDoc = criteria;
        CollectionUpdateArgs collectionUpdateArgs{preImageDoc};
        collectionUpdateArgs.criteria = criteria;
        collectionUpdateArgs.source =
            fromMigrate ? OperationSource::kFromMigrate : OperationSource::kStandard;
        OplogUpdateEntryArgs updateArgs(&collectionUpdateArgs, *autoColl);
        if (shouldSucceed) {
            try {
                opObserver.onInserts(opCtx,
                                     *autoColl,
                                     inserts.begin(),
                                     inserts.end(),
                                     /*recordIds*/ {},
                                     /*fromMigrate=*/std::vector<bool>(inserts.size(), fromMigrate),
                                     /*defaultFromMigrate=*/fromMigrate);
                opObserver.onUpdate(opCtx, updateArgs);
            } catch (...) {
                // The test fails, log the failure through the ASSERT_OK machinary
                ASSERT_OK(exceptionToStatus());
            }
        } else {
            ASSERT_THROWS(
                opObserver.onInserts(opCtx,
                                     *autoColl,
                                     inserts.begin(),
                                     inserts.end(),
                                     /*recordIds*/ {},
                                     /*fromMigrate=*/std::vector<bool>(inserts.size(), fromMigrate),
                                     /*defaultFromMigrate=*/fromMigrate),
                AssertionException);
            ASSERT_THROWS(opObserver.onUpdate(opCtx, updateArgs), AssertionException);
        }
    }

    // Ensure that delete ops with the given opCtx on the given namespace will succeed or fail
    // depending on the value of shouldSucceed.
    void runDelete(OperationContext* opCtx,
                   const NamespaceString& nss,
                   bool useDirectClient,
                   bool fromMigrate,
                   bool shouldSucceed) {
        ASSERT(nss.isValid());
        AutoGetCollection autoColl(opCtx, nss, MODE_IX);
        if (!autoColl)
            FAIL(fmt::format("Collection {} doesn't exist", nss.toStringForErrorMsg()));

        ReplicaSetWriteBlockOpObserver opObserver;
        const auto preImageDoc = BSON("_id" << 0);
        const auto& documentKey = getDocumentKey(*autoColl, preImageDoc);
        OplogDeleteEntryArgs deleteArgs;
        deleteArgs.fromMigrate = fromMigrate;

        const auto invokeDelete = [&] {
            opObserver.onDelete(opCtx, *autoColl, StmtId(), preImageDoc, documentKey, deleteArgs);
        };

        boost::optional<DirectClientSetter> directClient;
        if (useDirectClient)
            directClient.emplace(opCtx->getClient());
        if (shouldSucceed) {
            ASSERT_DOES_NOT_THROW(invokeDelete());
        } else {
            ASSERT_THROWS_CODE(
                invokeDelete(), AssertionException, ErrorCodes::ReplicaSetWritesBlocked);
        }
    }

    void insertDocument(OperationContext* opCtx, const NamespaceString& nss, const BSONObj& doc) {
        auto coll = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest(nss,
                                         PlacementConcern{boost::none, ShardVersion::UNTRACKED()},
                                         repl::ReadConcernArgs::get(opCtx),
                                         AcquisitionPrerequisites::kWrite),
            MODE_IX);
        WriteUnitOfWork wuow(opCtx);
        ASSERT_OK(Helpers::insert(opCtx, coll.getCollectionPtr(), doc));
        wuow.commit();
    }

    void updateReplicaSetWriteBlockCriticalSection(OperationContext* opCtx, bool allowDeletions) {
        const auto nss = NamespaceString::kReplicaSetWritesCriticalSectionsNamespace;
        AutoGetCollection autoColl(opCtx, nss, MODE_IX);
        ASSERT(autoColl) << "Collection " << nss.toStringForErrorMsg() << " doesn't exist";

        ReplicaSetWriteBlockingCriticalSectionDocument doc(
            UserWritesRecoverableCriticalSectionService::kBlockReplicaSetWritesNamespace);
        doc.setEnabled(true);
        doc.setAllowDeletions(allowDeletions);
        doc.setReplicaSetWritesBlockReason(ReplicaSetWritesBlockReasonEnum::kInsufficientDiskSpace);
        const auto updatedDoc = doc.toBSON();
        const auto criteria = updatedDoc["_id"].wrap();
        CollectionUpdateArgs updateArgs{criteria};
        updateArgs.criteria = criteria;
        updateArgs.update = BSON("$set" << BSON("allowDeletions" << allowDeletions));
        updateArgs.updatedDoc = updatedDoc;

        WriteUnitOfWork wuow(opCtx);
        ReplicaSetWriteBlockOpObserver opObserver;
        OplogUpdateEntryArgs oplogUpdateArgs(&updateArgs, *autoColl);
        opObserver.onUpdate(opCtx, oplogUpdateArgs);
        wuow.commit();
    }

    void insertReplicaSetWriteBlockCriticalSection(OperationContext* opCtx, bool allowDeletions) {
        ReplicaSetWriteBlockingCriticalSectionDocument doc(
            UserWritesRecoverableCriticalSectionService::kBlockReplicaSetWritesNamespace);
        doc.setEnabled(true);
        doc.setAllowDeletions(allowDeletions);
        doc.setReplicaSetWritesBlockReason(ReplicaSetWritesBlockReasonEnum::kInsufficientDiskSpace);
        insertDocument(
            opCtx, NamespaceString::kReplicaSetWritesCriticalSectionsNamespace, doc.toBSON());
    }

    void notifyReplicaSetWriteBlockRollback(OperationContext* opCtx) {
        OpObserver::RollbackObserverInfo rbInfo{
            .numberOfEntriesObserved = 1,
            .rollbackNamespaces =
                {
                    NamespaceString::kReplicaSetWritesCriticalSectionsNamespace,
                },
        };
        ReplicaSetWriteBlockOpObserver opObserver;
        opObserver.onReplicationRollback(opCtx, rbInfo);
    }

    void runStartIndexBuild(OperationContext* opCtx,
                            const NamespaceString& nss,
                            bool shouldSucceed) {
        AutoGetCollection autoColl(opCtx, nss, MODE_IS);
        ASSERT(autoColl) << "Collection " << nss.toStringForErrorMsg() << " doesn't exist";
        const UUID collUUID = (*autoColl)->uuid();

        ReplicaSetWriteBlockOpObserver opObserver;
        if (shouldSucceed) {
            ASSERT_DOES_NOT_THROW(opObserver.onStartIndexBuild(opCtx,
                                                               nss,
                                                               collUUID,
                                                               UUID::gen(),
                                                               {},
                                                               false /* fromMigrate */,
                                                               false /* isTimeseries */));
        } else {
            ASSERT_THROWS_CODE(opObserver.onStartIndexBuild(opCtx,
                                                            nss,
                                                            collUUID,
                                                            UUID::gen(),
                                                            {},
                                                            false /* fromMigrate */,
                                                            false /* isTimeseries */),
                               AssertionException,
                               ErrorCodes::ReplicaSetWritesBlocked);
        }
    }

    void runStartIndexBuildSinglePhase(OperationContext* opCtx,
                                       const NamespaceString& nss,
                                       bool shouldSucceed) {
        ReplicaSetWriteBlockOpObserver opObserver;
        if (shouldSucceed) {
            ASSERT_DOES_NOT_THROW(opObserver.onStartIndexBuildSinglePhase(opCtx, nss));
        } else {
            ASSERT_THROWS_CODE(opObserver.onStartIndexBuildSinglePhase(opCtx, nss),
                               AssertionException,
                               ErrorCodes::ReplicaSetWritesBlocked);
        }
    }

private:
    repl::ReplSettings createReplSettings() {
        repl::ReplSettings settings;
        settings.setOplogSizeBytes(5 * 1024 * 1024);
        settings.setReplSetString("mySet/node1:12345");
        return settings;
    }
};

TEST_F(ReplicaSetWriteBlockSecondaryOpObserverTest,
       AutoCompactPauseMakesOneNonBlockingAttemptOnSecondary) {
    auto opCtx = cc().makeOperationContext();
    CollectionMock collection(NamespaceString::kReplicaSetWritesCriticalSectionsNamespace);

    ReplicaSetWriteBlockingCriticalSectionDocument doc(
        UserWritesRecoverableCriticalSectionService::kBlockReplicaSetWritesNamespace);
    doc.setEnabled(true);
    doc.setAllowDeletions(false);
    doc.setReplicaSetWritesBlockReason(ReplicaSetWritesBlockReasonEnum::kInsufficientDiskSpace);
    const auto updatedDoc = doc.toBSON();
    const auto criteria = updatedDoc["_id"].wrap();
    CollectionUpdateArgs collectionUpdateArgs{criteria};
    collectionUpdateArgs.criteria = criteria;
    collectionUpdateArgs.update = BSON("$set" << BSON("allowDeletions" << false));
    collectionUpdateArgs.updatedDoc = updatedDoc;

    ReplicaSetWriteBlockOpObserver opObserver;
    CollectionPtr collectionPtr(&collection);
    OplogUpdateEntryArgs updateArgs(&collectionUpdateArgs, collectionPtr);
    // Stands in for the collection acquisition the oplog applier holds across the commit handler.
    Lock::GlobalLock globalLock(opCtx.get(), MODE_IX);
    WriteUnitOfWork wuow(opCtx.get());
    opObserver.onUpdate(opCtx.get(), updateArgs);

    // A transient pause failure must not prevent the replicated update from committing. The
    // secondary makes only one non-blocking attempt from the oplog-apply commit callback.
    ASSERT_DOES_NOT_THROW(wuow.commit());
    ASSERT_EQ(1, storageEngine()->attempts());
    ASSERT_TRUE(ReplicaSetWriteBlockState::get(opCtx.get())->isReplicaSetWriteBlockingEnabled());
    ASSERT_TRUE(
        ReplicaSetWriteBlockState::get(opCtx.get())->isReplicaSetDeletionsBlockingEnabled());
}

TEST_F(ReplicaSetWriteBlockOpObserverTest, ReplicaSetWriteAndDeletionBlockingDisabledNoBypass) {
    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock(opCtx.get(), MODE_IX);

    // Disable blocking and ensure bypass is disabled.
    auto* rsBlock = ReplicaSetWriteBlockState::get(opCtx.get());
    rsBlock->disableReplicaSetWriteBlocking();
    rsBlock->disableReplicaSetDeletionsBlocking();
    ASSERT(!ReplicaSetWriteBlockBypass::get(opCtx.get()).isEnabled());

    const auto runWrites = [&](const NamespaceString& nss) {
        runInsertAndUpdate(opCtx.get(), nss, false /* fromMigrate */, true /* shouldSucceed */);
        runDelete(opCtx.get(),
                  nss,
                  false /* useDirectClient */,
                  false /* fromMigrate */,
                  true /* shouldSucceed */);
    };

    // Ensure writes succeed
    runWrites(NamespaceString::createNamespaceString_forTest("userDB.coll"));
    runWrites(NamespaceString::createNamespaceString_forTest("admin.coll"));
    runWrites(NamespaceString::createNamespaceString_forTest("local.coll"));
    runWrites(NamespaceString::createNamespaceString_forTest("config.coll"));

    // Ensure range deletions and TTL deletions succeed.
    const auto userColl = NamespaceString::createNamespaceString_forTest("userDB.coll");
    runDelete(opCtx.get(), userColl, false, true /* fromMigrate */, true /* shouldSucceed */);
    runDelete(opCtx.get(),
              userColl,
              true /* useDirectClient */,
              false /* fromMigrate */,
              true /* shouldSucceed */);
}

// Write blocking disabled but bypass on: all tested namespaces should still succeed.
TEST_F(ReplicaSetWriteBlockOpObserverTest, ReplicaSetWriteAndDeletionBlockingDisabledWithBypass) {
    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock(opCtx.get(), MODE_IX);

    // Disable blocking and ensure bypass is enabled
    auto* rsBlock = ReplicaSetWriteBlockState::get(opCtx.get());
    rsBlock->disableReplicaSetWriteBlocking();
    rsBlock->disableReplicaSetDeletionsBlocking();
    auto authSession = AuthorizationSession::get(opCtx->getClient());
    authSession->grantInternalAuthorization();
    ASSERT(authSession->mayBypassReplicaSetWritesBlocking());

    ReplicaSetWriteBlockBypass::get(opCtx.get()).setFromMetadata(opCtx.get(), {});
    ASSERT(ReplicaSetWriteBlockBypass::get(opCtx.get()).isEnabled());

    const auto runWrites = [&](const NamespaceString& nss) {
        runInsertAndUpdate(opCtx.get(), nss, false /* fromMigrate */, true /* shouldSucceed */);
        runDelete(opCtx.get(),
                  nss,
                  false /* useDirectClient */,
                  false /* fromMigrate */,
                  true /* shouldSucceed */);
    };

    // Ensure writes succeed.
    runWrites(NamespaceString::createNamespaceString_forTest("userDB.coll"));
    runWrites(NamespaceString::createNamespaceString_forTest("admin.coll"));
    runWrites(NamespaceString::createNamespaceString_forTest("local.coll"));
    runWrites(NamespaceString::createNamespaceString_forTest("config.coll"));

    // Ensure range deletions and TTL deletions succeed.
    const auto userColl = NamespaceString::createNamespaceString_forTest("userDB.coll");
    runDelete(opCtx.get(), userColl, false, true /* fromMigrate */, true /* shouldSucceed */);
    runDelete(opCtx.get(),
              userColl,
              true /* useDirectClient */,
              false /* fromMigrate */,
              true /* shouldSucceed */);
}

TEST_F(ReplicaSetWriteBlockOpObserverTest,
       UpdatingAllowDeletionsChangesOnlyDeletionBlockingAndDoesNotReenableWrites) {
    auto opCtx = cc().makeOperationContext();
    auto* rsBlock = ReplicaSetWriteBlockState::get(opCtx.get());
    {
        Lock::GlobalLock lock(opCtx.get(), MODE_IX);
        rsBlock->disableReplicaSetWriteBlocking();
        rsBlock->disableReplicaSetDeletionsBlocking();
    }

    // An update that disallows deletions leaves writes blocking active while enabling deletion
    // blocking.
    updateReplicaSetWriteBlockCriticalSection(opCtx.get(), false /* allowDeletions */);
    {
        Lock::GlobalLock lock(opCtx.get(), MODE_IX);
        ASSERT_TRUE(rsBlock->isReplicaSetWriteBlockingEnabled());
        ASSERT_TRUE(rsBlock->isReplicaSetDeletionsBlockingEnabled());
    }

    BSONObjBuilder beforeBuilder;
    rsBlock->appendReplicaSetWritesBlockCounters(beforeBuilder);
    const auto before =
        beforeBuilder.obj()
            .getObjectField("replicaSetWritesBlockCounters")["InsufficientDiskSpace"]
            .safeNumberLong();

    // An allowDeletions-only update must leave write blocking active while allowing deletions.
    updateReplicaSetWriteBlockCriticalSection(opCtx.get(), true /* allowDeletions */);
    {
        Lock::GlobalLock lock(opCtx.get(), MODE_IX);
        ASSERT_TRUE(rsBlock->isReplicaSetWriteBlockingEnabled());
        ASSERT_FALSE(rsBlock->isReplicaSetDeletionsBlockingEnabled());
    }

    BSONObjBuilder afterBuilder;
    rsBlock->appendReplicaSetWritesBlockCounters(afterBuilder);
    const auto after = afterBuilder.obj()
                           .getObjectField("replicaSetWritesBlockCounters")["InsufficientDiskSpace"]
                           .safeNumberLong();
    ASSERT_EQ(after, before + 1);
}

TEST_F(ReplicaSetWriteBlockOpObserverTest,
       RollbackReblocksDeletionsWhenAllowDeletionsUpdateToTrueIsRolledBack) {
    auto opCtx = cc().makeOperationContext();
    insertReplicaSetWriteBlockCriticalSection(opCtx.get(), false /* allowDeletions */);

    auto* rsBlock = ReplicaSetWriteBlockState::get(opCtx.get());
    {
        Lock::GlobalLock lock(opCtx.get(), MODE_IX);
        rsBlock->enableReplicaSetWriteBlocking(
            ReplicaSetWritesBlockReasonEnum::kInsufficientDiskSpace);
        // Simulate the in-memory result of a false-to-true update that is subsequently rolled
        // back: the durable document still disallows deletions, and the OpObserver counter bump
        // from that update has already been applied.
        rsBlock->incrementReplicaSetWritesBlockCounter(
            ReplicaSetWritesBlockReasonEnum::kInsufficientDiskSpace);
        rsBlock->disableReplicaSetDeletionsBlocking();
    }

    BSONObjBuilder beforeBuilder;
    rsBlock->appendReplicaSetWritesBlockCounters(beforeBuilder);
    const auto before =
        beforeBuilder.obj()
            .getObjectField("replicaSetWritesBlockCounters")["InsufficientDiskSpace"]
            .safeNumberLong();
    ASSERT_EQ(before, 2);

    notifyReplicaSetWriteBlockRollback(opCtx.get());

    {
        Lock::GlobalLock lock(opCtx.get(), MODE_IX);
        ASSERT_TRUE(rsBlock->isReplicaSetWriteBlockingEnabled());
        ASSERT_TRUE(rsBlock->isReplicaSetDeletionsBlockingEnabled());
    }

    BSONObjBuilder afterBuilder;
    rsBlock->appendReplicaSetWritesBlockCounters(afterBuilder);
    const auto after = afterBuilder.obj()
                           .getObjectField("replicaSetWritesBlockCounters")["InsufficientDiskSpace"]
                           .safeNumberLong();
    ASSERT_EQ(after, 2);
}

TEST_F(ReplicaSetWriteBlockOpObserverTest,
       RollbackAllowsDeletionsWhenAllowDeletionsUpdateToFalseIsRolledBack) {
    auto opCtx = cc().makeOperationContext();
    insertReplicaSetWriteBlockCriticalSection(opCtx.get(), true /* allowDeletions */);

    auto* rsBlock = ReplicaSetWriteBlockState::get(opCtx.get());
    {
        Lock::GlobalLock lock(opCtx.get(), MODE_IX);
        rsBlock->enableReplicaSetWriteBlocking(
            ReplicaSetWritesBlockReasonEnum::kInsufficientDiskSpace);
        // Simulate the in-memory result of a true-to-false update that is subsequently rolled
        // back: the durable document still allows deletions, and the OpObserver counter bump
        // from that update has already been applied.
        rsBlock->incrementReplicaSetWritesBlockCounter(
            ReplicaSetWritesBlockReasonEnum::kInsufficientDiskSpace);
        rsBlock->enableReplicaSetDeletionsBlocking();
    }

    BSONObjBuilder beforeBuilder;
    rsBlock->appendReplicaSetWritesBlockCounters(beforeBuilder);
    const auto before =
        beforeBuilder.obj()
            .getObjectField("replicaSetWritesBlockCounters")["InsufficientDiskSpace"]
            .safeNumberLong();
    ASSERT_EQ(before, 2);

    notifyReplicaSetWriteBlockRollback(opCtx.get());

    {
        Lock::GlobalLock lock(opCtx.get(), MODE_IX);
        ASSERT_TRUE(rsBlock->isReplicaSetWriteBlockingEnabled());
        ASSERT_FALSE(rsBlock->isReplicaSetDeletionsBlockingEnabled());
    }

    BSONObjBuilder afterBuilder;
    rsBlock->appendReplicaSetWritesBlockCounters(afterBuilder);
    const auto after = afterBuilder.obj()
                           .getObjectField("replicaSetWritesBlockCounters")["InsufficientDiskSpace"]
                           .safeNumberLong();
    ASSERT_EQ(after, 2);
}

TEST_F(ReplicaSetWriteBlockOpObserverTest,
       RollbackDoesNotDisableOrReenableGlobalUserWriteBlocking) {
    auto opCtx = cc().makeOperationContext();
    insertReplicaSetWriteBlockCriticalSection(opCtx.get(), false /* allowDeletions */);

    auto* userWriteBlockState = GlobalUserWriteBlockState::get(opCtx.get());
    auto* rsBlock = ReplicaSetWriteBlockState::get(opCtx.get());
    {
        Lock::GlobalLock lock(opCtx.get(), MODE_IX);
        userWriteBlockState->enableUserWriteBlocking(opCtx.get(),
                                                     UserWritesBlockReasonEnum::kUnspecified);
        rsBlock->enableReplicaSetWriteBlocking(
            ReplicaSetWritesBlockReasonEnum::kInsufficientDiskSpace);
    }

    BSONObjBuilder beforeBuilder;
    userWriteBlockState->appendUserWriteBlockModeCounters(beforeBuilder);
    const auto before = beforeBuilder.obj()
                            .getObjectField("userWriteBlockModeCounters")["Unspecified"]
                            .safeNumberLong();

    notifyReplicaSetWriteBlockRollback(opCtx.get());

    BSONObjBuilder afterBuilder;
    userWriteBlockState->appendUserWriteBlockModeCounters(afterBuilder);
    const auto after = afterBuilder.obj()
                           .getObjectField("userWriteBlockModeCounters")["Unspecified"]
                           .safeNumberLong();
    ASSERT_EQ(after, before);

    {
        Lock::GlobalLock lock(opCtx.get(), MODE_IX);
        ASSERT_TRUE(userWriteBlockState->isUserWriteBlockingEnabled(opCtx.get()));
        ASSERT_TRUE(rsBlock->isReplicaSetWriteBlockingEnabled());
        ASSERT_TRUE(rsBlock->isReplicaSetDeletionsBlockingEnabled());
    }
}

TEST_F(ReplicaSetWriteBlockOpObserverTest, ReplicaSetWriteAndDeletionBlockingEnabledNoBypass) {
    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock(opCtx.get(), MODE_IX);

    // Enable write blocking and ensure bypass is disabled.
    auto* rsBlock = ReplicaSetWriteBlockState::get(opCtx.get());
    rsBlock->enableReplicaSetWriteBlocking(ReplicaSetWritesBlockReasonEnum::kInsufficientDiskSpace);
    ReplicaSetWriteBlockBypass::get(opCtx.get()).set(false);
    ASSERT(!ReplicaSetWriteBlockBypass::get(opCtx.get()).isEnabled());

    const auto userColl = NamespaceString::createNamespaceString_forTest("userDB.coll");
    const auto profileNss = NamespaceString::createNamespaceString_forTest("userDB.system.profile");

    // User collection: insert/update are blocked while deletes are allowed.
    runInsertAndUpdate(opCtx.get(), userColl, false /* fromMigrate */, false /* shouldSucceed */);
    runDelete(opCtx.get(),
              userColl,
              false /* useDirectClient */,
              false /* fromMigrate */,
              true /* shouldSucceed */);

    // fromMigrate writes that do not enable the bypass (e.g. movePrimary catalog cloning) are also
    // blocked. Operations that must run during a block, such as chunk migration, instead enable
    // ReplicaSetWriteBlockBypass.
    runInsertAndUpdate(opCtx.get(), userColl, true /* fromMigrate */, false /* shouldSucceed */);

    // admin/local/config: exempt from replica set write blocking; insert/update/delete allowed.
    runInsertAndUpdate(opCtx.get(),
                       NamespaceString::createNamespaceString_forTest("admin.coll"),
                       false /* fromMigrate */,
                       true /* shouldSucceed */);
    runDelete(opCtx.get(),
              NamespaceString::createNamespaceString_forTest("admin.coll"),
              false /* useDirectClient */,
              false /* fromMigrate */,
              true /* shouldSucceed */);
    runInsertAndUpdate(opCtx.get(),
                       NamespaceString::createNamespaceString_forTest("local.coll"),
                       false /* fromMigrate */,
                       true /* shouldSucceed */);
    runDelete(opCtx.get(),
              NamespaceString::createNamespaceString_forTest("local.coll"),
              false /* useDirectClient */,
              false /* fromMigrate */,
              true /* shouldSucceed */);
    runInsertAndUpdate(opCtx.get(),
                       NamespaceString::createNamespaceString_forTest("config.coll"),
                       false /* fromMigrate */,
                       true /* shouldSucceed */);
    runDelete(opCtx.get(),
              NamespaceString::createNamespaceString_forTest("config.coll"),
              false /* useDirectClient */,
              false /* fromMigrate */,
              true /* shouldSucceed */);

    // Ensure operations on system.profile on user DB are exempt from write blocking.
    runInsertAndUpdate(opCtx.get(), profileNss, false /* fromMigrate */, true /* shouldSucceed */);
    runDelete(opCtx.get(),
              profileNss,
              false /* useDirectClient */,
              false /* fromMigrate */,
              true /* shouldSucceed */);

    // Ensure range deletions and TTL deletions are allowed.
    runDelete(opCtx.get(), userColl, false, true /* fromMigrate */, true /* shouldSucceed */);
    runDelete(opCtx.get(),
              userColl,
              true /* useDirectClient */,
              false /* fromMigrate */,
              true /* shouldSucceed */);

    // Enable deletions blocking.
    rsBlock->enableReplicaSetDeletionsBlocking();

    // Ensure range deletions and TTL deletions are blocked.
    runDelete(opCtx.get(),
              userColl,
              false /* useDirectClient */,
              true /* fromMigrate */,
              false /* shouldSucceed */);
    runDelete(opCtx.get(),
              userColl,
              true /* useDirectClient */,
              false /* fromMigrate */,
              false /* shouldSucceed */);

    // Ensure operations on system.profile on user DB are still exempt.
    runInsertAndUpdate(opCtx.get(), profileNss, false /* fromMigrate */, true /* shouldSucceed */);
    runDelete(opCtx.get(),
              profileNss,
              false /* useDirectClient */,
              false /* fromMigrate */,
              true /* shouldSucceed */);
}

TEST_F(ReplicaSetWriteBlockOpObserverTest, ReplicaSetWriteAndDeletionBlockingEnabledWithBypass) {
    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock(opCtx.get(), MODE_IX);

    // Enable write blocking and ensure bypass is enabled.
    auto* rsBlock = ReplicaSetWriteBlockState::get(opCtx.get());
    rsBlock->enableReplicaSetWriteBlocking(ReplicaSetWritesBlockReasonEnum::kInsufficientDiskSpace);
    rsBlock->enableReplicaSetDeletionsBlocking();
    auto authSession = AuthorizationSession::get(opCtx->getClient());
    authSession->grantInternalAuthorization();
    ASSERT(authSession->mayBypassReplicaSetWritesBlocking());
    ReplicaSetWriteBlockBypass::get(opCtx.get()).setFromMetadata(opCtx.get(), {});
    ASSERT(ReplicaSetWriteBlockBypass::get(opCtx.get()).isEnabled());

    const auto runWrites = [&](const NamespaceString& nss) {
        runInsertAndUpdate(opCtx.get(), nss, false /* fromMigrate */, true /* shouldSucceed */);
        runDelete(opCtx.get(),
                  nss,
                  false /* useDirectClient */,
                  false /* fromMigrate */,
                  true /* shouldSucceed */);
    };

    // Ensure writes succeed
    runWrites(NamespaceString::createNamespaceString_forTest("userDB.coll"));
    runWrites(NamespaceString::createNamespaceString_forTest("admin.coll"));
    runWrites(NamespaceString::createNamespaceString_forTest("local.coll"));
    runWrites(NamespaceString::createNamespaceString_forTest("config.coll"));

    // fromMigrate writes that enable the bypass (e.g. chunk migration cloning) are allowed even
    // while writes are blocked.
    runInsertAndUpdate(opCtx.get(),
                       NamespaceString::createNamespaceString_forTest("userDB.coll"),
                       true /* fromMigrate */,
                       true /* shouldSucceed */);

    // Ensure range deletions and TTL deletions succeed.
    const auto userColl = NamespaceString::createNamespaceString_forTest("userDB.coll");
    runDelete(opCtx.get(),
              userColl,
              false /* useDirectClient */,
              true /* fromMigrate */,
              true /* shouldSucceed */);
    runDelete(opCtx.get(),
              userColl,
              true /* useDirectClient */,
              false /* fromMigrate */,
              true /* shouldSucceed */);
}

TEST_F(ReplicaSetWriteBlockOpObserverTest,
       ReplicaSetWriteBlockingEnabledAndDeletionBlockingDisabledNoBypass) {
    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock(opCtx.get(), MODE_IX);

    // Enable write blocking, disable deletions blocking, and ensure bypass is disabled.
    auto* rsBlock = ReplicaSetWriteBlockState::get(opCtx.get());
    rsBlock->enableReplicaSetWriteBlocking(ReplicaSetWritesBlockReasonEnum::kInsufficientDiskSpace);
    rsBlock->disableReplicaSetDeletionsBlocking();
    ReplicaSetWriteBlockBypass::get(opCtx.get()).set(false);
    ASSERT(!ReplicaSetWriteBlockBypass::get(opCtx.get()).isEnabled());

    const auto userColl = NamespaceString::createNamespaceString_forTest("userDB.coll");

    // Ensure user writes fail.
    runInsertAndUpdate(opCtx.get(), userColl, false /* fromMigrate */, false /* shouldSucceed */);

    // Ensure user deletions succeded.
    runDelete(opCtx.get(),
              userColl,
              false /* useDirectClient */,
              false /* fromMigrate */,
              true /* shouldSucceed */);

    // Ensure TTL deletions succeded.
    runDelete(opCtx.get(),
              userColl,
              true /* useDirectClient */,
              false /* fromMigrate */,
              true /* shouldSucceed */);

    // Ensure range deletions succeded.
    runDelete(opCtx.get(),
              userColl,
              false /* useDirectClient */,
              true /* fromMigrate */,
              true /* shouldSucceed */);
}

TEST_F(ReplicaSetWriteBlockOpObserverTest,
       ReplicaSetWriteBlockingEnabledAndDeletionBlockingDisabledWithBypass) {
    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock(opCtx.get(), MODE_IX);

    // Enable write blocking, disable deletions blocking, and ensure bypass is enabled.
    auto* rsBlock = ReplicaSetWriteBlockState::get(opCtx.get());
    rsBlock->enableReplicaSetWriteBlocking(ReplicaSetWritesBlockReasonEnum::kInsufficientDiskSpace);
    rsBlock->disableReplicaSetDeletionsBlocking();
    ReplicaSetWriteBlockBypass::get(opCtx.get()).set(true);
    ASSERT(ReplicaSetWriteBlockBypass::get(opCtx.get()).isEnabled());

    const auto userColl = NamespaceString::createNamespaceString_forTest("userDB.coll");

    // Ensure user writes suceeded.
    runInsertAndUpdate(opCtx.get(), userColl, false /* fromMigrate */, true /* shouldSucceed */);

    // Ensure user deletions succeded.
    runDelete(opCtx.get(),
              userColl,
              false /* useDirectClient */,
              false /* fromMigrate */,
              true /* shouldSucceed */);

    // Ensure TTL deletions succeded.
    runDelete(opCtx.get(),
              userColl,
              true /* useDirectClient */,
              false /* fromMigrate */,
              true /* shouldSucceed */);

    // Ensure range deletions succeded.
    runDelete(opCtx.get(),
              userColl,
              false /* useDirectClient */,
              true /* fromMigrate */,
              true /* shouldSucceed */);
}

// Index build observer tests: onStartIndexBuild

TEST_F(ReplicaSetWriteBlockOpObserverTest, OnStartIndexBuildAllowedOnEmptyCollectionWhenBlocked) {
    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock(opCtx.get(), MODE_IX);

    auto* rsBlock = ReplicaSetWriteBlockState::get(opCtx.get());
    rsBlock->enableReplicaSetWriteBlocking(ReplicaSetWritesBlockReasonEnum::kInsufficientDiskSpace);
    ReplicaSetWriteBlockBypass::get(opCtx.get()).set(false);

    // "userDB.coll" is empty (no documents inserted); the observer should bypass the block.
    const auto emptyNss = NamespaceString::createNamespaceString_forTest("userDB.coll");
    runStartIndexBuild(opCtx.get(), emptyNss, true /* shouldSucceed */);
}

TEST_F(ReplicaSetWriteBlockOpObserverTest,
       OnStartIndexBuildBlockedOnNonEmptyCollectionWhenBlocked) {
    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock(opCtx.get(), MODE_IX);

    const auto nss = NamespaceString::createNamespaceString_forTest("userDB.coll");
    insertDocument(opCtx.get(), nss, BSON("_id" << 1));

    auto* rsBlock = ReplicaSetWriteBlockState::get(opCtx.get());
    rsBlock->enableReplicaSetWriteBlocking(ReplicaSetWritesBlockReasonEnum::kInsufficientDiskSpace);
    ReplicaSetWriteBlockBypass::get(opCtx.get()).set(false);

    runStartIndexBuild(opCtx.get(), nss, false /* shouldSucceed */);
}

TEST_F(ReplicaSetWriteBlockOpObserverTest,
       OnStartIndexBuildAllowedOnNonEmptyCollectionWhenNotBlocked) {
    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock(opCtx.get(), MODE_IX);

    const auto nss = NamespaceString::createNamespaceString_forTest("userDB.coll");
    insertDocument(opCtx.get(), nss, BSON("_id" << 1));

    auto* rsBlock = ReplicaSetWriteBlockState::get(opCtx.get());
    rsBlock->disableReplicaSetWriteBlocking();
    ReplicaSetWriteBlockBypass::get(opCtx.get()).set(false);

    runStartIndexBuild(opCtx.get(), nss, true /* shouldSucceed */);
}

TEST_F(ReplicaSetWriteBlockOpObserverTest,
       OnStartIndexBuildAllowedOnNonEmptyCollectionWhenBypassEnabled) {
    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock(opCtx.get(), MODE_IX);

    const auto nss = NamespaceString::createNamespaceString_forTest("userDB.coll");
    insertDocument(opCtx.get(), nss, BSON("_id" << 1));

    auto* rsBlock = ReplicaSetWriteBlockState::get(opCtx.get());
    rsBlock->enableReplicaSetWriteBlocking(ReplicaSetWritesBlockReasonEnum::kInsufficientDiskSpace);

    auto authSession = AuthorizationSession::get(opCtx->getClient());
    authSession->grantInternalAuthorization();
    ReplicaSetWriteBlockBypass::get(opCtx.get()).setFromMetadata(opCtx.get(), {});
    ASSERT(ReplicaSetWriteBlockBypass::get(opCtx.get()).isEnabled());

    runStartIndexBuild(opCtx.get(), nss, true /* shouldSucceed */);
}

// Index build observer tests: onStartIndexBuildSinglePhase

TEST_F(ReplicaSetWriteBlockOpObserverTest,
       OnStartIndexBuildSinglePhaseAllowedOnEmptyCollectionWhenBlocked) {
    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock(opCtx.get(), MODE_IX);

    auto* rsBlock = ReplicaSetWriteBlockState::get(opCtx.get());
    rsBlock->enableReplicaSetWriteBlocking(ReplicaSetWritesBlockReasonEnum::kInsufficientDiskSpace);
    ReplicaSetWriteBlockBypass::get(opCtx.get()).set(false);

    const auto emptyNss = NamespaceString::createNamespaceString_forTest("userDB.coll");
    runStartIndexBuildSinglePhase(opCtx.get(), emptyNss, true /* shouldSucceed */);
}

TEST_F(ReplicaSetWriteBlockOpObserverTest,
       OnStartIndexBuildSinglePhaseBlockedOnNonEmptyCollectionWhenBlocked) {
    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock(opCtx.get(), MODE_IX);

    const auto nss = NamespaceString::createNamespaceString_forTest("userDB.coll");
    insertDocument(opCtx.get(), nss, BSON("_id" << 1));

    auto* rsBlock = ReplicaSetWriteBlockState::get(opCtx.get());
    rsBlock->enableReplicaSetWriteBlocking(ReplicaSetWritesBlockReasonEnum::kInsufficientDiskSpace);
    ReplicaSetWriteBlockBypass::get(opCtx.get()).set(false);

    runStartIndexBuildSinglePhase(opCtx.get(), nss, false /* shouldSucceed */);
}

TEST_F(ReplicaSetWriteBlockOpObserverTest,
       OnStartIndexBuildSinglePhaseAllowedOnNonEmptyCollectionWhenNotBlocked) {
    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock(opCtx.get(), MODE_IX);

    const auto nss = NamespaceString::createNamespaceString_forTest("userDB.coll");
    insertDocument(opCtx.get(), nss, BSON("_id" << 1));

    auto* rsBlock = ReplicaSetWriteBlockState::get(opCtx.get());
    rsBlock->disableReplicaSetWriteBlocking();
    ReplicaSetWriteBlockBypass::get(opCtx.get()).set(false);

    runStartIndexBuildSinglePhase(opCtx.get(), nss, true /* shouldSucceed */);
}

TEST_F(ReplicaSetWriteBlockOpObserverTest,
       OnStartIndexBuildSinglePhaseAllowedOnNonEmptyCollectionWhenBypassEnabled) {
    auto opCtx = cc().makeOperationContext();
    Lock::GlobalLock lock(opCtx.get(), MODE_IX);

    const auto nss = NamespaceString::createNamespaceString_forTest("userDB.coll");
    insertDocument(opCtx.get(), nss, BSON("_id" << 1));

    auto* rsBlock = ReplicaSetWriteBlockState::get(opCtx.get());
    rsBlock->enableReplicaSetWriteBlocking(ReplicaSetWritesBlockReasonEnum::kInsufficientDiskSpace);

    auto authSession = AuthorizationSession::get(opCtx->getClient());
    authSession->grantInternalAuthorization();
    ReplicaSetWriteBlockBypass::get(opCtx.get()).setFromMetadata(opCtx.get(), {});
    ASSERT(ReplicaSetWriteBlockBypass::get(opCtx.get()).isEnabled());

    runStartIndexBuildSinglePhase(opCtx.get(), nss, true /* shouldSucceed */);
}

}  // namespace
}  // namespace mongo
