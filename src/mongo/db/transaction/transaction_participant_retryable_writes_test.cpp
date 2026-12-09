// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/timestamp.h"
#include "mongo/bson/util/builder.h"
#include "mongo/bson/util/builder_fwd.h"
#include "mongo/client/dbclient_cursor.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/exec/document_value/value.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/op_observer/op_observer.h"
#include "mongo/db/op_observer/op_observer_noop.h"
#include "mongo/db/op_observer/op_observer_registry.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/repl/mock_repl_coord_server_fixture.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/oplog_entry_gen.h"
#include "mongo/db/repl/oplog_entry_test_helpers.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/repl/storage_interface_impl.h"
#include "mongo/db/server_options.h"
#include "mongo/db/service_context.h"
#include "mongo/db/session/logical_session_id.h"
#include "mongo/db/session/logical_session_id_gen.h"
#include "mongo/db/session/logical_session_id_helpers.h"
#include "mongo/db/session/session.h"
#include "mongo/db/session/session_catalog.h"
#include "mongo/db/session/session_catalog_mongod.h"
#include "mongo/db/session/session_txn_record_gen.h"
#include "mongo/db/shard_role/lock_manager/lock_manager_defs.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/db/transaction/session_catalog_mongod_transaction_interface_impl.h"
#include "mongo/db/transaction/session_table.h"
#include "mongo/db/transaction/session_table_manager.h"
#include "mongo/db/transaction/transaction_operations.h"
#include "mongo/db/transaction/transaction_participant.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/unittest/death_test.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/duration.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kTest

namespace mongo {
namespace {

const NamespaceString kNss = NamespaceString::createNamespaceString_forTest("TestDB", "TestColl");

/**
 * Creates an OplogEntry with given parameters and preset defaults for this test suite.
 */
repl::OplogEntry makeOplogEntry(repl::OpTime opTime,
                                repl::OpTypeEnum opType,
                                BSONObj object,
                                OperationSessionInfo sessionInfo,
                                Date_t wallClockTime,
                                const std::vector<StmtId>& stmtIds,
                                boost::optional<repl::OpTime> prevWriteOpTimeInTransaction) {
    return {repl::DurableOplogEntry(
        opTime,                        // optime
        opType,                        // opType
        kNss,                          // namespace
        boost::none,                   // uuid
        boost::none,                   // fromMigrate
        boost::none,                   // checkExistenceForDiffInsert
        boost::none,                   // versionContext
        0,                             // version
        object,                        // o
        boost::none,                   // o2
        sessionInfo,                   // sessionInfo
        boost::none,                   // upsert
        wallClockTime,                 // wall clock time
        stmtIds,                       // statement ids
        prevWriteOpTimeInTransaction,  // optime of previous write within same transaction
        boost::none,                   // pre-image optime
        boost::none,                   // post-image optime
        boost::none,                   // ShardId of resharding recipient
        boost::none,                   // _id
        boost::none)};                 // needsRetryImage
}

class OpObserverMock : public OpObserverNoop {
public:
    void onTransactionPrepare(
        OperationContext* opCtx,
        const std::vector<OplogSlot>& reservedSlots,
        const TransactionOperations& transactionOperations,
        const ApplyOpsOplogSlotAndOperationAssignment& applyOpsOperationAssignment,
        size_t numberOfPrePostImagesToWrite,
        Date_t wallClockTime,
        OpStateAccumulator* opAccumulator = nullptr) override {
        ASSERT_TRUE(shard_role_details::getLocker(opCtx)->inAWriteUnitOfWork());

        uassert(ErrorCodes::OperationFailed,
                "onTransactionPrepare() failed",
                !onTransactionPrepareThrowsException);

        onTransactionPrepareFn();
    }

    bool onTransactionPrepareThrowsException = false;
    bool transactionPrepared = false;
    std::function<void()> onTransactionPrepareFn = [this]() {
        transactionPrepared = true;
    };

    void onUnpreparedTransactionCommit(
        OperationContext* opCtx,
        const std::vector<OplogSlot>& reservedSlots,
        const TransactionOperations& transactionOperations,
        const ApplyOpsOplogSlotAndOperationAssignment& applyOpsOperationAssignment,
        OpStateAccumulator* opAccumulator = nullptr) override {
        ASSERT_TRUE(shard_role_details::getLocker(opCtx)->inAWriteUnitOfWork());

        uassert(ErrorCodes::OperationFailed,
                "onUnpreparedTransactionCommit() failed",
                !onUnpreparedTransactionCommitThrowsException);

        onUnpreparedTransactionCommitFn();
    }

    bool onUnpreparedTransactionCommitThrowsException = false;
    bool unpreparedTransactionCommitted = false;

    std::function<void()> onUnpreparedTransactionCommitFn = [this]() {
        unpreparedTransactionCommitted = true;
    };


    void onPreparedTransactionCommit(OperationContext* opCtx,
                                     OplogSlot commitOplogEntryOpTime,
                                     Timestamp commitTimestamp) noexcept override {
        ASSERT_TRUE(shard_role_details::getLocker(opCtx)->inAWriteUnitOfWork());
        OpObserverNoop::onPreparedTransactionCommit(opCtx, commitOplogEntryOpTime, commitTimestamp);

        uassert(ErrorCodes::OperationFailed,
                "onPreparedTransactionCommit() failed",
                !onPreparedTransactionCommitThrowsException);

        onPreparedTransactionCommitFn(commitOplogEntryOpTime, commitTimestamp);
    }

    bool onPreparedTransactionCommitThrowsException = false;
    bool preparedTransactionCommitted = false;
    std::function<void(OplogSlot, Timestamp)> onPreparedTransactionCommitFn =
        [this](OplogSlot commitOplogEntryOpTime, Timestamp commitTimestamp) {
            preparedTransactionCommitted = true;
        };

    repl::OpTime onDropCollection(OperationContext* opCtx,
                                  const NamespaceString& collectionName,
                                  const UUID& uuid,
                                  std::uint64_t numRecords,
                                  bool markFromMigrate,
                                  bool isViewlessTimeseries) override {
        // If the oplog is not disabled for this namespace, then we need to reserve an op time for
        // the drop.
        if (!repl::ReplicationCoordinator::get(opCtx)->isOplogDisabledFor(opCtx, collectionName)) {
            OpObserver::Times::get(opCtx).reservedOpTimes.push_back(dropOpTime);
        }
        return {};
    }

    const repl::OpTime dropOpTime = {Timestamp(Seconds(100), 1U), 1LL};
};

class TransactionParticipantRetryableWritesTest : public MockReplCoordServerFixture {
protected:
    void setUp() override {
        MockReplCoordServerFixture::setUp();
        const auto service = opCtx()->getServiceContext();
        repl::StorageInterface::set(service, std::make_unique<repl::StorageInterfaceImpl>());
        MongoDSessionCatalog::set(
            service,
            std::make_unique<MongoDSessionCatalog>(
                std::make_unique<MongoDSessionCatalogTransactionInterfaceImpl>()));
        auto mongoDSessionCatalog = MongoDSessionCatalog::get(opCtx());
        mongoDSessionCatalog->onStepUp(opCtx());

        const auto opObserverRegistry = dynamic_cast<OpObserverRegistry*>(service->getOpObserver());
        opObserverRegistry->addObserver(std::make_unique<OpObserverMock>());

        opCtx()->setLogicalSessionId(makeLogicalSessionIdForTest());
        opContextSession.emplace(opCtx());
    }

    void tearDown() override {
        opContextSession.reset();

        MockReplCoordServerFixture::tearDown();
    }

    static repl::OpTime logNoopOplogEntry(OperationContext* opCtx,
                                          const NamespaceString& nss,
                                          UUID uuid,
                                          const LogicalSessionId& lsid,
                                          TxnNumber txnNumber,
                                          const std::vector<StmtId>& stmtIds) {
        return logNoopOplogEntry(opCtx, nss, uuid, lsid, txnNumber, stmtIds, {});
    }

    static repl::OpTime logNoopOplogEntry(OperationContext* opCtx,
                                          const NamespaceString& nss,
                                          UUID uuid,
                                          const LogicalSessionId& lsid,
                                          TxnNumber txnNumber,
                                          const std::vector<StmtId>& stmtIds,
                                          repl::OpTime prevOpTime) {
        auto oplogEntry =
            repl::makeNoopMutableOplogEntry(nss, uuid, lsid, txnNumber, stmtIds, prevOpTime);
        return repl::logOp(opCtx, &oplogEntry);
    }

    static repl::OpTime logApplyOpsOplogEntry(OperationContext* opCtx,
                                              const NamespaceString& nss,
                                              UUID uuid,
                                              const LogicalSessionId& lsid,
                                              TxnNumber txnNumber,
                                              const std::vector<StmtId>& stmtIds,
                                              repl::OpTime prevOpTime) {
        std::vector<repl::ReplOperation> ops;
        for (auto i = 0; i < (int)stmtIds.size(); i++) {
            auto op = repl::MutableOplogEntry::makeInsertOperation(
                nss, uuid, BSON("_id" << i << "x" << i), BSON("_id" << i));
            op.setStatementIds({stmtIds[i]});
            ops.push_back(op);
        }
        OperationSessionInfo osi;
        osi.setSessionId(lsid);
        osi.setTxnNumber(txnNumber);
        auto oplogEntry = repl::makeApplyOpsMutableOplogEntry(
            ops, osi, Date_t::now(), /*stmtIds=*/{}, prevOpTime);
        return repl::logOp(opCtx, &oplogEntry);
    }

    repl::OpTime writeTxnRecord(TxnNumber txnNum,
                                const std::vector<StmtId>& stmtIds,
                                repl::OpTime prevOpTime,
                                boost::optional<DurableTxnStateEnum> txnState) {
        opCtx()->setTxnNumber(txnNum);
        const auto session = OperationContextSession::get(opCtx());
        auto txnParticipant = TransactionParticipant::get(opCtx());
        txnParticipant.beginOrContinue(opCtx(),
                                       {txnNum},
                                       /*autocommit=*/boost::none,
                                       TransactionParticipant::TransactionActions::kNone);

        const auto uuid = UUID::gen();

        AutoGetCollection autoColl(opCtx(), kNss, MODE_IX);
        WriteUnitOfWork wuow(opCtx());
        const auto opTime = [&] {
            if (isInternalSessionForRetryableWrite(*opCtx()->getLogicalSessionId())) {
                return logApplyOpsOplogEntry(
                    opCtx(), kNss, uuid, session->getSessionId(), txnNum, stmtIds, prevOpTime);
            }
            return logNoopOplogEntry(
                opCtx(), kNss, uuid, session->getSessionId(), txnNum, stmtIds, prevOpTime);
        }();

        SessionTxnRecord sessionTxnRecord;
        auto sessionId = session->getSessionId();
        sessionTxnRecord.setSessionId(sessionId);
        if (isInternalSessionForRetryableWrite(sessionId)) {
            sessionTxnRecord.setParentSessionId(*getParentSessionId(sessionId));
        }
        sessionTxnRecord.setTxnNum(txnNum);
        sessionTxnRecord.setLastWriteOpTime(opTime);
        sessionTxnRecord.setLastWriteDate(Date_t::now());
        sessionTxnRecord.setState(txnState);
        txnParticipant.onWriteOpCompletedOnPrimary(opCtx(), stmtIds, sessionTxnRecord);
        wuow.commit();

        return opTime;
    }

