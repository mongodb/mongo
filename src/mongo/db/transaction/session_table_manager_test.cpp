// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/transaction/session_table_manager.h"

#include "mongo/bson/timestamp.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/service_context_d_test_fixture.h"
#include "mongo/db/session/logical_session_id_helpers.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/storage/control/storage_control.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/storage/storage_engine_init.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/time_support.h"

#include <memory>

namespace mongo {
namespace {

repl::OpTime opTime(unsigned inc) {
    return repl::OpTime(Timestamp(1, inc), 1);
}

SessionTable::Record makeRecord(const LogicalSessionId& lsid,
                                TxnNumber txnNum,
                                const repl::OpTime& lastWriteOpTime,
                                Date_t lastWriteDate = Date_t::now()) {
    return std::make_shared<const SessionTxnRecord>(lsid, txnNum, lastWriteOpTime, lastWriteDate);
}

class SessionTableManagerTest : public ServiceContextMongoDTest {
protected:
    SessionTableManager* manager() {
        return SessionTableManager::get(getServiceContext());
    }
};

TEST_F(SessionTableManagerTest, HooksAreHarmlessWhenCalledTwiceOrOutOfOrder) {
    auto opCtx = makeOperationContext();
    auto lsid = makeLogicalSessionIdForTest();
    manager()->upsert(makeRecord(lsid, TxnNumber(1), opTime(1)));

    manager()->onShutdown();
    manager()->onStepUpComplete(opCtx.get(), 1);
    manager()->onRollbackBegin();
    manager()->onStartup(opCtx.get());
    manager()->onStepDown();
    manager()->onBecomeArbiter();
    manager()->onConsistentDataAvailable(opCtx.get(), true, false);
    manager()->onStepUpBegin(opCtx.get(), 1);
    manager()->onSetCurrentConfig(opCtx.get());
    manager()->onStepDown();
    manager()->onStartup(opCtx.get());
    manager()->onRollbackBegin();
    manager()->onConsistentDataAvailable(opCtx.get(), true, false);
    manager()->onShutdown();
    manager()->onStepUpBegin(opCtx.get(), 1);
    manager()->onBecomeArbiter();
    manager()->onSetCurrentConfig(opCtx.get());
    manager()->onStepUpComplete(opCtx.get(), 1);

    ASSERT_TRUE(manager()->getRecord(lsid) != nullptr);
}

TEST_F(SessionTableManagerTest, UpsertKeepsNewerRecord) {
    auto lsid = makeLogicalSessionIdForTest();
    const auto date = [](long long ms) {
        return Date_t::fromMillisSinceEpoch(ms);
    };
    ASSERT_EQ(manager()->upsert(makeRecord(lsid, TxnNumber(3), opTime(4), date(1000))),
              boost::none);

    // Same txnNumber, newer lastWriteOpTime: installed.
    ASSERT_EQ(manager()->upsert(makeRecord(lsid, TxnNumber(3), opTime(7), date(2000))),
              boost::none);
    ASSERT_EQ(manager()->getRecord(lsid)->getTxnNum(), TxnNumber(3));
    ASSERT_EQ(manager()->getRecord(lsid)->getLastWriteDate(), date(2000));

    // Same txnNumber, older lastWriteOpTime: ignored.
    ASSERT_EQ(manager()->upsert(makeRecord(lsid, TxnNumber(3), opTime(6), date(3000))), opTime(7));
    ASSERT_EQ(manager()->getRecord(lsid)->getLastWriteOpTime(), opTime(7));
    ASSERT_EQ(manager()->getRecord(lsid)->getLastWriteDate(), date(2000));

    // Same or different txnNumber, equal lastWriteOpTime: installed.
    ASSERT_EQ(manager()->upsert(makeRecord(lsid, TxnNumber(3), opTime(7), date(4000))),
              boost::none);
    ASSERT_EQ(manager()->getRecord(lsid)->getLastWriteOpTime(), opTime(7));
    ASSERT_EQ(manager()->getRecord(lsid)->getLastWriteDate(), date(4000));
    ASSERT_EQ(manager()->upsert(makeRecord(lsid, TxnNumber(4), opTime(7), date(5000))),
              boost::none);
    ASSERT_EQ(manager()->getRecord(lsid)->getTxnNum(), TxnNumber(4));
    ASSERT_EQ(manager()->getRecord(lsid)->getLastWriteOpTime(), opTime(7));
    ASSERT_EQ(manager()->getRecord(lsid)->getLastWriteDate(), date(5000));
}

TEST_F(SessionTableManagerTest, StorageEngineRestartKeepsTable) {
    auto lsid = makeLogicalSessionIdForTest();
    manager()->upsert(makeRecord(lsid, TxnNumber(1), opTime(1)));

    auto opCtx = makeOperationContext();
    // FCBIS restarts the storage engine twice between building the table in its recovery
    // and reading it in reconstructPreparedTransactions.
    for (size_t i = 0; i < 2; ++i) {
        Lock::GlobalWrite globalLk(opCtx.get());
        StorageControl::stopStorageControls(getServiceContext(),
                                            {ErrorCodes::InterruptedDueToStorageChange,
                                             "The storage engine is being reinitialized."},
                                            /*forRestart=*/false);
        reinitializeStorageEngine(opCtx.get(),
                                  StorageEngineInitFlags{},
                                  /*isReplSet=*/false,
                                  /*shouldRecoverFromOplogAsStandalone=*/false,
                                  /*shouldSkipOplogSampling=*/false,
                                  /*inStandaloneMode=*/false,
                                  [] {});
        getServiceContext()->getStorageEngine()->notifyStorageStartupRecoveryComplete();
    }

    ASSERT_TRUE(manager()->getRecord(lsid) != nullptr);
    ASSERT_EQ(manager()->getRecord(lsid)->getTxnNum(), TxnNumber(1));
}

}  // namespace
}  // namespace mongo
