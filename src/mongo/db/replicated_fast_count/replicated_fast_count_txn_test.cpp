// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/dbdirectclient.h"
#include "mongo/db/dbhelpers.h"
#include "mongo/db/global_settings.h"
#include "mongo/db/op_observer/op_observer_impl.h"
#include "mongo/db/op_observer/op_observer_registry.h"
#include "mongo/db/op_observer/operation_logger_impl.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/repl/apply_ops_command_info.h"
#include "mongo/db/repl/internode_validation_hash_utils.h"
#include "mongo/db/repl/mock_repl_coord_server_fixture.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/oplog_entry_or_grouped_inserts.h"
#include "mongo/db/repl/oplog_interface_local.h"
#include "mongo/db/repl/storage_interface_impl.h"
#include "mongo/db/repl/transaction_oplog_application.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_init.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_manager.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_test_helpers.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_uncommitted_changes.h"
#include "mongo/db/session/session_catalog_mongod.h"
#include "mongo/db/session/session_txn_record_gen.h"
#include "mongo/db/shard_role/shard_catalog/create_collection.h"
#include "mongo/db/shard_role/shard_role.h"
#include "mongo/db/transaction/session_catalog_mongod_transaction_interface_impl.h"
#include "mongo/db/transaction/transaction_participant.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/fail_point.h"

namespace mongo::replicated_fast_count {
namespace {

using test_helpers::checkCommittedSizeCount;
using test_helpers::checkUncommittedSizeCount;

/**
 * Tests replicated fast count across multidocument transactions.
 */
class ReplicatedFastCountTxnFixture : public MockReplCoordServerFixture {
public:
    Options makeServiceContextOptions() override {
        return MockReplCoordServerFixture::makeServiceContextOptions().useReplSettings(true);
    }

protected:
    void setUp() override {
        repl::ReplSettings replSettings;
        replSettings.setReplSetString("realReplicaSet");
        setGlobalReplSettings(replSettings);

        MockReplCoordServerFixture::setUp();

        auto* service = opCtx()->getServiceContext();

        repl::StorageInterface::set(service, std::make_unique<repl::StorageInterfaceImpl>());

        MongoDSessionCatalog::set(
            service,
            std::make_unique<MongoDSessionCatalog>(
                std::make_unique<MongoDSessionCatalogTransactionInterfaceImpl>()));

        auto* registry = dynamic_cast<OpObserverRegistry*>(service->getOpObserver());
        ASSERT(registry);
        registry->addObserver(
            std::make_unique<OpObserverImpl>(std::make_unique<OperationLoggerImpl>()));

        auto mongoDSessionCatalog = MongoDSessionCatalog::get(opCtx());
        mongoDSessionCatalog->onStepUp(opCtx());

        // Now your replicated fast count setup, using opCtx()
        _opCtx = opCtx();
        _fastCountManager = &ReplicatedFastCountManager::get(_opCtx->getServiceContext());
        _fastCountManager->disablePeriodicWrites_ForTest();

        setUpReplicatedFastCount(_opCtx);

        ASSERT_OK(createCollection(_opCtx, _nss1.dbName(), BSON("create" << _nss1.coll())));
        ASSERT_OK(createCollection(_opCtx, _nss2.dbName(), BSON("create" << _nss2.coll())));
        auto coll1 = acquireCollection(
            _opCtx,
            CollectionAcquisitionRequest::fromOpCtx(_opCtx, _nss1, AcquisitionPrerequisites::kRead),
            LockMode::MODE_IS);
        auto coll2 = acquireCollection(
            _opCtx,
            CollectionAcquisitionRequest::fromOpCtx(_opCtx, _nss2, AcquisitionPrerequisites::kRead),
            LockMode::MODE_IS);
        _uuid1 = coll1.uuid();
        _uuid2 = coll2.uuid();
    }

    void tearDown() override {
        if (_fastCountManager) {
            _fastCountManager = nullptr;
        }
        MockReplCoordServerFixture::tearDown();
    }

    /**
     * With a fresh OperationContext, starts a transaction with the given session id and transaction
     * number, and runs the given callback function.
     */
    template <typename Callable>
    void beginTxn(OperationContext* opCtx,
                  LogicalSessionId sessionId,
                  TxnNumber txnNumber,
                  Callable&& func) {
        opCtx->setLogicalSessionId(sessionId);
        opCtx->setTxnNumber(txnNumber);
        opCtx->setInMultiDocumentTransaction();

        auto mongoDSessionCatalog = MongoDSessionCatalog::get(opCtx);
        auto ocs = mongoDSessionCatalog->checkOutSession(opCtx);
        auto txnParticipant = TransactionParticipant::get(opCtx);
        txnParticipant.beginOrContinue(opCtx,
                                       {txnNumber},
                                       /*autocommit=*/false,
                                       TransactionParticipant::TransactionActions::kStart);

        txnParticipant.unstashTransactionResources(opCtx, "ReplicatedFastCountTxns");
        func(opCtx);
        txnParticipant.stashTransactionResources(opCtx);
    }
    template <typename Callable>
    void beginTxn(LogicalSessionId sessionId, TxnNumber txnNumber, Callable&& func) {
        auto newClientOwned = getServiceContext()->getService()->makeClient("newClient");
        AlternativeClientRegion acr(newClientOwned);
        auto opCtxHolder = cc().makeOperationContext();
        beginTxn(opCtxHolder.get(), sessionId, txnNumber, func);
    }

    /**
     * With a fresh OperationContext, continues the transaction with the given session id and
     * transaction number, and runs 'func' before committing.
     */
    template <typename Callable>
    void continueAndCommitTxn(LogicalSessionId sessionId, TxnNumber txnNumber, Callable&& func) {
        auto newClientOwned = getServiceContext()->getService()->makeClient("newClient");
        AlternativeClientRegion acr(newClientOwned);
        auto opCtxHolder = cc().makeOperationContext();
        auto opCtx = opCtxHolder.get();

        opCtx->setLogicalSessionId(sessionId);
        opCtx->setTxnNumber(txnNumber);
        opCtx->setInMultiDocumentTransaction();

        auto mongoDSessionCatalog = MongoDSessionCatalog::get(opCtx);
        auto ocs = mongoDSessionCatalog->checkOutSession(opCtx);
        auto txnParticipant = TransactionParticipant::get(opCtx);

        txnParticipant.beginOrContinue(opCtx,
                                       {txnNumber},
                                       /*autocommit=*/false,
                                       TransactionParticipant::TransactionActions::kContinue);

        txnParticipant.unstashTransactionResources(opCtx, "commitTransaction");
        func(opCtx);
        txnParticipant.commitUnpreparedTransaction(opCtx);

        txnParticipant.stashTransactionResources(opCtx);
    }

    void abortTxn(OperationContext* opCtx, LogicalSessionId sessionId, TxnNumber txnNumber) {
        opCtx->setInMultiDocumentTransaction();
        opCtx->setLogicalSessionId(sessionId);
        opCtx->setTxnNumber(txnNumber);

        auto mongoDSessionCatalog = MongoDSessionCatalog::get(opCtx);
        auto ocs = mongoDSessionCatalog->checkOutSession(opCtx);
        auto txnParticipant = TransactionParticipant::get(opCtx);
        txnParticipant.beginOrContinue(opCtx,
                                       {txnNumber},
                                       /*autocommit=*/false,
                                       TransactionParticipant::TransactionActions::kContinue);

        txnParticipant.unstashTransactionResources(opCtx, "abortTransaction");
        txnParticipant.abortTransaction(opCtx);
        txnParticipant.stashTransactionResources(opCtx);
    }
    void abortTxn(LogicalSessionId sessionId, TxnNumber txnNumber) {
        auto newClientOwned = getServiceContext()->getService()->makeClient("newClient");
        AlternativeClientRegion acr(newClientOwned);
        auto opCtxHolder = cc().makeOperationContext();
        auto opCtx = opCtxHolder.get();
        abortTxn(opCtx, sessionId, txnNumber);
    }