    void assertTxnRecord(TxnNumber txnNum,
                         StmtId stmtId,
                         repl::OpTime opTime,
                         boost::optional<DurableTxnStateEnum> txnState) {
        const auto session = OperationContextSession::get(opCtx());

        DBDirectClient client(opCtx());
        FindCommandRequest findRequest{NamespaceString::kSessionTransactionsTableNamespace};
        findRequest.setFilter(BSON("_id" << session->getSessionId().toBSON()));
        auto cursor = client.find(std::move(findRequest));
        ASSERT(cursor);
        ASSERT(cursor->more());

        auto txnRecordObj = cursor->next();
        auto txnRecord = SessionTxnRecord::parse(
            txnRecordObj, IDLParserContext("SessionEntryWrittenAtFirstWrite"));
        ASSERT(!cursor->more());
        ASSERT_EQ(session->getSessionId(), txnRecord.getSessionId());
        ASSERT_EQ(txnNum, txnRecord.getTxnNum());
        ASSERT_EQ(opTime, txnRecord.getLastWriteOpTime());
        ASSERT(txnRecord.getState() == txnState);
        ASSERT_EQ(txnState != boost::none,
                  txnRecordObj.hasField(SessionTxnRecord::kStateFieldName));

        auto txnParticipant = TransactionParticipant::get(opCtx());
        ASSERT_EQ(opTime, txnParticipant.getLastWriteOpTime());

        txnParticipant.invalidate(opCtx());
        txnParticipant.refreshFromStorageIfNeeded(opCtx());
        ASSERT_EQ(opTime, txnParticipant.getLastWriteOpTime());
    }

protected:
    boost::optional<OperationContextSession> opContextSession;
};

class ShardTransactionParticipantRetryableWritesTest
    : public TransactionParticipantRetryableWritesTest {
protected:
    void setUp() override {
        TransactionParticipantRetryableWritesTest::setUp();
        serverGlobalParams.clusterRole = ClusterRole::ShardServer;
    }

    void tearDown() final {
        serverGlobalParams.clusterRole = ClusterRole::None;
        TransactionParticipantRetryableWritesTest::tearDown();
    }
};

TEST_F(TransactionParticipantRetryableWritesTest, SessionEntryNotWrittenOnBegin) {
    const auto& sessionId = *opCtx()->getLogicalSessionId();
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());

    const TxnNumber txnNum = 20;
    opCtx()->setTxnNumber(txnNum);
    txnParticipant.beginOrContinue(opCtx(),
                                   {txnNum},
                                   /*autocommit=*/boost::none,
                                   TransactionParticipant::TransactionActions::kNone);
    ASSERT(txnParticipant.getLastWriteOpTime().isNull());

    DBDirectClient client(opCtx());
    FindCommandRequest findRequest{NamespaceString::kSessionTransactionsTableNamespace};
    findRequest.setFilter(BSON("_id" << sessionId.toBSON()));
    auto cursor = client.find(std::move(findRequest));
    ASSERT(cursor);
    ASSERT(!cursor->more());
}

TEST_F(TransactionParticipantRetryableWritesTest, SessionEntryWrittenAtFirstWrite) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());

    const auto& sessionId = *opCtx()->getLogicalSessionId();
    const TxnNumber txnNum = 21;
    opCtx()->setTxnNumber(txnNum);
    txnParticipant.beginOrContinue(opCtx(),
                                   {txnNum},
                                   /*autocommit=*/boost::none,
                                   TransactionParticipant::TransactionActions::kNone);

    const auto opTime = writeTxnRecord(txnNum, {0}, {}, boost::none);

    DBDirectClient client(opCtx());
    FindCommandRequest findRequest{NamespaceString::kSessionTransactionsTableNamespace};
    findRequest.setFilter(BSON("_id" << sessionId.toBSON()));
    auto cursor = client.find(std::move(findRequest));
    ASSERT(cursor);
    ASSERT(cursor->more());

    auto txnRecord = SessionTxnRecord::parse(cursor->next(),
                                             IDLParserContext("SessionEntryWrittenAtFirstWrite"));
    ASSERT(!cursor->more());
    ASSERT_EQ(sessionId, txnRecord.getSessionId());
    ASSERT_EQ(txnNum, txnRecord.getTxnNum());
    ASSERT_EQ(opTime, txnRecord.getLastWriteOpTime());
    ASSERT(!txnRecord.getState());
    ASSERT_EQ(opTime, txnParticipant.getLastWriteOpTime());
}

TEST_F(TransactionParticipantRetryableWritesTest,
       StartingNewerTransactionUpdatesThePersistedSession) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());

    const auto& sessionId = *opCtx()->getLogicalSessionId();

    const auto firstOpTime = writeTxnRecord(100, {0}, {}, boost::none);
    const auto secondOpTime = writeTxnRecord(200, {1}, firstOpTime, boost::none);

    DBDirectClient client(opCtx());
    FindCommandRequest findRequest{NamespaceString::kSessionTransactionsTableNamespace};
    findRequest.setFilter(BSON("_id" << sessionId.toBSON()));
    auto cursor = client.find(std::move(findRequest));
    ASSERT(cursor);
    ASSERT(cursor->more());

    auto txnRecord = SessionTxnRecord::parse(cursor->next(),
                                             IDLParserContext("SessionEntryWrittenAtFirstWrite"));
    ASSERT(!cursor->more());
    ASSERT_EQ(sessionId, txnRecord.getSessionId());
    ASSERT_EQ(200, txnRecord.getTxnNum());
    ASSERT_EQ(secondOpTime, txnRecord.getLastWriteOpTime());
    ASSERT(!txnRecord.getState());
    ASSERT_EQ(secondOpTime, txnParticipant.getLastWriteOpTime());

    txnParticipant.invalidate(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());
    ASSERT_EQ(secondOpTime, txnParticipant.getLastWriteOpTime());
}

TEST_F(TransactionParticipantRetryableWritesTest, TransactionTableUpdatesReplaceEntireDocument) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());

    const auto firstOpTime = writeTxnRecord(100, {0}, {}, boost::none);
    assertTxnRecord(100, 0, firstOpTime, boost::none);
    const auto secondOpTime =
        writeTxnRecord(300, {2}, firstOpTime, DurableTxnStateEnum::kCommitted);
    assertTxnRecord(300, 2, secondOpTime, DurableTxnStateEnum::kCommitted);
    const auto thirdOpTime = writeTxnRecord(400, {3}, secondOpTime, boost::none);
    assertTxnRecord(400, 3, thirdOpTime, boost::none);
}

TEST_F(TransactionParticipantRetryableWritesTest,
       TransactionTableUpdatesReplaceEntireDocumentMultiStmtIds) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());

    const auto firstOpTime = writeTxnRecord(100, {0, 1}, {}, boost::none);
    assertTxnRecord(100, 0, firstOpTime, boost::none);
    assertTxnRecord(100, 1, firstOpTime, boost::none);
    const auto secondOpTime =
        writeTxnRecord(300, {2, 3}, firstOpTime, DurableTxnStateEnum::kCommitted);
    assertTxnRecord(300, 2, secondOpTime, DurableTxnStateEnum::kCommitted);
    assertTxnRecord(300, 3, secondOpTime, DurableTxnStateEnum::kCommitted);
    const auto thirdOpTime = writeTxnRecord(400, {4, 5}, secondOpTime, boost::none);
    assertTxnRecord(400, 4, thirdOpTime, boost::none);
    assertTxnRecord(400, 5, thirdOpTime, boost::none);
}

TEST_F(TransactionParticipantRetryableWritesTest, StartingOldTxnShouldAssert) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());

    const TxnNumber txnNum = 20;
    opCtx()->setTxnNumber(txnNum);
    txnParticipant.beginOrContinue(opCtx(),
                                   {txnNum},
                                   /*autocommit=*/boost::none,
                                   TransactionParticipant::TransactionActions::kNone);

    ASSERT_THROWS_CODE(
        txnParticipant.beginOrContinue(opCtx(),
                                       {txnNum - 1},
                                       /*autocommit=*/boost::none,
                                       TransactionParticipant::TransactionActions::kNone),
        AssertionException,
        ErrorCodes::TransactionTooOld);
    ASSERT(txnParticipant.getLastWriteOpTime().isNull());
}

TEST_F(TransactionParticipantRetryableWritesTest,
       OlderRetryableWriteFailsOnSessionWithNewerRetryableWrite) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());
    const TxnNumber txnNum = 22;
    opCtx()->setTxnNumber(txnNum);
    const auto& sessionId = *opCtx()->getLogicalSessionId();

    StringBuilder sb;
    sb << "Retryable write with txnNumber 21 is prohibited on session " << sessionId
       << " because a newer retryable write with txnNumber 22 has already started on this session.";
    txnParticipant.beginOrContinue(opCtx(),
                                   {txnNum},
                                   /*autocommit=*/boost::none,
                                   TransactionParticipant::TransactionActions::kNone);
    ASSERT_THROWS_WHAT(
        txnParticipant.beginOrContinue(opCtx(),
                                       {txnNum - 1},
                                       /*autocommit=*/boost::none,
                                       TransactionParticipant::TransactionActions::kNone),
        AssertionException,
        sb.str());
    ASSERT(txnParticipant.getLastWriteOpTime().isNull());
}

TEST_F(TransactionParticipantRetryableWritesTest,
       OldTransactionFailsOnSessionWithNewerRetryableWrite) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());
    const TxnNumberAndRetryCounter txnNumberAndRetryCounter1(21);
    const TxnNumberAndRetryCounter txnNumberAndRetryCounter2(22);
    opCtx()->setTxnNumber(txnNumberAndRetryCounter2.getTxnNumber());
    auto autocommit = false;
    const auto& sessionId = *opCtx()->getLogicalSessionId();

    StringBuilder sb;
    sb << "Cannot start transaction with " << txnNumberAndRetryCounter1.toBSON() << " on session "
       << sessionId
       << " because a newer retryable write with txnNumberAndRetryCounter { txnNumber: 22, "
          "txnRetryCounter: -1 } has already started on this session.";
    txnParticipant.beginOrContinue(opCtx(),
                                   txnNumberAndRetryCounter2,
                                   /*autocommit=*/boost::none,
                                   TransactionParticipant::TransactionActions::kNone);
    ASSERT_THROWS_WHAT(
        txnParticipant.beginOrContinue(opCtx(),
                                       txnNumberAndRetryCounter1,
                                       autocommit,
                                       TransactionParticipant::TransactionActions::kContinue),
        AssertionException,
        sb.str());
    ASSERT(txnParticipant.getLastWriteOpTime().isNull());
}

TEST_F(TransactionParticipantRetryableWritesTest, SessionTransactionsCollectionNotDefaultCreated) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());

    const auto& sessionId = *opCtx()->getLogicalSessionId();

    // Drop the transactions table
    BSONObj dropResult;
    DBDirectClient client(opCtx());
    const auto& nss = NamespaceString::kSessionTransactionsTableNamespace;
    ASSERT(client.runCommand(nss.dbName(), BSON("drop" << nss.coll()), dropResult));

    const TxnNumber txnNum = 21;
    opCtx()->setTxnNumber(txnNum);
    txnParticipant.beginOrContinue(opCtx(),
                                   {txnNum},
                                   /*autocommit=*/boost::none,
                                   TransactionParticipant::TransactionActions::kNone);

    AutoGetCollection autoColl(opCtx(), kNss, MODE_IX);
    WriteUnitOfWork wuow(opCtx());

    const auto uuid = UUID::gen();
    const auto opTime = logNoopOplogEntry(opCtx(), kNss, uuid, sessionId, txnNum, {0});
    SessionTxnRecord sessionTxnRecord;
    sessionTxnRecord.setSessionId(sessionId);
    sessionTxnRecord.setTxnNum(txnNum);
    sessionTxnRecord.setLastWriteOpTime(opTime);
    sessionTxnRecord.setLastWriteDate(Date_t::now());
    ASSERT_THROWS(txnParticipant.onWriteOpCompletedOnPrimary(opCtx(), {0}, sessionTxnRecord),
                  AssertionException);
}

