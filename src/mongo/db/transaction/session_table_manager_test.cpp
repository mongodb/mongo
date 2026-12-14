// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/transaction/session_table_manager.h"

#include "mongo/bson/timestamp.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/server_options.h"
#include "mongo/db/service_context_d_test_fixture.h"
#include "mongo/db/session/logical_session_id_helpers.h"
#include "mongo/db/session/session_txn_record_gen.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/storage/control/storage_control.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/storage/storage_engine_init.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/db/transaction/session_record_update.h"
#include "mongo/db/transaction/session_table.h"
#include "mongo/unittest/server_parameter_guard.h"
#include "mongo/unittest/unittest.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/time_support.h"

#include <algorithm>
#include <memory>
#include <tuple>
#include <vector>

#include <boost/optional/optional.hpp>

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

TEST_F(SessionTableManagerTest, IsEnabledWithFlag) {
    unittest::ServerParameterGuard flag("featureFlagAsyncSessionTablePersistence", true);
    ASSERT_TRUE(SessionTableManager::isEnabled());
}

TEST_F(SessionTableManagerTest, IsDisabledWithoutFlag) {
    unittest::ServerParameterGuard flag("featureFlagAsyncSessionTablePersistence", false);
    ASSERT_FALSE(SessionTableManager::isEnabled());
}

TEST_F(SessionTableManagerTest, IsDisabledOnShardAndConfigServer) {
    unittest::ServerParameterGuard flag("featureFlagAsyncSessionTablePersistence", true);
    const auto savedRole = serverGlobalParams.clusterRole;
    ON_BLOCK_EXIT([&] { serverGlobalParams.clusterRole = savedRole; });

    serverGlobalParams.clusterRole = ClusterRole::ShardServer;
    ASSERT_FALSE(SessionTableManager::isEnabled());

    serverGlobalParams.clusterRole = {ClusterRole::ShardServer, ClusterRole::ConfigServer};
    ASSERT_FALSE(SessionTableManager::isEnabled());
}

using State = DurableTxnStateEnum;

SessionTxnRecord makeSessionTxnRecord(const LogicalSessionId& lsid,
                                      TxnNumber txnNum,
                                      const repl::OpTime& lastWriteOpTime,
                                      boost::optional<State> state = boost::none) {
    SessionTxnRecord record(lsid, txnNum, lastWriteOpTime, Date_t());
    record.setState(state);
    return record;
}

SessionTxnRecord makeInProgress(const LogicalSessionId& lsid,
                                TxnNumber txnNum,
                                const repl::OpTime& startOpTime) {
    auto record = makeSessionTxnRecord(lsid, txnNum, startOpTime, State::kInProgress);
    record.setStartOpTime(startOpTime);
    return record;
}

// 'startOpTime' is set only when the prepare is its transaction's first entry.
SessionTxnRecord makePrepared(const LogicalSessionId& lsid,
                              TxnNumber txnNum,
                              const repl::OpTime& lastWriteOpTime,
                              boost::optional<repl::OpTime> startOpTime = boost::none) {
    auto record = makeSessionTxnRecord(lsid, txnNum, lastWriteOpTime, State::kPrepared);
    record.setStartOpTime(startOpTime);
    return record;
}

SessionRecordUpdate replace(SessionTxnRecord record) {
    return SessionRecordReplace{std::move(record)};
}

class SessionTableManagerInstallTest : public SessionTableManagerTest {
protected:
    const SessionTable& table() {
        return manager()->table();
    }

    void install(std::vector<SessionRecordUpdate> updates) {
        manager()->installRecordUpdates(std::move(updates));
    }

    // Asserts the session's entry has 'lastWriteOpTime'.
    void assertEntryAt(const LogicalSessionId& lsid, const repl::OpTime& lastWriteOpTime) {
        auto entry = table().get(lsid);
        ASSERT_TRUE(entry);
        ASSERT_EQ(lastWriteOpTime, entry->getLastWriteOpTime());
    }

    bool isOpen(const LogicalSessionId& lsid) {
        auto open = table().getOpenTransactions();
        return std::any_of(open.begin(), open.end(), [&](const auto& record) {
            return record->getSessionId() == lsid;
        });
    }
};