    OperationContext* _opCtx = nullptr;
    ReplicatedFastCountManager* _fastCountManager = nullptr;
    NamespaceString _nss1 =
        NamespaceString::createNamespaceString_forTest("replicated_fast_count_test", "coll1");
    NamespaceString _nss2 =
        NamespaceString::createNamespaceString_forTest("replicated_fast_count_test", "coll2");
    UUID _uuid1 = UUID::gen();
    UUID _uuid2 = UUID::gen();
};

class ReplicatedFastCountTxnTest : public ReplicatedFastCountTxnFixture {
public:
    Options makeServiceContextOptions() override {
        return Options().setPersistenceProvider(
            std::make_unique<test_helpers::ReplicatedFastCountTestPersistenceProvider>());
    }
};

TEST_F(ReplicatedFastCountTxnTest,
       UncommittedChangesPreservedAcrossResumedMultiDocumentTransactionCommit) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);

    auto doc1 = BSON("_id" << 0 << "x" << 1);
    auto doc2 = BSON("_id" << 1 << "x" << 2);
    const int64_t expectedCount = 2;
    const int64_t expectedSize = doc1.objsize() + doc2.objsize();

    boost::optional<UUID> uuid;
    auto sessionId = makeLogicalSessionIdForTest();
    TxnNumber txnNumber(0);

    // Start the transaction and perform the insert on a fresh OperationContext.
    beginTxn(sessionId, txnNumber, [&](OperationContext* opCtx1) {
        auto coll = acquireCollection(opCtx1,
                                      CollectionAcquisitionRequest::fromOpCtx(
                                          opCtx1, _nss1, AcquisitionPrerequisites::kWrite),
                                      LockMode::MODE_IX);
        uuid = coll.uuid();

        {
            WriteUnitOfWork wuow{opCtx1};
            ASSERT_OK(Helpers::insert(opCtx1, coll.getCollectionPtr(), doc1));
            wuow.commit();
        }

        // Since the transaction as a whole hasn't been committed, expect doc1 to only count toward
        // uncommitted changes.
        checkCommittedSizeCount(opCtx1, *uuid, {.size = 0, .count = 0});
        checkUncommittedSizeCount(opCtx1, *uuid, {.size = doc1.objsize(), .count = 1});
    });

    // The insert shouldn't be visible outside the transaction.
    ASSERT(uuid.has_value());
    checkCommittedSizeCount(_opCtx, *uuid, {.size = 0, .count = 0});
    checkUncommittedSizeCount(_opCtx, *uuid, {.size = 0, .count = 0});

    // Continue and commit the transaction.
    continueAndCommitTxn(sessionId, txnNumber, [&](OperationContext* opCtx2) {
        auto coll = acquireCollection(opCtx2,
                                      CollectionAcquisitionRequest::fromOpCtx(
                                          opCtx2, _nss1, AcquisitionPrerequisites::kWrite),
                                      LockMode::MODE_IX);
        ASSERT_EQ(coll.uuid(), *uuid);

        {
            WriteUnitOfWork wuow{opCtx2};
            ASSERT_OK(Helpers::insert(opCtx2, coll.getCollectionPtr(), doc2));
            wuow.commit();
        }

        // Uncommitted fast count changes should include both inserts, even though they were
        // executed on different OperationContexts.
        checkCommittedSizeCount(opCtx2, *uuid, {.size = 0, .count = 0});
        checkUncommittedSizeCount(opCtx2, *uuid, {.size = expectedSize, .count = expectedCount});
    });

    checkCommittedSizeCount(_opCtx, *uuid, {.size = expectedSize, .count = expectedCount});
    checkUncommittedSizeCount(_opCtx, *uuid, {.size = 0, .count = 0});
}

TEST_F(ReplicatedFastCountTxnTest, UncommittedChangesDiscardedAfterMultiDocumentTxnAbort) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);

    auto doc1 = BSON("_id" << 0 << "x" << 1);

    boost::optional<UUID> uuid;
    auto sessionId = makeLogicalSessionIdForTest();
    TxnNumber txnNumber(0);

    // Start the transaction and perform the insert on a fresh OperationContext.
    beginTxn(sessionId, txnNumber, [&](OperationContext* opCtx1) {
        auto coll = acquireCollection(opCtx1,
                                      CollectionAcquisitionRequest::fromOpCtx(
                                          opCtx1, _nss1, AcquisitionPrerequisites::kWrite),
                                      LockMode::MODE_IX);
        uuid = coll.uuid();

        {
            WriteUnitOfWork wuow{opCtx1};
            ASSERT_OK(Helpers::insert(opCtx1, coll.getCollectionPtr(), doc1));
            wuow.commit();
        }

        // Since the transaction as a whole hasn't been committed, expect doc1 to only count toward
        // uncommitted changes.
        checkCommittedSizeCount(opCtx1, *uuid, {.size = 0, .count = 0});
        checkUncommittedSizeCount(opCtx1, *uuid, {.size = doc1.objsize(), .count = 1});
    });

    // The insert shouldn't be visible outside the transaction.
    ASSERT(uuid.has_value());
    checkCommittedSizeCount(_opCtx, *uuid, {.size = 0, .count = 0});
    checkUncommittedSizeCount(_opCtx, *uuid, {.size = 0, .count = 0});

    abortTxn(sessionId, txnNumber);

    // Confirm the uncommitted changes were discarded.
    checkCommittedSizeCount(_opCtx, *uuid, {.size = 0, .count = 0});
    checkUncommittedSizeCount(_opCtx, *uuid, {.size = 0, .count = 0});
}

TEST_F(ReplicatedFastCountTxnTest, FastCountResetForSessionBetweenTransactions) {
    // Tests that 'UncommittedFastCountChanges' is reset when there is a new
    // 'RecoveryUnit::Snapshot', even across a single OperationContext.
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);

    const auto doc1 = BSON("_id" << 0 << "x" << 1);

    boost::optional<UUID> uuid;
    auto sessionId = makeLogicalSessionIdForTest();
    TxnNumber txnNumber(0);

    beginTxn(_opCtx, sessionId, txnNumber, [&](OperationContext* opCtx) {
        auto coll = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest::fromOpCtx(opCtx, _nss1, AcquisitionPrerequisites::kWrite),
            LockMode::MODE_IX);
        uuid = coll.uuid();

        {
            WriteUnitOfWork wuow{opCtx};
            ASSERT_OK(Helpers::insert(opCtx, coll.getCollectionPtr(), doc1));
            wuow.commit();
        }

        checkCommittedSizeCount(opCtx, *uuid, {.size = 0, .count = 0});
        checkUncommittedSizeCount(opCtx, *uuid, {.size = doc1.objsize(), .count = 1});
    });
    abortTxn(_opCtx, sessionId, txnNumber);

    txnNumber = TxnNumber(2);
    beginTxn(_opCtx, sessionId, txnNumber, [&](OperationContext* opCtx) {
        // Nothing leaked over from the previous transaction on the session.
        checkCommittedSizeCount(opCtx, *uuid, {.size = 0, .count = 0});
        checkUncommittedSizeCount(opCtx, *uuid, {.size = 0, .count = 0});
    });
    abortTxn(_opCtx, sessionId, txnNumber);
}

TEST_F(ReplicatedFastCountTxnTest, ApplyOpsOplogEntryContainsSizeDeltaMetadataSingleInsert) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);

    auto doc = BSON("_id" << 0 << "x" << 1);
    auto sessionId = makeLogicalSessionIdForTest();
    TxnNumber txnNumber(0);
    UUID uuid = UUID::gen();
    beginTxn(sessionId, txnNumber, [&](OperationContext* opCtx1) {
        auto coll = acquireCollection(opCtx1,
                                      CollectionAcquisitionRequest::fromOpCtx(
                                          opCtx1, _nss1, AcquisitionPrerequisites::kWrite),
                                      LockMode::MODE_IX);
        {
            WriteUnitOfWork wuow{opCtx1};
            ASSERT_OK(Helpers::insert(opCtx1, coll.getCollectionPtr(), doc));
            wuow.commit();
        }
        uuid = coll.uuid();
    });
    continueAndCommitTxn(sessionId, txnNumber, [&](OperationContext*) {});

    const auto applyOpsOplogEntry = test_helpers::getLatestApplyOpsForNss(_opCtx, _nss1);
    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(
        applyOpsOplogEntry, applyOpsOplogEntry.getEntry().toBSON(), &innerEntries);

    // Confirm the applyOps entry generated includes replicated size count metadata in the inner
    // insert oplog entry.
    ASSERT_EQ(1, innerEntries.size());
    const auto insertOp = innerEntries[0];
    test_helpers::assertOpMatchesSpec(
        insertOp,
        {.uuid = uuid, .opType = repl::OpTypeEnum::kInsert, .expectedSizeDelta = doc.objsize()});
}