TEST_F(TransactionParticipantRetryableWritesTest,
       CheckStatementExecutedSingleTransactionParticipant) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());

    const TxnNumber txnNum = 100;
    opCtx()->setTxnNumber(txnNum);
    txnParticipant.beginOrContinue(opCtx(),
                                   {txnNum},
                                   /*autocommit=*/boost::none,
                                   TransactionParticipant::TransactionActions::kNone);

    ASSERT(!txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 1000));
    ASSERT(!txnParticipant.checkStatementExecuted(opCtx(), 1000));
    const auto firstOpTime = writeTxnRecord(txnNum, {1000}, {}, boost::none);
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 1000));
    ASSERT(txnParticipant.checkStatementExecuted(opCtx(), 1000));

    ASSERT(!txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 2000));
    ASSERT(!txnParticipant.checkStatementExecuted(opCtx(), 2000));
    writeTxnRecord(txnNum, {2000}, firstOpTime, boost::none);
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 2000));
    ASSERT(txnParticipant.checkStatementExecuted(opCtx(), 2000));

    // Invalidate the session and ensure the statements still check out
    txnParticipant.invalidate(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());

    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 1000));
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 2000));

    ASSERT(txnParticipant.checkStatementExecuted(opCtx(), 1000));
    ASSERT(txnParticipant.checkStatementExecuted(opCtx(), 2000));
}

TEST_F(TransactionParticipantRetryableWritesTest, CheckStatementExecutedAndGetOpTime) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());

    const TxnNumber txnNum = 100;
    opCtx()->setTxnNumber(txnNum);
    txnParticipant.beginOrContinue(opCtx(),
                                   {txnNum},
                                   /*autocommit=*/boost::none,
                                   TransactionParticipant::TransactionActions::kNone);

    // Returns boost::none before the statement has executed.
    EXPECT_FALSE(txnParticipant.checkStatementExecutedAndGetOpTime(opCtx(), 1000));

    // Returns the opTime of the oplog entry generated by the original write.
    const auto firstOpTime = writeTxnRecord(txnNum, {1000}, {}, boost::none);
    EXPECT_EQ(firstOpTime, *txnParticipant.checkStatementExecutedAndGetOpTime(opCtx(), 1000));

    // Unwritten statements still report none.
    EXPECT_FALSE(txnParticipant.checkStatementExecutedAndGetOpTime(opCtx(), 2000));

    const auto secondOpTime = writeTxnRecord(txnNum, {2000}, firstOpTime, boost::none);
    EXPECT_EQ(secondOpTime, *txnParticipant.checkStatementExecutedAndGetOpTime(opCtx(), 2000));

    // After invalidating and refreshing from storage, the opTimes are still served without an
    // oplog scan.
    txnParticipant.invalidate(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());
    EXPECT_EQ(firstOpTime, *txnParticipant.checkStatementExecutedAndGetOpTime(opCtx(), 1000));
    EXPECT_EQ(secondOpTime, *txnParticipant.checkStatementExecutedAndGetOpTime(opCtx(), 2000));
}

TEST_F(ShardTransactionParticipantRetryableWritesTest,
       CheckStatementExecutedMultipleTransactionParticipants) {
    const auto parentLsid = *opCtx()->getLogicalSessionId();
    const TxnNumber parentTxnNumber = 100;
    opCtx()->setTxnNumber(parentTxnNumber);
    const auto childLsid = makeLogicalSessionIdWithTxnNumberAndUUID(parentLsid, parentTxnNumber);
    const TxnNumber childTxnNumber = 0;

    auto parentTxnParticipant = TransactionParticipant::get(opCtx());
    parentTxnParticipant.refreshFromStorageIfNeeded(opCtx());

    parentTxnParticipant.beginOrContinue(opCtx(),
                                         {parentTxnNumber},
                                         /*autocommit=*/boost::none,
                                         TransactionParticipant::TransactionActions::kNone);
    ASSERT(!parentTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 1000));
    ASSERT(!parentTxnParticipant.checkStatementExecuted(opCtx(), 1000));
    writeTxnRecord(parentTxnNumber, {1000}, {}, boost::none);
    ASSERT(parentTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 1000));
    ASSERT(parentTxnParticipant.checkStatementExecuted(opCtx(), 1000));

    opContextSession.reset();
    opCtx()->setLogicalSessionId(childLsid);
    opCtx()->setTxnNumber(childTxnNumber);
    opContextSession.emplace(opCtx());

    auto childTxnParticipant = TransactionParticipant::get(opCtx());
    childTxnParticipant.refreshFromStorageIfNeeded(opCtx());

    childTxnParticipant.beginOrContinue(opCtx(),
                                        {childTxnNumber},
                                        /*autocommit=*/boost::none,
                                        TransactionParticipant::TransactionActions::kNone);
    ASSERT(!childTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 2000));
    ASSERT(!childTxnParticipant.checkStatementExecuted(opCtx(), 2000));
    writeTxnRecord(childTxnNumber, {2000}, {}, DurableTxnStateEnum::kCommitted);
    ASSERT(childTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 2000));
    ASSERT(childTxnParticipant.checkStatementExecuted(opCtx(), 2000));

    // The transaction history is shared across associated TransactionParticipants.
    ASSERT(parentTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 2000));
    ASSERT(parentTxnParticipant.checkStatementExecuted(opCtx(), 2000));
    ASSERT(childTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 1000));
    ASSERT(childTxnParticipant.checkStatementExecuted(opCtx(), 1000));

    // Invalidate both sessions. Verify that refreshing only the child session causes both sessions
    // to be refreshed.
    parentTxnParticipant.invalidate(opCtx());
    childTxnParticipant.invalidate(opCtx());
    childTxnParticipant.refreshFromStorageIfNeeded(opCtx());

    ASSERT(parentTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 1000));
    ASSERT(parentTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 2000));
    ASSERT(parentTxnParticipant.checkStatementExecuted(opCtx(), 1000));
    ASSERT(parentTxnParticipant.checkStatementExecuted(opCtx(), 2000));

    ASSERT(childTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 1000));
    ASSERT(childTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 2000));
    ASSERT(childTxnParticipant.checkStatementExecuted(opCtx(), 1000));
    ASSERT(childTxnParticipant.checkStatementExecuted(opCtx(), 2000));
}

TEST_F(ShardTransactionParticipantRetryableWritesTest,
       CheckStatementExecutedIncludeCommitTimestamp_UnpreparedTransactionSingleApplyOps) {
    const auto parentLsid = *opCtx()->getLogicalSessionId();
    const TxnNumber parentTxnNumber = 100;
    const auto childLsid = makeLogicalSessionIdWithTxnNumberAndUUID(parentLsid, parentTxnNumber);
    const TxnNumber childTxnNumber = 0;
    const auto uuid = UUID::gen();

    OperationSessionInfo osi;
    osi.setSessionId(childLsid);
    osi.setTxnNumber(childTxnNumber);

    auto op0 = repl::MutableOplogEntry::makeInsertOperation(
        kNss, uuid, BSON("_id" << 0 << "x" << 10), BSON("_id" << 0));
    auto stmtId0 = 0;
    op0.setStatementIds({stmtId0});
    auto opTime0 = repl::OpTime(Timestamp(100, 0), 0);
    auto entry0 = repl::makeApplyOpsOplogEntry(opTime0,
                                               {op0},
                                               osi,
                                               Date_t::now(),
                                               /*stmtIds=*/{},
                                               /*prevWriteOpTimeInTransaction=*/repl::OpTime());

    insertOplogEntry(entry0);

    DBDirectClient client(opCtx());
    client.insert(NamespaceString::kSessionTransactionsTableNamespace, [&] {
        SessionTxnRecord sessionRecord;
        sessionRecord.setSessionId(childLsid);
        sessionRecord.setParentSessionId(parentLsid);
        sessionRecord.setTxnNum(childTxnNumber);
        sessionRecord.setLastWriteOpTime(entry0.getOpTime());
        sessionRecord.setLastWriteDate(entry0.getWallClockTime());
        sessionRecord.setState(DurableTxnStateEnum::kCommitted);
        return sessionRecord.toBSON();
    }());

    opCtx()->setTxnNumber(parentTxnNumber);
    opContextSession.emplace(opCtx());
    auto parentTxnParticipant = TransactionParticipant::get(opCtx());

    opContextSession.reset();
    opCtx()->setLogicalSessionId(childLsid);
    opCtx()->setTxnNumber(childTxnNumber);
    opCtx()->setInMultiDocumentTransaction();
    opContextSession.emplace(opCtx());
    auto childTxnParticipant = TransactionParticipant::get(opCtx());
    childTxnParticipant.refreshFromStorageIfNeeded(opCtx());

    // statement0 was executed in a transaction so the oplog entry should have a commit timestamp
    // whether or not the history check is performed in the session that ran the transaction.
    auto fetchedOplogEntry =
        childTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), stmtId0);
    ASSERT(fetchedOplogEntry);
    ASSERT_EQ(fetchedOplogEntry->getCommitTransactionTimestamp(),
              entry0.getOpTime().getTimestamp());

    fetchedOplogEntry =
        parentTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), stmtId0);
    ASSERT(fetchedOplogEntry);
    ASSERT_EQ(fetchedOplogEntry->getCommitTransactionTimestamp(),
              entry0.getOpTime().getTimestamp());
}