TEST_F(SessionTableManagerInstallTest, ReplaceInstallsInOplogOrder) {
    const auto a = makeLogicalSessionIdForTest();
    const auto b = makeLogicalSessionIdForTest();
    install({replace(makeSessionTxnRecord(a, 1, opTime(1))),
             replace(makeSessionTxnRecord(b, 1, opTime(2))),
             replace(makeSessionTxnRecord(a, 2, opTime(3)))});
    assertEntryAt(a, opTime(3));
    ASSERT_EQ(2, table().get(a)->getTxnNum());
    assertEntryAt(b, opTime(2));
    ASSERT_EQ(2, table().getNumEntries());
}

TEST_F(SessionTableManagerInstallTest, PrepareTakesStartOpTimeFromInProgressEntry) {
    // The inProgress entry was installed by an earlier call.
    const auto a = makeLogicalSessionIdForTest();
    install({replace(makeInProgress(a, 1, opTime(1)))});
    install({replace(makePrepared(a, 1, opTime(2)))});

    // The inProgress entry is installed by the same call.
    const auto b = makeLogicalSessionIdForTest();
    install({replace(makeInProgress(b, 3, opTime(3))), replace(makePrepared(b, 3, opTime(4)))});

    for (const auto& [lsid, start, last] :
         {std::tuple{a, opTime(1), opTime(2)}, std::tuple{b, opTime(3), opTime(4)}}) {
        auto entry = table().get(lsid);
        ASSERT_TRUE(entry);
        ASSERT_TRUE(entry->getState() == State::kPrepared);
        ASSERT_EQ(last, entry->getLastWriteOpTime());
        ASSERT_EQ(start, entry->getStartOpTime());
        ASSERT_TRUE(isOpen(lsid));
    }
}

// A recovery replay installs the same prepare again over its own prepared entry.
TEST_F(SessionTableManagerInstallTest, PrepareReplayedOverItsPreparedEntryKeepsStartOpTime) {
    const auto a = makeLogicalSessionIdForTest();
    install({replace(makeInProgress(a, 1, opTime(1))), replace(makePrepared(a, 1, opTime(2)))});
    install({replace(makePrepared(a, 1, opTime(2)))});
    auto entry = table().get(a);
    ASSERT_TRUE(entry);
    ASSERT_TRUE(entry->getState() == State::kPrepared);
    ASSERT_EQ(opTime(2), entry->getLastWriteOpTime());
    ASSERT_EQ(opTime(1), entry->getStartOpTime());
}

TEST_F(SessionTableManagerInstallTest, PrepareWithoutInProgressEntryHasNoStartOpTime) {
    const auto a = makeLogicalSessionIdForTest();
    install({replace(makePrepared(a, 1, opTime(2)))});
    auto entry = table().get(a);
    ASSERT_TRUE(entry);
    ASSERT_TRUE(entry->getState() == State::kPrepared);
    ASSERT_FALSE(entry->getStartOpTime());
    ASSERT_TRUE(isOpen(a));
}

TEST_F(SessionTableManagerInstallTest, PrepareOverAnotherTransactionHasNoStartOpTime) {
    const auto committed = makeLogicalSessionIdForTest();
    const auto inProgress = makeLogicalSessionIdForTest();
    install({replace(makeSessionTxnRecord(committed, 1, opTime(1), State::kCommitted)),
             replace(makeInProgress(inProgress, 1, opTime(2)))});
    install({replace(makePrepared(committed, 2, opTime(3))),
             replace(makePrepared(inProgress, 2, opTime(4)))});
    for (const auto& lsid : {committed, inProgress}) {
        auto entry = table().get(lsid);
        ASSERT_TRUE(entry);
        ASSERT_EQ(2, entry->getTxnNum());
        ASSERT_TRUE(entry->getState() == State::kPrepared);
        ASSERT_FALSE(entry->getStartOpTime());
    }
}

TEST_F(SessionTableManagerInstallTest, FirstEntryPrepareKeepsItsStartOpTime) {
    const auto a = makeLogicalSessionIdForTest();
    install({replace(makePrepared(a, 1, opTime(5), opTime(5)))});
    auto entry = table().get(a);
    ASSERT_TRUE(entry);
    ASSERT_TRUE(entry->getState() == State::kPrepared);
    ASSERT_EQ(opTime(5), entry->getStartOpTime());
}

}  // namespace
}  // namespace mongo