TEST_F(ReplicatedFastCountTxnTest, ApplyOpsOplogEntryContainsSizeDeltaMetadata) {
    unittest::ServerParameterGuard featureFlag("featureFlagReplicatedFastCount", true);

    // Both collections begin empty.
    EXPECT_EQ(CollectionSizeCount{}, test_helpers::scanForAccurateSizeCount(_opCtx, _nss1));
    EXPECT_EQ(CollectionSizeCount{}, test_helpers::scanForAccurateSizeCount(_opCtx, _nss2));

    std::vector<test_helpers::OpValidationSpec> expectedOps{};
    const auto doc = BSON("_id" << 0 << "x" << 1);
    const auto sessionId = makeLogicalSessionIdForTest();
    const TxnNumber txnNumber(0);

    // Perform ops on 2 separate collections as a part of the same multi-doc transaction.
    beginTxn(sessionId, txnNumber, [&](OperationContext* opCtx1) {
        // '_nss1': Insert op and update op.
        {
            auto coll = acquireCollection(opCtx1,
                                          CollectionAcquisitionRequest::fromOpCtx(
                                              opCtx1, _nss1, AcquisitionPrerequisites::kWrite),
                                          MODE_IX);
            const auto uuid = coll.uuid();
            {
                WriteUnitOfWork wuow{opCtx1};
                ASSERT_OK(Helpers::insert(opCtx1, coll.getCollectionPtr(), doc));
                wuow.commit();
                expectedOps.push_back({.uuid = uuid,
                                       .opType = repl::OpTypeEnum::kInsert,
                                       .expectedSizeDelta = doc.objsize()});
            }

            {
                WriteUnitOfWork wuow{opCtx1};
                Helpers::update(opCtx1,
                                coll,
                                BSON("_id" << 0),
                                BSON("$set" << BSON("note" << "Make Doc Larger")));
                wuow.commit();
                const auto docSizeAfterUpdate =
                    Helpers::findOneForTesting(opCtx1, coll, BSON("_id" << 0)).objsize();
                const auto updateDelta = docSizeAfterUpdate - doc.objsize();
                expectedOps.push_back({.uuid = uuid,
                                       .opType = repl::OpTypeEnum::kUpdate,
                                       .expectedSizeDelta = updateDelta});
            }
        }

        // '_nss2': Insert op and delete op.
        {
            auto coll = acquireCollection(opCtx1,
                                          CollectionAcquisitionRequest::fromOpCtx(
                                              opCtx1, _nss2, AcquisitionPrerequisites::kWrite),
                                          MODE_IX);
            const auto uuid = coll.uuid();
            {
                WriteUnitOfWork wuow{opCtx1};
                ASSERT_OK(Helpers::insert(opCtx1, coll.getCollectionPtr(), doc));
                wuow.commit();
                expectedOps.push_back({.uuid = uuid,
                                       .opType = repl::OpTypeEnum::kInsert,
                                       .expectedSizeDelta = doc.objsize()});
            }
            const auto rid = Helpers::findOne(opCtx1, coll, BSON("_id" << 0));
            ASSERT_FALSE(rid.isNull());

            {
                WriteUnitOfWork wuow{opCtx1};
                Helpers::deleteByRid(opCtx1, coll, rid);
                wuow.commit();
                expectedOps.push_back({.uuid = uuid,
                                       .opType = repl::OpTypeEnum::kDelete,
                                       .expectedSizeDelta = -doc.objsize()});
            }
        }
    });
    continueAndCommitTxn(sessionId, txnNumber, [&](OperationContext*) {});

    // The applyOps should cover both namespaces, so searching by _nss1 should be sufficient.
    const auto applyOpsOplogEntry = test_helpers::getLatestApplyOpsForNss(_opCtx, _nss1);

    // Validate the logging of the sizeMetadata.
    std::vector<repl::OplogEntry> innerEntries;
    repl::ApplyOps::extractOperationsTo(
        applyOpsOplogEntry, applyOpsOplogEntry.getEntry().toBSON(), &innerEntries);
    test_helpers::assertOpsMatchSpecs(innerEntries, expectedOps);

    // Validate the logged sizeMetadata can be parsed back into to accurate size and count.
    //
    // The total count and size for each collection should be equal to aggregated deltas given the
    // collection began empty before the transaction.
    const auto deltas = test_helpers::extractSizeCountDeltasForApplyOps(applyOpsOplogEntry);
    // 2 UUIDs had replicated size count information updated from the transaction.
    EXPECT_EQ(2u, deltas.size());

    const auto expectedDeltasColl1 = test_helpers::scanForAccurateSizeCount(_opCtx, _nss1);
    ASSERT_TRUE(deltas.contains(_uuid1));
    EXPECT_EQ(expectedDeltasColl1, deltas.at(_uuid1));

    const auto expectedDeltasColl2 = test_helpers::scanForAccurateSizeCount(_opCtx, _nss2);
    ASSERT_TRUE(deltas.contains(_uuid2));
    EXPECT_EQ(expectedDeltasColl2, deltas.at(_uuid2));
}


/**
 * Tests that prepared transactions write sizeMetadata to the session txn record and commit oplog
 * entry.
 */
class PreparedSizeMetadataTest : public ReplicatedFastCountTxnFixture {
protected:
    Options makeServiceContextOptions() override {
        return ReplicatedFastCountTxnFixture::makeServiceContextOptions().useReplSettings(true);
    }

    void setUp() override {
        ReplicatedFastCountTxnFixture::setUp();
        setGlobalFailPoint("skipCommitTxnCheckPrepareMajorityCommitted",
                           BSON("mode" << "alwaysOn"));
    }

    void tearDown() override {
        setGlobalFailPoint("skipCommitTxnCheckPrepareMajorityCommitted", BSON("mode" << "off"));
        SessionCatalog::get(getServiceContext())->reset_forTest();
        ReplicatedFastCountTxnFixture::tearDown();
    }

    const BSONObj docA = BSON("_id" << 0 << "data" << "x");
    const BSONObj docB = BSON("_id" << 1 << "data" << "y");
    const BSONObj docC = BSON("_id" << 0 << "data" << "z");

    struct ExpectedSizeEntry {
        UUID uuid;
        int64_t sz;
        int64_t ct;
        boost::optional<CollectionHash> h = boost::none;
    };

    /**
     * Appends an in-memory 'insert' operation for each doc to the transaction's operation list.
     * Automatically generates the size delta and includes it in the transaction operation. No
     * writes are persisted to the `nss` collection.
     */
    void addTransactionInsertOps(OperationContext* opCtx,
                                 const NamespaceString& nss,
                                 const std::vector<BSONObj>& docs) {
        auto coll = acquireCollection(
            opCtx,
            CollectionAcquisitionRequest::fromOpCtx(opCtx, nss, AcquisitionPrerequisites::kWrite),
            MODE_IX);
        auto txnParticipant = TransactionParticipant::get(opCtx);
        for (const auto& doc : docs) {
            auto operation = repl::DurableOplogEntry::makeInsertOperation(
                nss, coll.uuid(), doc, doc["_id"].wrap());
            SingleOpSizeMetadata sizeMetadata;
            sizeMetadata.setSz(static_cast<int32_t>(doc.objsize()));
            operation.setSizeMetadata(repl::OplogEntrySizeMetadata{sizeMetadata});
            txnParticipant.addTransactionOperation(opCtx, operation);
        }
    }