TEST_F(ShardTransactionParticipantRetryableWritesTest,
       CheckStatementExecutedIncludeCommitTimestamp_UnpreparedTransactionMultiApplyOps) {
    const auto parentLsid = *opCtx()->getLogicalSessionId();
    const TxnNumber parentTxnNumber = 100;
    const auto childLsid = makeLogicalSessionIdWithTxnNumberAndUUID(parentLsid, parentTxnNumber);
    const TxnNumber childTxnNumber = 0;
    const auto uuid = UUID::gen();

    OperationSessionInfo osi;
    osi.setSessionId(childLsid);
    osi.setTxnNumber(childTxnNumber);

    auto op0 = repl::MutableOplogEntry::makeInsertOperation(
        kNss, uuid, BSON("_id" << 0 << "x" << 10), BSON("_id" << 0));
    auto stmtId0 = 0;
    op0.setStatementIds({stmtId0});
    auto opTime0 = repl::OpTime(Timestamp(100, 0), 0);
    auto entry0 = repl::makeApplyOpsOplogEntry(opTime0,
                                               {op0},
                                               osi,
                                               Date_t::now(),
                                               /*stmtIds=*/{},
                                               /*prevWriteOpTimeInTransaction=*/repl::OpTime(),
                                               /*multiOpType=*/boost::none,
                                               repl::ApplyOpsType::kPartial);

    insertOplogEntry(entry0);

    auto op1 = repl::MutableOplogEntry::makeInsertOperation(
        kNss, uuid, BSON("_id" << 1 << "x" << 11), BSON("_id" << 1));
    auto opTime1 = repl::OpTime(Timestamp(101, 0), 0);
    auto entry1 = repl::makeApplyOpsOplogEntry(opTime1,
                                               {op1},
                                               osi,
                                               Date_t::now(),
                                               /*stmtIds=*/{},
                                               /*prevWriteOpTimeInTransaction=*/entry0.getOpTime(),
                                               /*multiOpType=*/boost::none,
                                               repl::ApplyOpsType::kTerminal);

    insertOplogEntry(entry1);

    DBDirectClient client(opCtx());
    client.insert(NamespaceString::kSessionTransactionsTableNamespace, [&] {
        SessionTxnRecord sessionRecord;
        sessionRecord.setSessionId(childLsid);
        sessionRecord.setParentSessionId(parentLsid);
        sessionRecord.setTxnNum(childTxnNumber);
        sessionRecord.setLastWriteOpTime(entry1.getOpTime());
        sessionRecord.setLastWriteDate(entry1.getWallClockTime());
        sessionRecord.setState(DurableTxnStateEnum::kCommitted);
        return sessionRecord.toBSON();
    }());

    opCtx()->setTxnNumber(parentTxnNumber);
    opContextSession.emplace(opCtx());
    auto parentTxnParticipant = TransactionParticipant::get(opCtx());

    opContextSession.reset();
    opCtx()->setLogicalSessionId(childLsid);
    opCtx()->setTxnNumber(childTxnNumber);
    opCtx()->setInMultiDocumentTransaction();
    opContextSession.emplace(opCtx());
    auto childTxnParticipant = TransactionParticipant::get(opCtx());
    childTxnParticipant.refreshFromStorageIfNeeded(opCtx());

    // statement0 was executed in a transaction so the oplog entry should have a commit timestamp
    // whether or not the history check is performed in the session that ran the transaction.
    auto fetchedOplogEntry =
        childTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), stmtId0);
    ASSERT(fetchedOplogEntry);
    ASSERT_EQ(fetchedOplogEntry->getCommitTransactionTimestamp(),
              entry1.getOpTime().getTimestamp());

    fetchedOplogEntry =
        parentTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), stmtId0);
    ASSERT(fetchedOplogEntry);
    ASSERT_EQ(fetchedOplogEntry->getCommitTransactionTimestamp(),
              entry1.getOpTime().getTimestamp());
}

TEST_F(ShardTransactionParticipantRetryableWritesTest,
       CheckStatementExecutedIncludeCommitTimestamp_PreparedTransactionSingleApplyOps) {
    const auto parentLsid = *opCtx()->getLogicalSessionId();
    const TxnNumber parentTxnNumber = 100;
    const auto childLsid = makeLogicalSessionIdWithTxnNumberAndUUID(parentLsid, parentTxnNumber);
    const TxnNumber childTxnNumber = 0;
    const auto uuid = UUID::gen();

    OperationSessionInfo osi;
    osi.setSessionId(childLsid);
    osi.setTxnNumber(childTxnNumber);

    auto op0 = repl::MutableOplogEntry::makeInsertOperation(
        kNss, uuid, BSON("_id" << 0 << "x" << 10), BSON("_id" << 0));
    auto stmtId0 = 0;
    op0.setStatementIds({stmtId0});
    auto opTime0 = repl::OpTime(Timestamp(100, 0), 0);
    auto entry0 = repl::makeApplyOpsOplogEntry(opTime0,
                                               {op0},
                                               osi,
                                               Date_t::now(),
                                               /*stmtIds=*/{},
                                               /*prevWriteOpTimeInTransaction=*/repl::OpTime(),
                                               /*multiOpType=*/boost::none,
                                               repl::ApplyOpsType::kPrepare);

    insertOplogEntry(entry0);

    auto commitTimestamp = Timestamp(101, 0);
    auto opTime1 = repl::OpTime(Timestamp(102, 0), 0);
    auto entry1 = repl::makeCommitTransactionOplogEntry(opTime1, osi, commitTimestamp, opTime0);

    insertOplogEntry(entry1);

    DBDirectClient client(opCtx());
    client.insert(NamespaceString::kSessionTransactionsTableNamespace, [&] {
        SessionTxnRecord sessionRecord;
        sessionRecord.setSessionId(childLsid);
        sessionRecord.setParentSessionId(parentLsid);
        sessionRecord.setTxnNum(childTxnNumber);
        sessionRecord.setLastWriteOpTime(entry1.getOpTime());
        sessionRecord.setLastWriteDate(entry1.getWallClockTime());
        sessionRecord.setState(DurableTxnStateEnum::kCommitted);
        return sessionRecord.toBSON();
    }());

    opCtx()->setTxnNumber(parentTxnNumber);
    opContextSession.emplace(opCtx());
    auto parentTxnParticipant = TransactionParticipant::get(opCtx());

    opContextSession.reset();
    opCtx()->setLogicalSessionId(childLsid);
    opCtx()->setTxnNumber(childTxnNumber);
    opCtx()->setInMultiDocumentTransaction();
    opContextSession.emplace(opCtx());
    auto childTxnParticipant = TransactionParticipant::get(opCtx());
    childTxnParticipant.refreshFromStorageIfNeeded(opCtx());

    // statement0 was executed in a transaction so the oplog entry should have a commit timestamp
    // whether or not the history check is performed in the session that ran the transaction.
    auto fetchedOplogEntry =
        childTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), stmtId0);
    ASSERT(fetchedOplogEntry);
    ASSERT_EQ(fetchedOplogEntry->getCommitTransactionTimestamp(), commitTimestamp);

    fetchedOplogEntry =
        parentTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), stmtId0);
    ASSERT(fetchedOplogEntry);
    ASSERT_EQ(fetchedOplogEntry->getCommitTransactionTimestamp(), commitTimestamp);
}

TEST_F(ShardTransactionParticipantRetryableWritesTest,
       CheckStatementExecutedIncludeCommitTimestamp_PreparedTransactionMultiApplyOps) {
    const auto parentLsid = *opCtx()->getLogicalSessionId();
    const TxnNumber parentTxnNumber = 100;
    const auto childLsid = makeLogicalSessionIdWithTxnNumberAndUUID(parentLsid, parentTxnNumber);
    const TxnNumber childTxnNumber = 0;
    const auto uuid = UUID::gen();

    OperationSessionInfo osi;
    osi.setSessionId(childLsid);
    osi.setTxnNumber(childTxnNumber);

    auto op0 = repl::MutableOplogEntry::makeInsertOperation(
        kNss, uuid, BSON("_id" << 0 << "x" << 10), BSON("_id" << 0));
    auto stmtId0 = 0;
    op0.setStatementIds({stmtId0});
    auto opTime0 = repl::OpTime(Timestamp(100, 0), 0);
    auto entry0 = repl::makeApplyOpsOplogEntry(opTime0,
                                               {op0},
                                               osi,
                                               Date_t::now(),
                                               /*stmtIds=*/{},
                                               /*prevWriteOpTimeInTransaction=*/repl::OpTime(),
                                               /*multiOpType=*/boost::none,
                                               repl::ApplyOpsType::kPartial);

    insertOplogEntry(entry0);

    auto op1 = repl::MutableOplogEntry::makeInsertOperation(
        kNss, uuid, BSON("_id" << 1 << "x" << 11), BSON("_id" << 1));
    auto opTime1 = repl::OpTime(Timestamp(101, 0), 0);
    auto entry1 = repl::makeApplyOpsOplogEntry(opTime1,
                                               {op1},
                                               osi,
                                               Date_t::now(),
                                               /*stmtIds=*/{},
                                               /*prevWriteOpTimeInTransaction=*/entry0.getOpTime(),
                                               /*multiOpType=*/boost::none,
                                               repl::ApplyOpsType::kPrepare);

    insertOplogEntry(entry1);

    auto commitTimestamp = Timestamp(102, 0);
    auto opTime2 = repl::OpTime(Timestamp(103, 0), 0);
    auto entry2 = repl::makeCommitTransactionOplogEntry(opTime2, osi, commitTimestamp, opTime1);

    insertOplogEntry(entry2);

    DBDirectClient client(opCtx());
    client.insert(NamespaceString::kSessionTransactionsTableNamespace, [&] {
        SessionTxnRecord sessionRecord;
        sessionRecord.setSessionId(childLsid);
        sessionRecord.setParentSessionId(parentLsid);
        sessionRecord.setTxnNum(childTxnNumber);
        sessionRecord.setLastWriteOpTime(entry2.getOpTime());
        sessionRecord.setLastWriteDate(entry2.getWallClockTime());
        sessionRecord.setState(DurableTxnStateEnum::kCommitted);
        return sessionRecord.toBSON();
    }());

    opCtx()->setTxnNumber(parentTxnNumber);
    opContextSession.emplace(opCtx());
    auto parentTxnParticipant = TransactionParticipant::get(opCtx());

    opContextSession.reset();
    opCtx()->setLogicalSessionId(childLsid);
    opCtx()->setTxnNumber(childTxnNumber);
    opCtx()->setInMultiDocumentTransaction();
    opContextSession.emplace(opCtx());
    auto childTxnParticipant = TransactionParticipant::get(opCtx());
    childTxnParticipant.refreshFromStorageIfNeeded(opCtx());

    // statement0 was executed in a transaction so the oplog entry should have a commit timestamp
    // whether or not the history check is performed in the session that ran the transaction.
    auto fetchedOplogEntry =
        childTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), stmtId0);
    ASSERT(fetchedOplogEntry);
    ASSERT_EQ(fetchedOplogEntry->getCommitTransactionTimestamp(), commitTimestamp);

    fetchedOplogEntry =
        parentTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), stmtId0);
    ASSERT(fetchedOplogEntry);
    ASSERT_EQ(fetchedOplogEntry->getCommitTransactionTimestamp(), commitTimestamp);
}