    Timestamp prepareTxn(LogicalSessionId sessionId, TxnNumber txnNumber) {
        auto newClientOwned = getServiceContext()->getService()->makeClient("prepareTxnClient");
        AlternativeClientRegion acr(newClientOwned);
        auto opCtxHolder = cc().makeOperationContext();
        auto opCtx = opCtxHolder.get();

        opCtx->setLogicalSessionId(sessionId);
        opCtx->setTxnNumber(txnNumber);
        opCtx->setInMultiDocumentTransaction();

        auto mongoDSessionCatalog = MongoDSessionCatalog::get(opCtx);
        auto ocs = mongoDSessionCatalog->checkOutSession(opCtx);
        auto txnParticipant = TransactionParticipant::get(opCtx);

        txnParticipant.beginOrContinue(opCtx,
                                       {txnNumber},
                                       /*autocommit=*/false,
                                       TransactionParticipant::TransactionActions::kContinue);
        txnParticipant.unstashTransactionResources(opCtx, "prepareTransaction");
        auto prepareTs = txnParticipant.prepareTransaction(opCtx, {}).first;
        txnParticipant.stashTransactionResources(opCtx);
        return prepareTs;
    }

    void commitPreparedTxn(LogicalSessionId sessionId, TxnNumber txnNumber, Timestamp prepareTs) {
        auto newClientOwned =
            getServiceContext()->getService()->makeClient("commitPreparedTxnClient");
        AlternativeClientRegion acr(newClientOwned);
        auto opCtxHolder = cc().makeOperationContext();
        auto opCtx = opCtxHolder.get();

        opCtx->setLogicalSessionId(sessionId);
        opCtx->setTxnNumber(txnNumber);
        opCtx->setInMultiDocumentTransaction();

        auto mongoDSessionCatalog = MongoDSessionCatalog::get(opCtx);
        auto ocs = mongoDSessionCatalog->checkOutSession(opCtx);
        auto txnParticipant = TransactionParticipant::get(opCtx);

        txnParticipant.beginOrContinue(opCtx,
                                       {txnNumber},
                                       /*autocommit=*/false,
                                       TransactionParticipant::TransactionActions::kContinue);
        txnParticipant.unstashTransactionResources(opCtx, "commitTransaction");
        const auto commitTs = Timestamp(prepareTs.getSecs(), prepareTs.getInc() + 1);
        txnParticipant.commitPreparedTransaction(opCtx, commitTs, {});
        txnParticipant.stashTransactionResources(opCtx);
    }

    SessionTxnRecord getTxnRecord(const LogicalSessionId& sessionId) {
        DBDirectClient client(_opCtx);
        FindCommandRequest findRequest{NamespaceString::kSessionTransactionsTableNamespace};
        findRequest.setFilter(BSON("_id" << sessionId.toBSON()));
        auto cursor = client.find(std::move(findRequest));
        ASSERT(cursor && cursor->more());
        auto record = SessionTxnRecord::parse(cursor->next(), IDLParserContext("getTxnRecord"));
        ASSERT(!cursor->more());
        return record;
    }

    void assertSizeMetadataEqual(const std::vector<MultiOpSizeMetadata>& actual,
                                 const std::vector<MultiOpSizeMetadata>& expected) {
        std::vector<ExpectedSizeEntry> entries;
        for (const auto& e : expected) {
            entries.push_back({e.getUuid(), e.getSz(), e.getCt(), e.getH()});
        }
        assertSizeMetadata(actual, entries);
    }

    void assertSizeMetadata(const std::vector<MultiOpSizeMetadata>& actual,
                            std::vector<ExpectedSizeEntry> expected) {
        EXPECT_EQ(actual.size(), expected.size());
        std::unordered_map<UUID, const MultiOpSizeMetadata*, UUID::Hash> byUuid;
        for (const auto& entry : actual) {
            byUuid[entry.getUuid()] = &entry;
        }
        for (const auto& [uuid, sz, ct, h] : expected) {
            ASSERT_TRUE(byUuid.count(uuid));
            EXPECT_EQ(byUuid[uuid]->getSz(), sz);
            EXPECT_EQ(byUuid[uuid]->getCt(), ct);
            EXPECT_EQ(byUuid[uuid]->getH(), h);
        }
    }

    /**
     * Prepares the given transaction and returns a SessionTxnRecordForPrepareRecovery capturing
     * its state, including any computed sizeMetadata. The session is stashed before returning.
     */
    SessionTxnRecordForPrepareRecovery prepareTxnAndCaptureRecoveryRecord(
        LogicalSessionId sessionId, TxnNumber txnNumber) {
        auto newClientOwned = getServiceContext()->getService()->makeClient("prepareTxnClient");
        AlternativeClientRegion acr(newClientOwned);
        auto opCtxHolder = cc().makeOperationContext();
        auto opCtx = opCtxHolder.get();

        opCtx->setLogicalSessionId(sessionId);
        opCtx->setTxnNumber(txnNumber);
        opCtx->setInMultiDocumentTransaction();

        auto mongoDSessionCatalog = MongoDSessionCatalog::get(opCtx);
        auto ocs = mongoDSessionCatalog->checkOutSession(opCtx);
        auto txnParticipant = TransactionParticipant::get(opCtx);

        txnParticipant.beginOrContinue(opCtx,
                                       {txnNumber},
                                       /*autocommit=*/false,
                                       TransactionParticipant::TransactionActions::kContinue);
        txnParticipant.unstashTransactionResources(opCtx, "prepareTransaction");
        txnParticipant.prepareTransaction(opCtx, {});

        SessionTxnRecord txnRecord;
        txnRecord.setState(DurableTxnStateEnum::kPrepared);
        txnRecord.setSessionId(sessionId);
        txnRecord.setTxnNum(txnNumber);
        txnRecord.setLastWriteOpTime(txnParticipant.getLastWriteOpTime());
        txnRecord.setLastWriteDate(Date_t::now());
        txnParticipant.addPreparedTransactionPreciseCheckpointRecoveryFields(txnRecord);
        if (const auto& sizeMetadata = txnParticipant.getPreparedSizeMetadata()) {
            txnRecord.setSizeMetadata(*sizeMetadata);
        }

        txnParticipant.stashTransactionResources(opCtx);
        return SessionTxnRecordForPrepareRecovery(std::move(txnRecord));
    }

    /**
     * Restores a prepared transaction from a precise checkpoint record on the given `opCtx`,
     * leaving its session checked out so that the prepared transaction state can be verified.
     */
    std::unique_ptr<MongoDSessionCatalog::Session> restoreFromCheckpointAndGetSession(
        OperationContext* opCtx,
        LogicalSessionId sessionId,
        TxnNumber txnNumber,
        SessionTxnRecordForPrepareRecovery recoveryRecord) {
        opCtx->setLogicalSessionId(sessionId);
        opCtx->setTxnNumber(txnNumber);
        opCtx->setInMultiDocumentTransaction();

        auto mongoDSessionCatalog = MongoDSessionCatalog::get(opCtx);
        auto session = mongoDSessionCatalog->checkOutSessionWithoutRefresh(opCtx);
        auto txnParticipant = TransactionParticipant::get(opCtx);

        txnParticipant.unstashTransactionResources(opCtx, "prepareTransaction");
        for (const auto& ns : recoveryRecord.getAffectedNamespaces()) {
            (void)acquireCollection(opCtx,
                                    CollectionAcquisitionRequest::fromOpCtx(
                                        opCtx, ns, AcquisitionPrerequisites::kWrite),
                                    MODE_IX);
        }

        txnParticipant.restorePreparedTxnFromPreciseCheckpoint(opCtx, std::move(recoveryRecord));
        // In production startup recovery, the storage engine has already recovered the prepared
        // transaction. Here we only reset the SessionCatalog, so prepare the replacement
        // WriteUnitOfWork at the restored prepareTimestamp before stashing/committing.
        shard_role_details::getWriteUnitOfWork(opCtx)->prepare();
        return session;
    }

    struct ScopedHashFlags {
        unittest::ServerParameterGuard flagReplicatedFastCount{"featureFlagReplicatedFastCount",
                                                               true};
        unittest::ServerParameterGuard flagPerDocValidation{
            "featureFlagContinuousInternodeValidationPerDocument", true};
        unittest::ServerParameterGuard flagRecordIdsReplicated{"featureFlagRecordIdsReplicated",
                                                               true};
    };

    std::pair<NamespaceString, UUID> createHashCollection(std::string_view collName) {
        const auto nss =
            NamespaceString::createNamespaceString_forTest("replicated_fast_count_test", collName);
        ASSERT_OK(createCollection(_opCtx, nss.dbName(), BSON("create" << nss.coll())));
        const auto uuid = acquireCollection(_opCtx,
                                            CollectionAcquisitionRequest::fromOpCtx(
                                                _opCtx, nss, AcquisitionPrerequisites::kRead),
                                            LockMode::MODE_IS)
                              .uuid();
        return {nss, uuid};
    }

    std::vector<ExpectedSizeEntry> runTwoCollHashTxn(std::string_view prefix,
                                                     const LogicalSessionId& sessionId,
                                                     TxnNumber txnNumber) {
        const auto [hashNss1, hashUuid1] = createHashCollection(fmt::format("{}_coll1", prefix));
        const auto [hashNss2, hashUuid2] = createHashCollection(fmt::format("{}_coll2", prefix));
        BSONObj docAUpdated;

        beginTxn(sessionId, txnNumber, [&](OperationContext* opCtx) {
            {
                auto coll1 =
                    acquireCollection(opCtx,
                                      CollectionAcquisitionRequest::fromOpCtx(
                                          opCtx, hashNss1, AcquisitionPrerequisites::kWrite),
                                      MODE_IX);
                {
                    WriteUnitOfWork wuow{opCtx};
                    ASSERT_OK(Helpers::insert(opCtx, coll1.getCollectionPtr(), docA));
                    ASSERT_OK(Helpers::insert(opCtx, coll1.getCollectionPtr(), docB));
                    wuow.commit();
                }
                {
                    WriteUnitOfWork wuow{opCtx};
                    Helpers::update(
                        opCtx, coll1, BSON("_id" << 0), BSON("$set" << BSON("data" << "updated")));
                    wuow.commit();
                }
                docAUpdated = Helpers::findOneForTesting(opCtx, coll1, BSON("_id" << 0)).getOwned();
                ASSERT_EQ(docAUpdated["data"].String(), "updated");
            }
            {
                auto coll2 =
                    acquireCollection(opCtx,
                                      CollectionAcquisitionRequest::fromOpCtx(
                                          opCtx, hashNss2, AcquisitionPrerequisites::kWrite),
                                      MODE_IX);
                WriteUnitOfWork wuow{opCtx};
                ASSERT_OK(Helpers::insert(opCtx, coll2.getCollectionPtr(), docC));
                wuow.commit();
            }
        });

        const CollectionHash expectedHash1 =
            repl::computeDocValidationHash(docAUpdated) ^ repl::computeDocValidationHash(docB);
        const CollectionHash expectedHash2 = repl::computeDocValidationHash(docC);
        return {
            {hashUuid1, docAUpdated.objsize() + docB.objsize(), 2, expectedHash1},
            {hashUuid2, docC.objsize(), 1, expectedHash2},
        };
    }

    void unsetTxnRecordSizeMetadata(const LogicalSessionId& sessionId) {
        auto txnColl = acquireCollection(_opCtx,
                                         CollectionAcquisitionRequest::fromOpCtx(
                                             _opCtx,
                                             NamespaceString::kSessionTransactionsTableNamespace,
                                             AcquisitionPrerequisites::kWrite),
                                         MODE_IX);
        WriteUnitOfWork wuow{_opCtx};
        Helpers::update(
            _opCtx, txnColl, BSON("_id" << sessionId.toBSON()), BSON("$unset" << BSON("m" << "")));
        wuow.commit();
        ASSERT_FALSE(getTxnRecord(sessionId).getSizeMetadata().has_value());
    }

    void assertPreparedSizeMetadata(const LogicalSessionId& sessionId,
                                    TxnNumber txnNumber,
                                    const std::vector<ExpectedSizeEntry>& expected) {
        auto newClientOwned = getServiceContext()->getService()->makeClient("verifyClient");
        AlternativeClientRegion acr(newClientOwned);
        auto opCtxHolder = cc().makeOperationContext();
        auto opCtx = opCtxHolder.get();

        opCtx->setLogicalSessionId(sessionId);
        opCtx->setTxnNumber(txnNumber);
        opCtx->setInMultiDocumentTransaction();

        auto ocs = MongoDSessionCatalog::get(opCtx)->checkOutSession(opCtx);
        auto txnParticipant = TransactionParticipant::get(opCtx);
        txnParticipant.beginOrContinue(opCtx,
                                       {txnNumber},
                                       /*autocommit=*/false,
                                       TransactionParticipant::TransactionActions::kContinue);
        const auto preparedSizeMetadata = txnParticipant.getPreparedSizeMetadata();
        ASSERT_TRUE(preparedSizeMetadata.has_value());
        assertSizeMetadata(*preparedSizeMetadata, expected);
    }

    void reconstructAndVerifyCommit(const LogicalSessionId& sessionId,
                                    TxnNumber txnNumber,
                                    Timestamp prepareTs,
                                    const std::vector<ExpectedSizeEntry>& expected) {
        SessionCatalog::get(getServiceContext())->reset_forTest();
        reconstructPreparedTransactions(_opCtx, repl::OplogApplication::Mode::kStableRecovering);
        assertPreparedSizeMetadata(sessionId, txnNumber, expected);
        commitPreparedTxn(sessionId, txnNumber, prepareTs);
        assertLatestCommitOplogSizeMetadata(expected);
    }

    void assertLatestCommitOplogSizeMetadata(const std::vector<ExpectedSizeEntry>& expected) {
        repl::OplogInterfaceLocal oplogInterface(_opCtx);
        auto oplogIter = oplogInterface.makeIterator();
        auto commitOplogObj = unittest::assertGet(oplogIter->next()).first;
        auto commitEntry = unittest::assertGet(repl::OplogEntry::parse(commitOplogObj));

        ASSERT_TRUE(commitEntry.getSizeMetadata().has_value());
        const auto* multiOpMeta =
            std::get_if<std::vector<MultiOpSizeMetadata>>(&commitEntry.getSizeMetadata().value());
        ASSERT_NE(multiOpMeta, nullptr);
        assertSizeMetadata(*multiOpMeta, expected);
    }
};

TEST_F(PreparedSizeMetadataTest, PrepareTransactionWritesSizeMetadataToSessionTxnRecord) {
    unittest::ServerParameterGuard flagReplicatedFastCount("featureFlagReplicatedFastCount", true);

    auto sessionId = makeLogicalSessionIdForTest();
    TxnNumber txnNumber(0);

    beginTxn(sessionId, txnNumber, [&](OperationContext* opCtx) {
        addTransactionInsertOps(opCtx, _nss1, {docA, docB});
        addTransactionInsertOps(opCtx, _nss2, {docC});
    });
    prepareTxn(sessionId, txnNumber);

    auto txnRecord = getTxnRecord(sessionId);
    ASSERT_TRUE(txnRecord.getSizeMetadata().has_value());
    assertSizeMetadata(*txnRecord.getSizeMetadata(),
                       {{_uuid1, docA.objsize() + docB.objsize(), 2}, {_uuid2, docC.objsize(), 1}});

    abortTxn(sessionId, txnNumber);
}

TEST_F(PreparedSizeMetadataTest, PrepareTransactionWritesSizeMetadataForSplitLinkedApplyOps) {
    unittest::ServerParameterGuard flagBase("featureFlagReplicatedFastCount", true);
    // Force a split after every 2 ops, so 3 total ops yields 2 linked applyOps entries.
    unittest::ServerParameterGuard maxOps("maxNumberOfTransactionOperationsInSingleOplogEntry", 2);

    auto sessionId = makeLogicalSessionIdForTest();
    TxnNumber txnNumber(0);

    beginTxn(sessionId, txnNumber, [&](OperationContext* opCtx) {
        addTransactionInsertOps(opCtx, _nss1, {docA, docB});
        addTransactionInsertOps(opCtx, _nss2, {docC});
    });
    prepareTxn(sessionId, txnNumber);

    auto txnRecord = getTxnRecord(sessionId);
    ASSERT_TRUE(txnRecord.getSizeMetadata().has_value());
    assertSizeMetadata(*txnRecord.getSizeMetadata(),
                       {{_uuid1, docA.objsize() + docB.objsize(), 2}, {_uuid2, docC.objsize(), 1}});

    abortTxn(sessionId, txnNumber);
}