TEST_F(TransactionParticipantRetryableWritesTest,
       CheckStatementExecutedNotIncludeCommitTimestamp_RetryableWritesNotApplyOps) {
    const auto parentLsid = *opCtx()->getLogicalSessionId();
    const TxnNumber parentTxnNumber = 100;
    const auto childLsid = makeLogicalSessionIdWithTxnNumberAndUUID(parentLsid, parentTxnNumber);
    const TxnNumber childTxnNumber = 0;
    const auto uuid = UUID::gen();

    OperationSessionInfo osi;
    osi.setSessionId(childLsid);
    osi.setTxnNumber(childTxnNumber);

    auto op0 = repl::MutableOplogEntry::makeInsertOperation(
        kNss, uuid, BSON("_id" << 0 << "x" << 10), BSON("_id" << 0));
    auto stmtId0 = 0;
    op0.setStatementIds({stmtId0});
    auto opTime0 = repl::OpTime(Timestamp(100, 0), 0);
    auto entry0 = repl::makeApplyOpsOplogEntry(opTime0,
                                               {op0},
                                               osi,
                                               Date_t::now(),
                                               /*stmtIds=*/{},
                                               /*prevWriteOpTimeInTransaction=*/repl::OpTime());

    insertOplogEntry(entry0);

    DBDirectClient client(opCtx());
    client.insert(NamespaceString::kSessionTransactionsTableNamespace, [&] {
        SessionTxnRecord sessionRecord;
        sessionRecord.setSessionId(childLsid);
        sessionRecord.setParentSessionId(parentLsid);
        sessionRecord.setTxnNum(childTxnNumber);
        sessionRecord.setLastWriteOpTime(entry0.getOpTime());
        sessionRecord.setLastWriteDate(entry0.getWallClockTime());
        sessionRecord.setState(DurableTxnStateEnum::kCommitted);
        return sessionRecord.toBSON();
    }());

    auto parentTxnParticipant = TransactionParticipant::get(opCtx());
    parentTxnParticipant.refreshFromStorageIfNeeded(opCtx());

    auto stmtId1 = 1;
    opCtx()->setTxnNumber(parentTxnNumber);
    parentTxnParticipant.beginOrContinue(opCtx(),
                                         {parentTxnNumber},
                                         /*autocommit=*/boost::none,
                                         TransactionParticipant::TransactionActions::kNone);

    writeTxnRecord(parentTxnNumber, {stmtId1}, {}, boost::none);

    // statement1 was executed as a retryable write so the oplog entry should not have a commit
    // timestamp.
    auto fetchedOplogEntry =
        parentTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), stmtId1);
    ASSERT(fetchedOplogEntry);
    ASSERT(!fetchedOplogEntry->getCommitTransactionTimestamp());

    opContextSession.reset();
    opCtx()->setLogicalSessionId(childLsid);
    opCtx()->setTxnNumber(childTxnNumber);
    opCtx()->setInMultiDocumentTransaction();
    opContextSession.emplace(opCtx());
    auto childTxnParticipant = TransactionParticipant::get(opCtx());
    childTxnParticipant.refreshFromStorageIfNeeded(opCtx());

    // statement1 was executed as a retryable write so the oplog entry should not have a commit
    // timestamp, even when the history check was performed in a session that ran a transaction
    // (to execute statement0).
    fetchedOplogEntry =
        childTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), stmtId1);
    ASSERT(fetchedOplogEntry);
    ASSERT(!fetchedOplogEntry->getCommitTransactionTimestamp());
}

TEST_F(TransactionParticipantRetryableWritesTest,
       CheckStatementExecutedNotIncludeCommitTimestamp_RetryableWritesApplyOps) {
    const auto parentLsid = *opCtx()->getLogicalSessionId();
    const TxnNumber parentTxnNumber = 100;
    const auto childLsid = makeLogicalSessionIdWithTxnNumberAndUUID(parentLsid, parentTxnNumber);
    const TxnNumber childTxnNumber = 0;
    const auto uuid = UUID::gen();

    auto opTime0 = repl::OpTime(Timestamp(100, 0), 0);
    auto stmtId0 = 0;
    {
        OperationSessionInfo osi;
        osi.setSessionId(childLsid);
        osi.setTxnNumber(childTxnNumber);

        auto op0 = repl::MutableOplogEntry::makeInsertOperation(
            kNss, uuid, BSON("_id" << 0 << "x" << 10), BSON("_id" << 0));
        op0.setStatementIds({stmtId0});
        auto entry0 = repl::makeApplyOpsOplogEntry(opTime0,
                                                   {op0},
                                                   osi,
                                                   Date_t::now(),
                                                   /*stmtIds=*/{},
                                                   /*prevWriteOpTimeInTransaction=*/repl::OpTime());

        insertOplogEntry(entry0);

        DBDirectClient client(opCtx());
        client.insert(NamespaceString::kSessionTransactionsTableNamespace, [&] {
            SessionTxnRecord sessionRecord;
            sessionRecord.setSessionId(childLsid);
            sessionRecord.setParentSessionId(parentLsid);
            sessionRecord.setTxnNum(childTxnNumber);
            sessionRecord.setLastWriteOpTime(entry0.getOpTime());
            sessionRecord.setLastWriteDate(entry0.getWallClockTime());
            sessionRecord.setState(DurableTxnStateEnum::kCommitted);
            return sessionRecord.toBSON();
        }());
    }

    auto stmtId1 = 1;
    auto stmtId2 = 2;
    {
        OperationSessionInfo osi;
        osi.setSessionId(parentLsid);
        osi.setTxnNumber(parentTxnNumber);

        auto op1 = repl::MutableOplogEntry::makeInsertOperation(
            kNss, uuid, BSON("_id" << 0 << "x" << 10), BSON("_id" << 0));
        op1.setStatementIds({stmtId1});
        auto opTime1 = repl::OpTime(Timestamp(101, 0), 0);
        auto entry1 =
            repl::makeApplyOpsOplogEntry(opTime1,
                                         {op1},
                                         osi,
                                         Date_t::now(),
                                         /*stmtIds=*/{},
                                         /*prevWriteOpTimeInTransaction=*/repl::OpTime(),
                                         repl::MultiOplogEntryType::kApplyOpsAppliedSeparately);

        insertOplogEntry(entry1);

        auto op2 = repl::MutableOplogEntry::makeInsertOperation(
            kNss, uuid, BSON("_id" << 1 << "x" << 11), BSON("_id" << 1));
        op2.setStatementIds({stmtId2});
        auto opTime2 = repl::OpTime(Timestamp(102, 0), 0);
        auto entry2 =
            repl::makeApplyOpsOplogEntry(opTime2,
                                         {op2},
                                         osi,
                                         Date_t::now(),
                                         /*stmtIds=*/{},
                                         opTime1,
                                         repl::MultiOplogEntryType::kApplyOpsAppliedSeparately);

        insertOplogEntry(entry2);

        DBDirectClient client(opCtx());
        client.insert(NamespaceString::kSessionTransactionsTableNamespace, [&] {
            SessionTxnRecord sessionRecord;
            sessionRecord.setSessionId(parentLsid);
            sessionRecord.setTxnNum(parentTxnNumber);
            sessionRecord.setLastWriteOpTime(entry2.getOpTime());
            sessionRecord.setLastWriteDate(entry2.getWallClockTime());
            return sessionRecord.toBSON();
        }());
    }

    auto parentTxnParticipant = TransactionParticipant::get(opCtx());
    parentTxnParticipant.refreshFromStorageIfNeeded(opCtx());

    // statement1 and statement2 were executed as retryable writes so their oplog entries should not
    // have a commit timestamp.
    auto fetchedOplogEntry1 =
        parentTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), stmtId1);
    ASSERT(fetchedOplogEntry1);
    ASSERT(!fetchedOplogEntry1->getCommitTransactionTimestamp());

    auto fetchedOplogEntry2 =
        parentTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), stmtId2);
    ASSERT(fetchedOplogEntry2);
    ASSERT(!fetchedOplogEntry2->getCommitTransactionTimestamp());

    opContextSession.reset();
    opCtx()->setLogicalSessionId(childLsid);
    opCtx()->setTxnNumber(childTxnNumber);
    opCtx()->setInMultiDocumentTransaction();
    opContextSession.emplace(opCtx());
    auto childTxnParticipant = TransactionParticipant::get(opCtx());
    childTxnParticipant.refreshFromStorageIfNeeded(opCtx());

    // statement1 and statement2 were executed as retryable writes so their oplog entries should not
    // have a commit timestamp, even when the history check was performed in a session that ran a
    // transaction (to execute statement0).
    fetchedOplogEntry1 =
        childTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), stmtId1);
    ASSERT(fetchedOplogEntry1);
    ASSERT(!fetchedOplogEntry1->getCommitTransactionTimestamp());

    fetchedOplogEntry2 =
        childTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), stmtId2);
    ASSERT(fetchedOplogEntry2);
    ASSERT(!fetchedOplogEntry2->getCommitTransactionTimestamp());
}

using TransactionParticipantRetryableWritesTestDeathTest =
    TransactionParticipantRetryableWritesTest;
DEATH_TEST_REGEX_F(TransactionParticipantRetryableWritesTestDeathTest,
                   CheckStatementExecutedForInvalidatedSelfTransactionParticipantInvariants,
                   R"#(Invariant failure.*retryableWriteTxnParticipantCatalog.isValid)#") {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.invalidate(opCtx());
    txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 0);
}

using ShardTransactionParticipantRetryableWritesTestDeathTest =
    ShardTransactionParticipantRetryableWritesTest;
DEATH_TEST_REGEX_F(ShardTransactionParticipantRetryableWritesTestDeathTest,
                   CheckStatementExecutedForInvalidatedParentTransactionParticipantInvariants,
                   R"#(Invariant failure.*retryableWriteTxnParticipantCatalog.isValid)#") {
    const auto parentLsid = *opCtx()->getLogicalSessionId();
    const TxnNumber parentTxnNumber = 100;
    const auto childLsid = makeLogicalSessionIdWithTxnNumberAndUUID(parentLsid, parentTxnNumber);

    auto parentTxnParticipant = TransactionParticipant::get(opCtx());
    parentTxnParticipant.refreshFromStorageIfNeeded(opCtx());

    opContextSession.reset();
    opCtx()->setLogicalSessionId(childLsid);
    opContextSession.emplace(opCtx());

    auto childTxnParticipant = TransactionParticipant::get(opCtx());
    childTxnParticipant.refreshFromStorageIfNeeded(opCtx());
    opCtx()->setInMultiDocumentTransaction();
    opCtx()->setTxnNumber(0);
    childTxnParticipant.beginOrContinue(
        opCtx(), {0}, /*autocommit=*/false, TransactionParticipant::TransactionActions::kStart);

    parentTxnParticipant.invalidate(opCtx());
    childTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 0);
}

DEATH_TEST_REGEX_F(ShardTransactionParticipantRetryableWritesTestDeathTest,
                   CheckStatementExecutedForInvalidatedChildTransactionParticipantInvariants,
                   R"#(Invariant failure.*retryableWriteTxnParticipantCatalog.isValid)#") {
    const auto parentLsid = *opCtx()->getLogicalSessionId();
    const TxnNumber parentTxnNumber = 100;
    const auto childLsid = makeLogicalSessionIdWithTxnNumberAndUUID(parentLsid, parentTxnNumber);

    auto parentTxnParticipant = TransactionParticipant::get(opCtx());
    parentTxnParticipant.refreshFromStorageIfNeeded(opCtx());

    opContextSession.reset();
    opCtx()->setLogicalSessionId(childLsid);
    opContextSession.emplace(opCtx());

    auto childTxnParticipant = TransactionParticipant::get(opCtx());
    childTxnParticipant.refreshFromStorageIfNeeded(opCtx());
    opCtx()->setInMultiDocumentTransaction();
    opCtx()->setTxnNumber(0);
    childTxnParticipant.beginOrContinue(
        opCtx(), {0}, /*autocommit=*/false, TransactionParticipant::TransactionActions::kStart);

    childTxnParticipant.invalidate(opCtx());
    parentTxnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 0);
}