TEST_F(PreparedSizeMetadataTest, CommitTransactionWritesSizeMetadataToOplogEntry) {
    unittest::ServerParameterGuard flagReplicatedFastCount("featureFlagReplicatedFastCount", true);

    auto sessionId = makeLogicalSessionIdForTest();
    TxnNumber txnNumber(0);

    beginTxn(sessionId, txnNumber, [&](OperationContext* opCtx) {
        addTransactionInsertOps(opCtx, _nss1, {docA, docB});
        addTransactionInsertOps(opCtx, _nss2, {docC});
    });
    auto prepareTs = prepareTxn(sessionId, txnNumber);
    commitPreparedTxn(sessionId, txnNumber, prepareTs);

    repl::OplogInterfaceLocal oplogInterface(_opCtx);
    auto oplogIter = oplogInterface.makeIterator();
    auto commitOplogObj = unittest::assertGet(oplogIter->next()).first;
    auto commitEntry = unittest::assertGet(repl::OplogEntry::parse(commitOplogObj));

    ASSERT_TRUE(commitEntry.getSizeMetadata().has_value());
    const auto* multiOpMeta =
        std::get_if<std::vector<MultiOpSizeMetadata>>(&commitEntry.getSizeMetadata().value());
    ASSERT_NE(multiOpMeta, nullptr);
    assertSizeMetadata(*multiOpMeta,
                       {{_uuid1, docA.objsize() + docB.objsize(), 2}, {_uuid2, docC.objsize(), 1}});
}

TEST_F(PreparedSizeMetadataTest,
       RestorePreciseCheckpointPopulatesPreparedSizeMetadataOnParticipant) {
    unittest::ServerParameterGuard flagReplicatedFastCount("featureFlagReplicatedFastCount", true);

    auto sessionId = makeLogicalSessionIdForTest();
    TxnNumber txnNumber(0);

    beginTxn(sessionId, txnNumber, [&](OperationContext* opCtx) {
        addTransactionInsertOps(opCtx, _nss1, {docA, docB});
        addTransactionInsertOps(opCtx, _nss2, {docC});
    });
    auto recoveryRecord = prepareTxnAndCaptureRecoveryRecord(sessionId, txnNumber);

    // Capture the sizeMetadata from the participant state before simulating a restart.
    ASSERT_TRUE(recoveryRecord.getSizeMetadata().has_value());
    const auto sizeMetadataBeforeRestart = *recoveryRecord.getSizeMetadata();

    SessionCatalog::get(getServiceContext())->reset_forTest();

    // After restoring from the checkpoint record, the participant's sizeMetadata should be
    // identical to what was present before the restart.
    [[maybe_unused]] const auto session =
        restoreFromCheckpointAndGetSession(_opCtx, sessionId, txnNumber, std::move(recoveryRecord));
    const auto restoredSizeMetadata = TransactionParticipant::get(_opCtx).getPreparedSizeMetadata();

    ASSERT_TRUE(restoredSizeMetadata.has_value());
    assertSizeMetadataEqual(*restoredSizeMetadata, sizeMetadataBeforeRestart);
    // Per-document validation hashing (featureFlagContinuousInternodeValidationPerDocument) is not
    // enabled in this test, so the prepared writes carry no document hashes and 'h' stays absent.
    for (const auto& entry : *restoredSizeMetadata) {
        EXPECT_FALSE(entry.getH().has_value());
    }
}

TEST_F(PreparedSizeMetadataTest, RestorePreciseCheckpointSeedsUncommittedFastCountChanges) {
    unittest::ServerParameterGuard flagReplicatedFastCount("featureFlagReplicatedFastCount", true);

    const LogicalSessionId sessionId = makeLogicalSessionIdForTest();
    const TxnNumber txnNumber(0);

    beginTxn(sessionId, txnNumber, [&](OperationContext* opCtx) {
        addTransactionInsertOps(opCtx, _nss1, {docA, docB});
        addTransactionInsertOps(opCtx, _nss2, {docC});
    });
    auto recoveryRecord = prepareTxnAndCaptureRecoveryRecord(sessionId, txnNumber);

    // Before restoring, no uncommitted fast count changes have been seeded.
    {
        EXPECT_EQ(UncommittedFastCountChanges::find(_opCtx, _uuid1),
                  (CollectionSizeCount{.size = 0, .count = 0}));
        EXPECT_EQ(UncommittedFastCountChanges::find(_opCtx, _uuid2),
                  (CollectionSizeCount{.size = 0, .count = 0}));
    }

    // Restoring from the checkpoint record re-seeds the uncommitted fast count changes from the
    // persisted size metadata.
    SessionCatalog::get(getServiceContext())->reset_forTest();
    [[maybe_unused]] const auto session =
        restoreFromCheckpointAndGetSession(_opCtx, sessionId, txnNumber, std::move(recoveryRecord));

    {
        EXPECT_EQ(UncommittedFastCountChanges::find(_opCtx, _uuid1),
                  (CollectionSizeCount{.size = docA.objsize() + docB.objsize(), .count = 2}));
        EXPECT_EQ(UncommittedFastCountChanges::find(_opCtx, _uuid2),
                  (CollectionSizeCount{.size = docC.objsize(), .count = 1}));
    }
}

TEST_F(PreparedSizeMetadataTest, RestorePreciseCheckpointThrowsWhenCollectionMissingFromCatalog) {
    unittest::ServerParameterGuard flagReplicatedFastCount("featureFlagReplicatedFastCount", true);

    const LogicalSessionId sessionId = makeLogicalSessionIdForTest();
    const TxnNumber txnNumber(0);

    beginTxn(sessionId, txnNumber, [&](OperationContext* opCtx) {
        addTransactionInsertOps(opCtx, _nss1, {docA});
    });
    auto recoveryRecord = prepareTxnAndCaptureRecoveryRecord(sessionId, txnNumber);
    ASSERT_TRUE(recoveryRecord.getSizeMetadata().has_value());

    SessionCatalog::get(getServiceContext())->reset_forTest();

    // Drop the collection so its UUID can no longer be resolved in the catalog, simulating a
    // recovery record whose persisted size metadata references a now-missing collection.
    {
        DBDirectClient client(_opCtx);
        ASSERT_TRUE(client.dropCollection(_nss1));
    }

    ASSERT_THROWS_CODE(
        restoreFromCheckpointAndGetSession(_opCtx, sessionId, txnNumber, std::move(recoveryRecord)),
        AssertionException,
        12615200);
}