DEATH_TEST_REGEX_F(
    TransactionParticipantRetryableWritesTestDeathTest,
    WriteOpCompletedOnPrimaryForOldTransactionInvariants,
    R"#(Invariant failure.*sessionTxnRecord.getTxnNum\(\) == o\(\).activeTxnNumber)#") {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());

    const auto& sessionId = *opCtx()->getLogicalSessionId();
    const TxnNumber txnNum = 100;
    opCtx()->setTxnNumber(txnNum);
    txnParticipant.beginOrContinue(opCtx(),
                                   {txnNum},
                                   /*autocommit=*/boost::none,
                                   TransactionParticipant::TransactionActions::kNone);

    const auto uuid = UUID::gen();

    {
        AutoGetCollection autoColl(opCtx(), kNss, MODE_IX);
        WriteUnitOfWork wuow(opCtx());
        const auto opTime = logNoopOplogEntry(opCtx(), kNss, uuid, sessionId, txnNum, {0});

        SessionTxnRecord sessionTxnRecord;
        sessionTxnRecord.setSessionId(sessionId);
        sessionTxnRecord.setTxnNum(txnNum);
        sessionTxnRecord.setLastWriteOpTime(opTime);
        sessionTxnRecord.setLastWriteDate(Date_t::now());
        txnParticipant.onWriteOpCompletedOnPrimary(opCtx(), {0}, sessionTxnRecord);
        wuow.commit();
    }

    {
        AutoGetCollection autoColl(opCtx(), kNss, MODE_IX);
        WriteUnitOfWork wuow(opCtx());
        const auto opTime = logNoopOplogEntry(opCtx(), kNss, uuid, sessionId, txnNum - 1, {0});

        SessionTxnRecord sessionTxnRecord;
        sessionTxnRecord.setSessionId(sessionId);
        sessionTxnRecord.setTxnNum(txnNum - 1);
        sessionTxnRecord.setLastWriteOpTime(opTime);
        sessionTxnRecord.setLastWriteDate(Date_t::now());
        txnParticipant.onWriteOpCompletedOnPrimary(opCtx(), {0}, sessionTxnRecord);
    }
}

DEATH_TEST_REGEX_F(
    TransactionParticipantRetryableWritesTestDeathTest,
    WriteOpCompletedOnPrimaryForOldTransactionInvariantsMultiStmtIds,
    R"#(Invariant failure.*sessionTxnRecord.getTxnNum\(\) == o\(\).activeTxnNumber)#") {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());

    const auto& sessionId = *opCtx()->getLogicalSessionId();
    const TxnNumber txnNum = 100;
    opCtx()->setTxnNumber(txnNum);
    txnParticipant.beginOrContinue(opCtx(),
                                   {txnNum},
                                   /*autocommit=*/boost::none,
                                   TransactionParticipant::TransactionActions::kNone);

    const auto uuid = UUID::gen();

    {
        AutoGetCollection autoColl(opCtx(), kNss, MODE_IX);
        WriteUnitOfWork wuow(opCtx());
        const auto opTime = logNoopOplogEntry(opCtx(), kNss, uuid, sessionId, txnNum, {0, 1});

        SessionTxnRecord sessionTxnRecord;
        sessionTxnRecord.setSessionId(sessionId);
        sessionTxnRecord.setTxnNum(txnNum);
        sessionTxnRecord.setLastWriteOpTime(opTime);
        sessionTxnRecord.setLastWriteDate(Date_t::now());
        txnParticipant.onWriteOpCompletedOnPrimary(opCtx(), {0, 1}, sessionTxnRecord);
        wuow.commit();
    }

    {
        AutoGetCollection autoColl(opCtx(), kNss, MODE_IX);
        WriteUnitOfWork wuow(opCtx());
        const auto opTime = logNoopOplogEntry(opCtx(), kNss, uuid, sessionId, txnNum - 1, {0, 1});

        SessionTxnRecord sessionTxnRecord;
        sessionTxnRecord.setSessionId(sessionId);
        sessionTxnRecord.setTxnNum(txnNum - 1);
        sessionTxnRecord.setLastWriteOpTime(opTime);
        sessionTxnRecord.setLastWriteDate(Date_t::now());
        txnParticipant.onWriteOpCompletedOnPrimary(opCtx(), {0, 1}, sessionTxnRecord);
    }
}

DEATH_TEST_REGEX_F(
    TransactionParticipantRetryableWritesTestDeathTest,
    WriteOpCompletedOnPrimaryForInvalidatedTransactionInvariants,
    R"#(Invariant failure.*sessionTxnRecord.getTxnNum\(\) == o\(\).activeTxnNumber)#") {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());

    const TxnNumber txnNum = 100;
    opCtx()->setTxnNumber(txnNum);
    txnParticipant.beginOrContinue(opCtx(),
                                   {txnNum},
                                   /*autocommit=*/boost::none,
                                   TransactionParticipant::TransactionActions::kNone);

    AutoGetCollection autoColl(opCtx(), kNss, MODE_IX);
    WriteUnitOfWork wuow(opCtx());
    const auto uuid = UUID::gen();
    const auto opTime =
        logNoopOplogEntry(opCtx(), kNss, uuid, *opCtx()->getLogicalSessionId(), txnNum, {0});

    txnParticipant.invalidate(opCtx());

    SessionTxnRecord sessionTxnRecord;
    sessionTxnRecord.setSessionId(*opCtx()->getLogicalSessionId());
    sessionTxnRecord.setTxnNum(txnNum);
    sessionTxnRecord.setLastWriteOpTime(opTime);
    sessionTxnRecord.setLastWriteDate(Date_t::now());
    txnParticipant.onWriteOpCompletedOnPrimary(opCtx(), {0}, sessionTxnRecord);
}

TEST_F(TransactionParticipantRetryableWritesTest, IncompleteHistoryDueToOpLogTruncation) {
    const auto sessionId = *opCtx()->getLogicalSessionId();
    const TxnNumber txnNum = 2;

    {
        OperationSessionInfo osi;
        osi.setSessionId(sessionId);
        osi.setTxnNumber(txnNum);

        auto entry0 =
            makeOplogEntry(repl::OpTime(Timestamp(100, 0), 0),  // optime
                           repl::OpTypeEnum::kInsert,           // op type
                           BSON("x" << 0),                      // o
                           osi,                                 // session info
                           Date_t::now(),                       // wall clock time
                           {0},                                 // statement ids
                           boost::none);  // optime of previous write within same transaction

        // Intentionally skip writing the oplog entry for statement 0, so that it appears as if the
        // chain of log entries is broken because of oplog truncation

        auto entry1 =
            makeOplogEntry(repl::OpTime(Timestamp(100, 1), 0),  // optime
                           repl::OpTypeEnum::kInsert,           // op type
                           BSON("x" << 1),                      // o
                           osi,                                 // session info
                           Date_t::now(),                       // wall clock time
                           {1},                                 // statement ids
                           entry0.getOpTime());  // optime of previous write within same transaction
        insertOplogEntry(entry1);

        auto entry2 =
            makeOplogEntry(repl::OpTime(Timestamp(100, 2), 0),  // optime
                           repl::OpTypeEnum::kInsert,           // op type
                           BSON("x" << 2),                      // o
                           osi,                                 // session info
                           Date_t::now(),                       // wall clock time
                           {2},                                 // statement ids
                           entry1.getOpTime());  // optime of previous write within same transaction
        insertOplogEntry(entry2);

        DBDirectClient client(opCtx());
        client.insert(NamespaceString::kSessionTransactionsTableNamespace, [&] {
            SessionTxnRecord sessionRecord;
            sessionRecord.setSessionId(sessionId);
            sessionRecord.setTxnNum(txnNum);
            sessionRecord.setLastWriteOpTime(entry2.getOpTime());
            sessionRecord.setLastWriteDate(entry2.getWallClockTime());
            return sessionRecord.toBSON();
        }());
    }

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());

    ASSERT_THROWS_CODE(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 0),
                       AssertionException,
                       ErrorCodes::IncompleteTransactionHistory);
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 1));
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 2));

    ASSERT_THROWS_CODE(txnParticipant.checkStatementExecuted(opCtx(), 0),
                       AssertionException,
                       ErrorCodes::IncompleteTransactionHistory);
    ASSERT(txnParticipant.checkStatementExecuted(opCtx(), 1));
    ASSERT(txnParticipant.checkStatementExecuted(opCtx(), 2));
}

TEST_F(TransactionParticipantRetryableWritesTest,
       IncompleteHistoryDueToOpLogTruncationMultiStmtIds) {
    const auto sessionId = *opCtx()->getLogicalSessionId();
    const TxnNumber txnNum = 2;

    {
        OperationSessionInfo osi;
        osi.setSessionId(sessionId);
        osi.setTxnNumber(txnNum);

        auto entry0 =
            makeOplogEntry(repl::OpTime(Timestamp(100, 0), 0),  // optime
                           repl::OpTypeEnum::kInsert,           // op type
                           BSON("x" << 0),                      // o
                           osi,                                 // session info
                           Date_t::now(),                       // wall clock time
                           {0, 1},                              // statement ids
                           boost::none);  // optime of previous write within same transaction

        // Intentionally skip writing the oplog entry for statement 0, so that it appears as if the
        // chain of log entries is broken because of oplog truncation

        auto entry1 =
            makeOplogEntry(repl::OpTime(Timestamp(100, 1), 0),  // optime
                           repl::OpTypeEnum::kInsert,           // op type
                           BSON("x" << 1),                      // o
                           osi,                                 // session info
                           Date_t::now(),                       // wall clock time
                           {2, 3},                              // statement ids
                           entry0.getOpTime());  // optime of previous write within same transaction
        insertOplogEntry(entry1);

        auto entry2 =
            makeOplogEntry(repl::OpTime(Timestamp(100, 2), 0),  // optime
                           repl::OpTypeEnum::kInsert,           // op type
                           BSON("x" << 2),                      // o
                           osi,                                 // session info
                           Date_t::now(),                       // wall clock time
                           {4, 5},                              // statement ids
                           entry1.getOpTime());  // optime of previous write within same transaction
        insertOplogEntry(entry2);

        DBDirectClient client(opCtx());
        client.insert(NamespaceString::kSessionTransactionsTableNamespace, [&] {
            SessionTxnRecord sessionRecord;
            sessionRecord.setSessionId(sessionId);
            sessionRecord.setTxnNum(txnNum);
            sessionRecord.setLastWriteOpTime(entry2.getOpTime());
            sessionRecord.setLastWriteDate(entry2.getWallClockTime());
            return sessionRecord.toBSON();
        }());
    }

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());

    ASSERT_THROWS_CODE(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 0),
                       AssertionException,
                       ErrorCodes::IncompleteTransactionHistory);
    ASSERT_THROWS_CODE(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 1),
                       AssertionException,
                       ErrorCodes::IncompleteTransactionHistory);
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 2));
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 3));
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 4));
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 5));

    ASSERT_THROWS_CODE(txnParticipant.checkStatementExecuted(opCtx(), 0),
                       AssertionException,
                       ErrorCodes::IncompleteTransactionHistory);
    ASSERT_THROWS_CODE(txnParticipant.checkStatementExecuted(opCtx(), 1),
                       AssertionException,
                       ErrorCodes::IncompleteTransactionHistory);
    ASSERT(txnParticipant.checkStatementExecuted(opCtx(), 2));
    ASSERT(txnParticipant.checkStatementExecuted(opCtx(), 3));
    ASSERT(txnParticipant.checkStatementExecuted(opCtx(), 4));
    ASSERT(txnParticipant.checkStatementExecuted(opCtx(), 5));
}