TEST_F(PreparedSizeMetadataTest, PrepareAndCommitTransactionWriteHashToSizeMetadata) {
    unittest::ServerParameterGuard flagReplicatedFastCount("featureFlagReplicatedFastCount", true);
    unittest::ServerParameterGuard flagPerDocValidation(
        "featureFlagContinuousInternodeValidationPerDocument", true);
    unittest::ServerParameterGuard flagRecordIdsReplicated("featureFlagRecordIdsReplicated", true);

    const auto hashNss1 =
        NamespaceString::createNamespaceString_forTest("replicated_fast_count_test", "hash_coll1");
    const auto hashNss2 =
        NamespaceString::createNamespaceString_forTest("replicated_fast_count_test", "hash_coll2");
    ASSERT_OK(createCollection(_opCtx, hashNss1.dbName(), BSON("create" << hashNss1.coll())));
    ASSERT_OK(createCollection(_opCtx, hashNss2.dbName(), BSON("create" << hashNss2.coll())));
    const auto hashUuid1 = acquireCollection(_opCtx,
                                             CollectionAcquisitionRequest::fromOpCtx(
                                                 _opCtx, hashNss1, AcquisitionPrerequisites::kRead),
                                             LockMode::MODE_IS)
                               .uuid();
    const auto hashUuid2 = acquireCollection(_opCtx,
                                             CollectionAcquisitionRequest::fromOpCtx(
                                                 _opCtx, hashNss2, AcquisitionPrerequisites::kRead),
                                             LockMode::MODE_IS)
                               .uuid();

    const BSONObj deletedDoc = BSON("_id" << 2 << "data" << "to_delete");
    {
        auto coll1 = acquireCollection(_opCtx,
                                       CollectionAcquisitionRequest::fromOpCtx(
                                           _opCtx, hashNss1, AcquisitionPrerequisites::kWrite),
                                       MODE_IX);
        WriteUnitOfWork wuow{_opCtx};
        ASSERT_OK(Helpers::insert(_opCtx, coll1.getCollectionPtr(), deletedDoc));
        wuow.commit();
    }

    auto sessionId = makeLogicalSessionIdForTest();
    TxnNumber txnNumber(0);
    BSONObj docAUpdated;

    beginTxn(sessionId, txnNumber, [&](OperationContext* opCtx) {
        {
            auto coll1 = acquireCollection(opCtx,
                                           CollectionAcquisitionRequest::fromOpCtx(
                                               opCtx, hashNss1, AcquisitionPrerequisites::kWrite),
                                           MODE_IX);
            {
                WriteUnitOfWork wuow{opCtx};
                ASSERT_OK(Helpers::insert(opCtx, coll1.getCollectionPtr(), docA));
                ASSERT_OK(Helpers::insert(opCtx, coll1.getCollectionPtr(), docB));
                wuow.commit();
            }
            {
                WriteUnitOfWork wuow{opCtx};
                Helpers::update(
                    opCtx, coll1, BSON("_id" << 0), BSON("$set" << BSON("data" << "updated")));
                wuow.commit();
            }
            docAUpdated = Helpers::findOneForTesting(opCtx, coll1, BSON("_id" << 0)).getOwned();
            const auto deletedRid = Helpers::findOne(opCtx, coll1, BSON("_id" << 2));
            ASSERT_FALSE(deletedRid.isNull());
            {
                WriteUnitOfWork wuow{opCtx};
                Helpers::deleteByRid(opCtx, coll1, deletedRid);
                wuow.commit();
            }
        }
        {
            auto coll2 = acquireCollection(opCtx,
                                           CollectionAcquisitionRequest::fromOpCtx(
                                               opCtx, hashNss2, AcquisitionPrerequisites::kWrite),
                                           MODE_IX);
            WriteUnitOfWork wuow{opCtx};
            ASSERT_OK(Helpers::insert(opCtx, coll2.getCollectionPtr(), docC));
            wuow.commit();
        }
    });

    const CollectionHash expectedHash1 = repl::computeDocValidationHash(docAUpdated) ^
        repl::computeDocValidationHash(docB) ^ repl::computeDocValidationHash(deletedDoc);
    const CollectionHash expectedHash2 = repl::computeDocValidationHash(docC);
    const std::vector<ExpectedSizeEntry> expectedEntries{
        {hashUuid1,
         docAUpdated.objsize() + docB.objsize() - deletedDoc.objsize(),
         1,
         expectedHash1},
        {hashUuid2, docC.objsize(), 1, expectedHash2},
    };

    const auto prepareTs = prepareTxn(sessionId, txnNumber);

    auto txnRecord = getTxnRecord(sessionId);
    ASSERT_TRUE(txnRecord.getSizeMetadata().has_value());
    assertSizeMetadata(*txnRecord.getSizeMetadata(), expectedEntries);

    commitPreparedTxn(sessionId, txnNumber, prepareTs);

    repl::OplogInterfaceLocal oplogInterface(_opCtx);
    auto oplogIter = oplogInterface.makeIterator();
    auto commitOplogObj = unittest::assertGet(oplogIter->next()).first;
    auto commitEntry = unittest::assertGet(repl::OplogEntry::parse(commitOplogObj));

    ASSERT_TRUE(commitEntry.getSizeMetadata().has_value());
    const auto* multiOpMeta =
        std::get_if<std::vector<MultiOpSizeMetadata>>(&commitEntry.getSizeMetadata().value());
    ASSERT_NE(multiOpMeta, nullptr);
    assertSizeMetadata(*multiOpMeta, expectedEntries);
}

TEST_F(PreparedSizeMetadataTest,
       RestorePreciseCheckpointPreservesHashAndCommitWritesHashToOplogEntry) {
    unittest::ServerParameterGuard flagReplicatedFastCount("featureFlagReplicatedFastCount", true);
    unittest::ServerParameterGuard flagPerDocValidation(
        "featureFlagContinuousInternodeValidationPerDocument", true);
    unittest::ServerParameterGuard flagRecordIdsReplicated("featureFlagRecordIdsReplicated", true);

    const auto [hashNss1, hashUuid1] = createHashCollection("hash_coll1");
    const auto [hashNss2, hashUuid2] = createHashCollection("hash_coll2");

    auto sessionId = makeLogicalSessionIdForTest();
    TxnNumber txnNumber(0);
    BSONObj docAUpdated;

    beginTxn(sessionId, txnNumber, [&](OperationContext* opCtx) {
        {
            auto coll1 = acquireCollection(opCtx,
                                           CollectionAcquisitionRequest::fromOpCtx(
                                               opCtx, hashNss1, AcquisitionPrerequisites::kWrite),
                                           MODE_IX);
            {
                WriteUnitOfWork wuow{opCtx};
                ASSERT_OK(Helpers::insert(opCtx, coll1.getCollectionPtr(), docA));
                ASSERT_OK(Helpers::insert(opCtx, coll1.getCollectionPtr(), docB));
                wuow.commit();
            }
            {
                WriteUnitOfWork wuow{opCtx};
                Helpers::update(
                    opCtx, coll1, BSON("_id" << 0), BSON("$set" << BSON("data" << "updated")));
                wuow.commit();
            }
            docAUpdated = Helpers::findOneForTesting(opCtx, coll1, BSON("_id" << 0)).getOwned();
        }
        {
            auto coll2 = acquireCollection(opCtx,
                                           CollectionAcquisitionRequest::fromOpCtx(
                                               opCtx, hashNss2, AcquisitionPrerequisites::kWrite),
                                           MODE_IX);
            WriteUnitOfWork wuow{opCtx};
            ASSERT_OK(Helpers::insert(opCtx, coll2.getCollectionPtr(), docC));
            wuow.commit();
        }
    });

    const CollectionHash expectedHash1 =
        repl::computeDocValidationHash(docAUpdated) ^ repl::computeDocValidationHash(docB);
    const CollectionHash expectedHash2 = repl::computeDocValidationHash(docC);
    const std::vector<ExpectedSizeEntry> expectedEntries{
        {hashUuid1, docAUpdated.objsize() + docB.objsize(), 2, expectedHash1},
        {hashUuid2, docC.objsize(), 1, expectedHash2},
    };

    auto recoveryRecord = prepareTxnAndCaptureRecoveryRecord(sessionId, txnNumber);
    const auto prepareTs = recoveryRecord.getPrepareTimestamp();
    ASSERT_TRUE(recoveryRecord.getSizeMetadata().has_value());
    assertSizeMetadata(*recoveryRecord.getSizeMetadata(), expectedEntries);

    SessionCatalog::get(getServiceContext())->reset_forTest();

    {
        auto session = restoreFromCheckpointAndGetSession(
            _opCtx, sessionId, txnNumber, std::move(recoveryRecord));
        auto txnParticipant = TransactionParticipant::get(_opCtx);
        const auto restoredSizeMetadata = txnParticipant.getPreparedSizeMetadata();
        ASSERT_TRUE(restoredSizeMetadata.has_value());
        assertSizeMetadata(*restoredSizeMetadata, expectedEntries);

        txnParticipant.stashTransactionResources(_opCtx);
    }

    commitPreparedTxn(sessionId, txnNumber, prepareTs);
    assertLatestCommitOplogSizeMetadata(expectedEntries);
}

TEST_F(PreparedSizeMetadataTest,
       ReconstructPreparedTransactionsPreservesPersistedSizeMetadataAndHash) {
    ScopedHashFlags flags;
    const auto sessionId = makeLogicalSessionIdForTest();
    const TxnNumber txnNumber(0);
    auto expectedEntries = runTwoCollHashTxn("reconstruct", sessionId, txnNumber);

    const auto prepareTs = prepareTxn(sessionId, txnNumber);
    const auto txnRecordBeforeReset = getTxnRecord(sessionId);
    ASSERT_TRUE(txnRecordBeforeReset.getSizeMetadata().has_value());
    assertSizeMetadata(*txnRecordBeforeReset.getSizeMetadata(), expectedEntries);

    // Replace m[0].h in config.transactions with a sentinel hash without touching the prepare
    // oplog entry, proving reconstruction reads persisted sizeMetadata rather than recomputing
    // from the oplog.
    const CollectionHash sentinelHash{0xdeadbeefcafebabeULL};
    const auto sentinelUuid = (*txnRecordBeforeReset.getSizeMetadata())[0].getUuid();
    {
        auto txnColl = acquireCollection(_opCtx,
                                         CollectionAcquisitionRequest::fromOpCtx(
                                             _opCtx,
                                             NamespaceString::kSessionTransactionsTableNamespace,
                                             AcquisitionPrerequisites::kWrite),
                                         MODE_IX);
        WriteUnitOfWork wuow{_opCtx};
        Helpers::update(_opCtx,
                        txnColl,
                        BSON("_id" << sessionId.toBSON()),
                        BSON("$set" << BSON("m.0.h" << sentinelHash)));
        wuow.commit();
    }
    for (auto& entry : expectedEntries) {
        if (entry.uuid == sentinelUuid) {
            entry.h = sentinelHash;
        }
    }

    // Disable replicated fast count during reconstruction and the in-memory check to prove durable
    // sizeMetadata is restored unconditionally (not gated on fast count being enabled during
    // recovery), then re-enable before commit.
    {
        FailPointEnableBlock disableFastCount("disableReplicatedFastCount");
        SessionCatalog::get(getServiceContext())->reset_forTest();
        reconstructPreparedTransactions(_opCtx, repl::OplogApplication::Mode::kStableRecovering);
        assertPreparedSizeMetadata(sessionId, txnNumber, expectedEntries);
    }

    commitPreparedTxn(sessionId, txnNumber, prepareTs);
    assertLatestCommitOplogSizeMetadata(expectedEntries);
}

// ASC / classic oplog reconstruction replays the prepare oplog chain, so when 'm' is absent from
// config.transactions it falls back to aggregating sizeMetadata from the oplog entries.
TEST_F(PreparedSizeMetadataTest, OplogReconstructionFallsBackToOplogWhenSizeMetadataAbsent) {
    ScopedHashFlags flags;
    const auto sessionId = makeLogicalSessionIdForTest();
    const TxnNumber txnNumber(0);
    const auto expectedEntries = runTwoCollHashTxn("reconstruct_fallback", sessionId, txnNumber);

    const auto prepareTs = prepareTxn(sessionId, txnNumber);
    unsetTxnRecordSizeMetadata(sessionId);

    reconstructAndVerifyCommit(sessionId, txnNumber, prepareTs, expectedEntries);
}

TEST_F(PreparedSizeMetadataTest, PreparedTxnDeletePreservesHashAcrossRecovery) {
    ScopedHashFlags flags;
    const auto [hashNss, hashUuid] = createHashCollection("delete_recovery_coll");

    const BSONObj deletedDoc = BSON("_id" << 2 << "data" << "to_delete");
    {
        auto coll = acquireCollection(_opCtx,
                                      CollectionAcquisitionRequest::fromOpCtx(
                                          _opCtx, hashNss, AcquisitionPrerequisites::kWrite),
                                      MODE_IX);
        WriteUnitOfWork wuow{_opCtx};
        ASSERT_OK(Helpers::insert(_opCtx, coll.getCollectionPtr(), deletedDoc));
        wuow.commit();
    }

    const auto sessionId = makeLogicalSessionIdForTest();
    const TxnNumber txnNumber(0);
    beginTxn(sessionId, txnNumber, [&](OperationContext* opCtx) {
        auto coll = acquireCollection(opCtx,
                                      CollectionAcquisitionRequest::fromOpCtx(
                                          opCtx, hashNss, AcquisitionPrerequisites::kWrite),
                                      MODE_IX);
        const auto deletedRid = Helpers::findOne(opCtx, coll, BSON("_id" << 2));
        ASSERT_FALSE(deletedRid.isNull());
        WriteUnitOfWork wuow{opCtx};
        Helpers::deleteByRid(opCtx, coll, deletedRid);
        wuow.commit();
    });

    const std::vector<ExpectedSizeEntry> expectedEntries{
        {hashUuid, -deletedDoc.objsize(), -1, repl::computeDocValidationHash(deletedDoc)},
    };

    const auto prepareTs = prepareTxn(sessionId, txnNumber);
    const auto txnRecordBeforeReset = getTxnRecord(sessionId);
    ASSERT_TRUE(txnRecordBeforeReset.getSizeMetadata().has_value());
    assertSizeMetadata(*txnRecordBeforeReset.getSizeMetadata(), expectedEntries);

    reconstructAndVerifyCommit(sessionId, txnNumber, prepareTs, expectedEntries);
}

TEST_F(PreparedSizeMetadataTest,
       ReconstructPreparedTransactionsFallbackAggregatesLinkedApplyOpsChain) {
    ScopedHashFlags flags;
    // Force a split after every 2 ops, so 4 total ops yields 2 linked applyOps entries.
    unittest::ServerParameterGuard maxOps("maxNumberOfTransactionOperationsInSingleOplogEntry", 2);

    const auto sessionId = makeLogicalSessionIdForTest();
    const TxnNumber txnNumber(0);
    const auto expectedEntries = runTwoCollHashTxn("reconstruct_chain", sessionId, txnNumber);

    const auto prepareTs = prepareTxn(sessionId, txnNumber);

    // Verify the prepare oplog entry links to a prior partial applyOps entry via prevOpTime.
    {
        repl::OplogInterfaceLocal oplogInterface(_opCtx);
        auto oplogIter = oplogInterface.makeIterator();
        auto prepareObj = unittest::assertGet(oplogIter->next()).first;
        auto prepareEntry = unittest::assertGet(repl::OplogEntry::parse(prepareObj));
        ASSERT_TRUE(prepareEntry.getPrevWriteOpTimeInTransaction().has_value());

        auto prevObj = unittest::assertGet(oplogIter->next()).first;
        auto prevEntry = unittest::assertGet(repl::OplogEntry::parse(prevObj));
        EXPECT_EQ(prevEntry.getOpTime(), *prepareEntry.getPrevWriteOpTimeInTransaction());
        ASSERT_TRUE(prevEntry.isPartialTransaction());
    }

    unsetTxnRecordSizeMetadata(sessionId);
    reconstructAndVerifyCommit(sessionId, txnNumber, prepareTs, expectedEntries);
}

TEST_F(PreparedSizeMetadataTest,
       ReconstructPreparedTransactionsWriteConflictRetryPreservesSizeMetadataAndHash) {
    ScopedHashFlags flags;
    const auto sessionId = makeLogicalSessionIdForTest();
    const TxnNumber txnNumber(0);
    const auto expectedEntries = runTwoCollHashTxn("reconstruct_wce", sessionId, txnNumber);

    const auto prepareTs = prepareTxn(sessionId, txnNumber);
    FailPointEnableBlock wceFailPoint("applyPrepareTxnOpsFailsWithWriteConflict",
                                      FailPoint::ModeOptions{FailPoint::nTimes, 1});
    reconstructAndVerifyCommit(sessionId, txnNumber, prepareTs, expectedEntries);
    // wait(0) reads the entry count non-blockingly so a missed failpoint fails instead of hanging.
    EXPECT_EQ(wceFailPoint.wait(0), 1);
}

}  // namespace
}  // namespace mongo::replicated_fast_count