TEST_F(TransactionParticipantRetryableWritesTest, ErrorOnlyWhenStmtIdBeingCheckedIsNotInCache) {
    const auto uuid = UUID::gen();
    const auto sessionId = *opCtx()->getLogicalSessionId();
    const TxnNumber txnNum = 2;

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());
    opCtx()->setTxnNumber(txnNum);
    txnParticipant.beginOrContinue(opCtx(),
                                   {txnNum},
                                   /*autocommit=*/boost::none,
                                   TransactionParticipant::TransactionActions::kNone);

    repl::MutableOplogEntry oplogEntry;
    oplogEntry.setSessionId(sessionId);
    oplogEntry.setTxnNumber(txnNum);
    oplogEntry.setNss(kNss);
    oplogEntry.setUuid(uuid);

    auto firstOpTime = ([&]() {
        oplogEntry.setOpType(repl::OpTypeEnum::kInsert);
        oplogEntry.setObject(BSON("x" << 1));
        oplogEntry.setObject2(TransactionParticipant::kDeadEndSentinel);
        oplogEntry.setPrevWriteOpTimeInTransaction(repl::OpTime());
        oplogEntry.setStatementIds({1});

        AutoGetCollection autoColl(opCtx(), kNss, MODE_IX);
        WriteUnitOfWork wuow(opCtx());

        const auto wallClockTime = Date_t::now();
        oplogEntry.setWallClockTime(wallClockTime);

        auto opTime = repl::logOp(opCtx(), &oplogEntry);

        SessionTxnRecord sessionTxnRecord;
        sessionTxnRecord.setSessionId(sessionId);
        sessionTxnRecord.setTxnNum(txnNum);
        sessionTxnRecord.setLastWriteOpTime(opTime);
        sessionTxnRecord.setLastWriteDate(wallClockTime);
        txnParticipant.onWriteOpCompletedOnPrimary(opCtx(), {1}, sessionTxnRecord);
        wuow.commit();

        return opTime;
    })();

    {
        oplogEntry.setOpType(repl::OpTypeEnum::kNoop);
        oplogEntry.setObject({});
        oplogEntry.setObject2(TransactionParticipant::kDeadEndSentinel);
        oplogEntry.setPrevWriteOpTimeInTransaction(firstOpTime);
        oplogEntry.setStatementIds({kIncompleteHistoryStmtId});

        AutoGetCollection autoColl(opCtx(), kNss, MODE_IX);
        WriteUnitOfWork wuow(opCtx());

        const auto wallClockTime = Date_t::now();
        oplogEntry.setWallClockTime(wallClockTime);

        auto opTime = repl::logOp(opCtx(), &oplogEntry);

        SessionTxnRecord sessionTxnRecord;
        sessionTxnRecord.setSessionId(sessionId);
        sessionTxnRecord.setTxnNum(txnNum);
        sessionTxnRecord.setLastWriteOpTime(opTime);
        sessionTxnRecord.setLastWriteDate(Date_t::now());
        txnParticipant.onWriteOpCompletedOnPrimary(
            opCtx(), {kIncompleteHistoryStmtId}, sessionTxnRecord);
        wuow.commit();
    }

    {
        auto oplog = txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 1);
        ASSERT_TRUE(oplog);
        ASSERT_EQ(firstOpTime, oplog->getOpTime());
    }

    ASSERT_THROWS(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 2),
                  AssertionException);

    // Should have the same behavior after loading state from storage.
    txnParticipant.invalidate(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());

    {
        auto oplog = txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 1);
        ASSERT_TRUE(oplog);
        ASSERT_EQ(firstOpTime, oplog->getOpTime());
    }

    ASSERT_THROWS(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 2),
                  AssertionException);
}

// Runs the applyOps history-reconstruction tests for both retryable multiOpType tags.
class TransactionParticipantRetryableWritesApplyOpsTest
    : public TransactionParticipantRetryableWritesTest,
      public testing::WithParamInterface<repl::MultiOplogEntryType> {};

TEST_P(TransactionParticipantRetryableWritesApplyOpsTest, SingleRetryableApplyOps) {
    const auto sessionId = *opCtx()->getLogicalSessionId();
    const TxnNumber txnNum = 2;

    {
        OperationSessionInfo osi;
        osi.setSessionId(sessionId);
        osi.setTxnNumber(txnNum);
        UUID collUUID = UUID::gen();

        auto insert0 = repl::MutableOplogEntry::makeInsertOperation(
            kNss, collUUID, BSON("_id" << 0 << "x" << 10), BSON("_id" << 0));
        auto insert1 = repl::MutableOplogEntry::makeInsertOperation(
            kNss, collUUID, BSON("_id" << 1 << "x" << 11), BSON("_id" << 1));
        auto insert2 = repl::MutableOplogEntry::makeInsertOperation(
            kNss, collUUID, BSON("_id" << 2 << "x" << 12), BSON("_id" << 2));
        insert0.setStatementIds({0});
        insert1.setStatementIds({1});
        insert2.setStatementIds({2});
        auto entry0 = repl::makeApplyOpsOplogEntry(
            repl::OpTime(Timestamp(100, 0), 0),  // optime
            {insert0, insert1, insert2},         // operations
            osi,                                 // session info
            Date_t::now(),                       // wall clock time
            {},                                  // statement ids (at top level, should be empty)
            repl::OpTime(),  // optime of previous write within same retryable write
            GetParam());

        insertOplogEntry(entry0);

        DBDirectClient client(opCtx());
        client.insert(NamespaceString::kSessionTransactionsTableNamespace, [&] {
            SessionTxnRecord sessionRecord;
            sessionRecord.setSessionId(sessionId);
            sessionRecord.setTxnNum(txnNum);
            sessionRecord.setLastWriteOpTime(entry0.getOpTime());
            sessionRecord.setLastWriteDate(entry0.getWallClockTime());
            return sessionRecord.toBSON();
        }());
    }

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.invalidate(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 0));
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 1));
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 2));
    ASSERT_FALSE(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 3));
}

TEST_P(TransactionParticipantRetryableWritesApplyOpsTest, MultipleRetryableApplyOps) {
    const auto sessionId = *opCtx()->getLogicalSessionId();
    const TxnNumber txnNum = 2;

    {
        OperationSessionInfo osi;
        osi.setSessionId(sessionId);
        osi.setTxnNumber(txnNum);
        UUID collUUID = UUID::gen();

        auto insert0 = repl::MutableOplogEntry::makeInsertOperation(
            kNss, collUUID, BSON("_id" << 0 << "x" << 10), BSON("_id" << 0));
        auto insert1 = repl::MutableOplogEntry::makeInsertOperation(
            kNss, collUUID, BSON("_id" << 1 << "x" << 11), BSON("_id" << 1));
        auto insert2 = repl::MutableOplogEntry::makeInsertOperation(
            kNss, collUUID, BSON("_id" << 2 << "x" << 12), BSON("_id" << 2));
        auto insert3 = repl::MutableOplogEntry::makeInsertOperation(
            kNss, collUUID, BSON("_id" << 3 << "x" << 13), BSON("_id" << 3));
        auto insert4 = repl::MutableOplogEntry::makeInsertOperation(
            kNss, collUUID, BSON("_id" << 4 << "x" << 14), BSON("_id" << 4));
        auto insert5 = repl::MutableOplogEntry::makeInsertOperation(
            kNss, collUUID, BSON("_id" << 5 << "x" << 15), BSON("_id" << 5));
        insert0.setStatementIds({0});
        insert1.setStatementIds({1});
        insert2.setStatementIds({2});
        insert3.setStatementIds({4});
        insert4.setStatementIds({5});
        insert5.setStatementIds({6});
        const repl::OpTime firstOpTime(Timestamp(100, 1), 1);
        const repl::OpTime lastOpTime(Timestamp(100, 2), 1);
        auto entry0 = repl::makeApplyOpsOplogEntry(
            firstOpTime,                  // optime
            {insert0, insert1, insert2},  // operations
            osi,                          // session info
            Date_t::now(),                // wall clock time
            {},                           // statement ids (at top level, should be empty)
            repl::OpTime(),               // optime of previous write within same retryable write
            GetParam());

        auto entry1 = repl::makeApplyOpsOplogEntry(
            lastOpTime,                   // optime
            {insert3, insert4, insert5},  // operations
            osi,                          // session info
            Date_t::now(),                // wall clock time
            {},                           // statement ids (at top level, should be empty)
            firstOpTime,                  // optime of previous write within same retryable write
            GetParam());

        insertOplogEntry(entry0);
        insertOplogEntry(entry1);

        DBDirectClient client(opCtx());
        client.insert(NamespaceString::kSessionTransactionsTableNamespace, [&] {
            SessionTxnRecord sessionRecord;
            sessionRecord.setSessionId(sessionId);
            sessionRecord.setTxnNum(txnNum);
            sessionRecord.setLastWriteOpTime(entry1.getOpTime());
            sessionRecord.setLastWriteDate(entry1.getWallClockTime());
            return sessionRecord.toBSON();
        }());
    }

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.invalidate(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 0));
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 1));
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 2));
    // We skipped 3 above.
    ASSERT_FALSE(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 3));
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 4));
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 5));
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 6));
    ASSERT_FALSE(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 7));
}

INSTANTIATE_TEST_SUITE_P(RetryableApplyOpsMultiOpType,
                         TransactionParticipantRetryableWritesApplyOpsTest,
                         testing::Values(repl::MultiOplogEntryType::kApplyOpsAppliedSeparately,
                                         repl::MultiOplogEntryType::kApplyOpsAppliedAtomically));

TEST_F(TransactionParticipantRetryableWritesTest, MixedInsertAndApplyOps) {
    const auto sessionId = *opCtx()->getLogicalSessionId();
    const TxnNumber txnNum = 2;

    {
        OperationSessionInfo osi;
        osi.setSessionId(sessionId);
        osi.setTxnNumber(txnNum);
        UUID collUUID = UUID::gen();

        auto insert0 = repl::MutableOplogEntry::makeInsertOperation(
            kNss, collUUID, BSON("_id" << 0 << "x" << 10), BSON("_id" << 0));
        auto insert1 = repl::MutableOplogEntry::makeInsertOperation(
            kNss, collUUID, BSON("_id" << 1 << "x" << 11), BSON("_id" << 1));
        auto insert2 = repl::MutableOplogEntry::makeInsertOperation(
            kNss, collUUID, BSON("_id" << 2 << "x" << 12), BSON("_id" << 2));
        auto insert3 = repl::MutableOplogEntry::makeInsertOperation(
            kNss, collUUID, BSON("_id" << 3 << "x" << 13), BSON("_id" << 3));
        auto insert4 = repl::MutableOplogEntry::makeInsertOperation(
            kNss, collUUID, BSON("_id" << 4 << "x" << 14), BSON("_id" << 4));
        auto insert5 = repl::MutableOplogEntry::makeInsertOperation(
            kNss, collUUID, BSON("_id" << 5 << "x" << 15), BSON("_id" << 5));
        insert0.setStatementIds({0});
        insert1.setStatementIds({1});
        insert2.setStatementIds({2});
        insert3.setStatementIds({4});
        insert4.setStatementIds({5});
        insert5.setStatementIds({6});
        const repl::OpTime firstOpTime(Timestamp(100, 1), 1);
        const repl::OpTime secondOpTime(Timestamp(100, 2), 1);
        const repl::OpTime lastOpTime(Timestamp(100, 3), 1);
        auto entry0 = repl::makeApplyOpsOplogEntry(
            firstOpTime,                  // optime
            {insert0, insert1, insert2},  // operations
            osi,                          // session info
            Date_t::now(),                // wall clock time
            {},                           // statement ids (at top level, should be empty)
            repl::OpTime(),               // optime of previous write within same retryable write
            repl::MultiOplogEntryType::kApplyOpsAppliedSeparately);

        auto entry1 = repl::makeApplyOpsOplogEntry(
            secondOpTime,                 // optime
            {insert3, insert4, insert5},  // operations
            osi,                          // session info
            Date_t::now(),                // wall clock time
            {},                           // statement ids (at top level, should be empty)
            firstOpTime,                  // optime of previous write within same retryable write
            repl::MultiOplogEntryType::kApplyOpsAppliedSeparately);

        auto entry2 =
            makeOplogEntry(lastOpTime,                     // optime
                           repl::OpTypeEnum::kInsert,      // op type
                           BSON("_id" << 6 << "x" << 16),  // o
                           osi,                            // session info
                           Date_t::now(),                  // wall clock time
                           {7},                            // statement ids
                           secondOpTime);  // optime of previous write within same retryable write
        insertOplogEntry(entry0);
        insertOplogEntry(entry1);
        insertOplogEntry(entry2);

        DBDirectClient client(opCtx());
        client.insert(NamespaceString::kSessionTransactionsTableNamespace, [&] {
            SessionTxnRecord sessionRecord;
            sessionRecord.setSessionId(sessionId);
            sessionRecord.setTxnNum(txnNum);
            sessionRecord.setLastWriteOpTime(entry2.getOpTime());
            sessionRecord.setLastWriteDate(entry2.getWallClockTime());
            return sessionRecord.toBSON();
        }());
    }

    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.invalidate(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 0));
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 1));
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 2));
    // We skipped 3 above.
    ASSERT_FALSE(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 3));
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 4));
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 5));
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 6));
    ASSERT(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 7));
    ASSERT_FALSE(txnParticipant.checkStatementExecutedAndFetchOplogEntry(opCtx(), 8));
}

TEST_F(TransactionParticipantRetryableWritesTest, RefreshFromStorageAsSecondary) {
    ASSERT_OK(repl::ReplicationCoordinator::get(getServiceContext())
                  ->setFollowerMode(repl::MemberState::RS_SECONDARY));
    TransactionParticipant::get(opCtx()).refreshFromStorageIfNeeded(opCtx());
}

/**
 * Test fixture for a transaction participant running on a shard server.
 */
class ShardTxnParticipantRetryableWritesTest : public TransactionParticipantRetryableWritesTest {
protected:
    void setUp() final {
        TransactionParticipantRetryableWritesTest::setUp();
        serverGlobalParams.clusterRole = ClusterRole::ShardServer;
    }

    void tearDown() final {
        serverGlobalParams.clusterRole = ClusterRole::None;
        TransactionParticipantRetryableWritesTest::tearDown();
    }
};

TEST_F(ShardTxnParticipantRetryableWritesTest,
       RestartingTxnWithExecutedRetryableWriteShouldAssert) {
    auto txnParticipant = TransactionParticipant::get(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());

    const auto& sessionId = *opCtx()->getLogicalSessionId();
    const TxnNumber txnNum = 20;
    opCtx()->setTxnNumber(txnNum);
    const auto uuid = UUID::gen();

    txnParticipant.beginOrContinue(opCtx(),
                                   {txnNum},
                                   /*autocommit=*/boost::none,
                                   TransactionParticipant::TransactionActions::kNone);

    {
        AutoGetCollection autoColl(opCtx(), kNss, MODE_IX);
        WriteUnitOfWork wuow(opCtx());
        const auto opTime = logNoopOplogEntry(opCtx(), kNss, uuid, sessionId, txnNum, {0});

        SessionTxnRecord sessionTxnRecord;
        sessionTxnRecord.setSessionId(sessionId);
        sessionTxnRecord.setTxnNum(txnNum);
        sessionTxnRecord.setLastWriteOpTime(opTime);
        sessionTxnRecord.setLastWriteDate(Date_t::now());
        txnParticipant.onWriteOpCompletedOnPrimary(opCtx(), {0}, sessionTxnRecord);
        wuow.commit();
    }

    auto autocommit = false;
    auto startTransaction = TransactionParticipant::TransactionActions::kStart;
    opCtx()->setInMultiDocumentTransaction();

    ASSERT_THROWS_CODE(
        txnParticipant.beginOrContinue(opCtx(), {txnNum}, autocommit, startTransaction),
        AssertionException,
        50911);

    // Should have the same behavior after loading state from storage.
    txnParticipant.invalidate(opCtx());
    txnParticipant.refreshFromStorageIfNeeded(opCtx());

    ASSERT_THROWS_CODE(
        txnParticipant.beginOrContinue(opCtx(), {txnNum}, autocommit, startTransaction),
        AssertionException,
        50911);
}

class SessionTablePublishTest : public TransactionParticipantRetryableWritesTest {
protected:
    void setUp() override {
        TransactionParticipantRetryableWritesTest::setUp();
        auto txnParticipant = TransactionParticipant::get(opCtx());
        txnParticipant.refreshFromStorageIfNeeded(opCtx());
        opCtx()->setTxnNumber(kTxnNum);
        txnParticipant.beginOrContinue(opCtx(),
                                       {kTxnNum},
                                       /*autocommit=*/boost::none,
                                       TransactionParticipant::TransactionActions::kNone);
    }

    const LogicalSessionId& lsid() {
        return *opCtx()->getLogicalSessionId();
    }

    SessionTable::Record getEntry() {
        return SessionTableManager::get(getServiceContext())->getRecord(lsid());
    }

    // Logs a no-op for 'stmtIds' and reports it to the participant, inside the caller's unit of
    // work. Returns the record it reported.
    SessionTxnRecord recordWrite(const std::vector<StmtId>& stmtIds) {
        const auto opTime = logNoopOplogEntry(opCtx(), kNss, UUID::gen(), lsid(), kTxnNum, stmtIds);
        SessionTxnRecord sessionTxnRecord;
        sessionTxnRecord.setSessionId(lsid());
        sessionTxnRecord.setTxnNum(kTxnNum);
        sessionTxnRecord.setLastWriteOpTime(opTime);
        sessionTxnRecord.setLastWriteDate(Date_t::now());
        auto txnParticipant = TransactionParticipant::get(opCtx());
        txnParticipant.onWriteOpCompletedOnPrimary(opCtx(), stmtIds, sessionTxnRecord);
        return sessionTxnRecord;
    }

    void assertEntryAndCacheMatch(const SessionTxnRecord& expected) {
        const auto entry = getEntry();
        ASSERT(entry);
        ASSERT_BSONOBJ_EQ(expected.toBSON(), entry->toBSON());
        auto txnParticipant = TransactionParticipant::get(opCtx());
        ASSERT_EQ(txnParticipant.getLastWriteOpTime(), entry->getLastWriteOpTime());
    }

    static constexpr TxnNumber kTxnNum = 20;
    unittest::ServerParameterGuard _featureFlag{"featureFlagAsyncSessionTablePersistence", true};
};

TEST_F(SessionTablePublishTest, RetryableWritePublishesOnCommit) {
    AutoGetCollection autoColl(opCtx(), kNss, MODE_IX);
    WriteUnitOfWork wuow(opCtx());
    const auto record = recordWrite({0});
    ASSERT(!getEntry());
    wuow.commit();
    assertEntryAndCacheMatch(record);
}

TEST_F(SessionTablePublishTest, LaterWriteReplacesEntry) {
    AutoGetCollection autoColl(opCtx(), kNss, MODE_IX);
    {
        WriteUnitOfWork wuow(opCtx());
        recordWrite({0});
        wuow.commit();
    }
    WriteUnitOfWork wuow(opCtx());
    const auto second = recordWrite({1});
    wuow.commit();

    assertEntryAndCacheMatch(second);
}

TEST_F(SessionTablePublishTest, BatchedWritePublishesOneEntry) {
    AutoGetCollection autoColl(opCtx(), kNss, MODE_IX);
    WriteUnitOfWork wuow(opCtx());
    const auto record = recordWrite({0, 1, 2});
    wuow.commit();

    assertEntryAndCacheMatch(record);
    auto txnParticipant = TransactionParticipant::get(opCtx());
    for (StmtId stmtId : {0, 1, 2}) {
        ASSERT(txnParticipant.checkStatementExecuted(opCtx(), stmtId));
    }
}

TEST_F(SessionTablePublishTest, AbortedUnitOfWorkPublishesNothing) {
    AutoGetCollection autoColl(opCtx(), kNss, MODE_IX);
    {
        WriteUnitOfWork wuow(opCtx());
        recordWrite({0});
        // Destructing wuow without calling commit() aborts it.
    }

    ASSERT(!getEntry());
    ASSERT(TransactionParticipant::get(opCtx()).getLastWriteOpTime().isNull());
}

TEST_F(SessionTablePublishTest, StepDownBeforeCommitStillPublishesCommittedWrite) {
    AutoGetCollection autoColl(opCtx(), kNss, MODE_IX);
    WriteUnitOfWork wuow(opCtx());
    const auto record = recordWrite({0});
    ASSERT_OK(repl::ReplicationCoordinator::get(opCtx())->setFollowerMode(
        repl::MemberState::RS_SECONDARY));
    wuow.commit();

    assertEntryAndCacheMatch(record);
}

TEST_F(SessionTablePublishTest, StepDownInterruptingWriteDoesNotPublish) {
    AutoGetCollection autoColl(opCtx(), kNss, MODE_IX);
    ASSERT_THROWS_CODE(
        [&] {
            WriteUnitOfWork wuow(opCtx());
            recordWrite({0});
            ASSERT_OK(repl::ReplicationCoordinator::get(opCtx())->setFollowerMode(
                repl::MemberState::RS_SECONDARY));
            // Stepdown kills user operations; the write sees the kill before it commits.
            opCtx()->markKilled(ErrorCodes::InterruptedDueToReplStateChange);
            opCtx()->checkForInterrupt();
            wuow.commit();
        }(),
        DBException,
        ErrorCodes::InterruptedDueToReplStateChange);

    ASSERT(!getEntry());
    ASSERT(TransactionParticipant::get(opCtx()).getLastWriteOpTime().isNull());
}

TEST_F(SessionTablePublishTest, FeatureFlagDisabledDoesNotPublish) {
    unittest::ServerParameterGuard featureFlag("featureFlagAsyncSessionTablePersistence", false);
    AutoGetCollection autoColl(opCtx(), kNss, MODE_IX);
    WriteUnitOfWork wuow(opCtx());
    recordWrite({0});
    wuow.commit();

    ASSERT(!getEntry());
}

using SessionTablePublishTestDeathTest = SessionTablePublishTest;
DEATH_TEST_REGEX_F(SessionTablePublishTestDeathTest,
                   StaleCommittedWriteIsFatal,
                   "Fatal assertion.*13991000") {
    // Seed the table with a record later than any write this test can make.
    auto newer = std::make_shared<SessionTxnRecord>();
    newer->setSessionId(lsid());
    newer->setTxnNum(kTxnNum);
    newer->setLastWriteOpTime(
        repl::OpTime(Timestamp::max(), std::numeric_limits<long long>::max()));
    newer->setLastWriteDate(Date_t::now());
    ASSERT_EQ(SessionTableManager::get(getServiceContext())->upsert(newer), boost::none);

    AutoGetCollection autoColl(opCtx(), kNss, MODE_IX);
    WriteUnitOfWork wuow(opCtx());
    recordWrite({0});
    wuow.commit();
}

}  // namespace
}  // namespace mongo
