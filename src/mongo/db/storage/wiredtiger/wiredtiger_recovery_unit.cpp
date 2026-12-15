// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/storage/wiredtiger/wiredtiger_recovery_unit.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/parse_number.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/util/builder_fwd.h"
#include "mongo/db/commands/server_status/server_status_metric.h"
#include "mongo/db/rss/persistence_provider.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/server_options.h"
#include "mongo/db/storage/exceptions.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_begin_transaction_block.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_connection.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_error_util.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_kv_engine.h"
#include "mongo/db/storage/wiredtiger/wiredtiger_stats.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/compiler.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/hex.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/stacktrace.h"
#include "mongo/util/str.h"
#include "mongo/util/testing_proctor.h"

#include <algorithm>
#include <cerrno>
#include <string>

#include <wiredtiger.h>

#include <boost/cstdint.hpp>
#include <boost/optional/optional.hpp>
#include <fmt/format.h>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kStorage


namespace mongo {
namespace {

logv2::LogSeverity kSlowTransactionSeverity = logv2::LogSeverity::Debug(1);

MONGO_FAIL_POINT_DEFINE(doUntimestampedWritesForIdempotencyTests);
MONGO_FAIL_POINT_DEFINE(forceCheckpointOnTableCreate);

const char* getIsolationConfig(RecoveryUnit::Isolation isolation) {
    switch (isolation) {
        case RecoveryUnit::Isolation::readUncommitted:
            return "isolation=read-uncommitted";
        case RecoveryUnit::Isolation::readCommitted:
            return "isolation=read-committed";
        case RecoveryUnit::Isolation::snapshot:
            return "isolation=snapshot";
    }
    MONGO_UNREACHABLE;
}

void handleWriteContextForDebugging(WiredTigerRecoveryUnit& ru, Timestamp& ts) {
    if (ru.shouldGatherWriteContextForDebugging()) {
        BSONObjBuilder builder;

        std::string s;
        StringStackTraceSink sink{s};
        printStackTrace(sink);
        builder.append("stacktrace", s);

        builder.append("timestamp", ts);

        ru.storeWriteContextForDebugging(builder.obj());
    }
}

}  // namespace

MONGO_FAIL_POINT_DEFINE(WTStepDownRollbackAtCommit);

Atomic<std::int64_t> snapshotTooOldErrorCount{0};

// Number of transactions rejected with TransactionTooLarge because their WiredTiger log record
// exceeds the 4GB single-record limit.
auto& txnLogRecordTooLargeCount =
    *MetricBuilder<Counter64>("storage.transactionLogRecordTooLargeErrors");

WiredTigerRecoveryUnit::WiredTigerRecoveryUnit(WiredTigerConnection* sc)
    : WiredTigerRecoveryUnit(sc, sc->getKVEngine()->getOplogManager()) {}

WiredTigerRecoveryUnit::WiredTigerRecoveryUnit(WiredTigerConnection* connection,
                                               StorageOplogManager* oplogManager)
    : _connection(connection), _oplogManager(oplogManager) {}

void WiredTigerRecoveryUnit::_ensureSession() {
    if (_managedSession) {
        return;
    }

    invariant(!_session);
    if (_opCtx) {
        _managedSession = _connection->getSession(*_opCtx, getIsolationConfig(_isolation));
    } else {
        _managedSession = _connection->getUninterruptibleSession(getIsolationConfig(_isolation));
    }
    _session = _managedSession.get();

    if (_ignoreCacheSize) {
        _session->modifyConfiguration("ignore_cache_size=true", "ignore_cache_size=false");
    }
}

WiredTigerSession* WiredTigerRecoveryUnit::getSessionNoTxn() {
    _ensureSession();
    return _session;
}

WiredTigerRecoveryUnit::~WiredTigerRecoveryUnit() {
    invariant(!_inUnitOfWork(), toString(_getState()));
    if (_isolation == Isolation::snapshot) {
        _abort();
    }
}

void WiredTigerRecoveryUnit::_setAndValidateTableTimestamps(
    boost::optional<Timestamp> commitTimestamp) {
    auto* kvEngine = checked_cast<const WiredTigerKVEngine*>(_connection->getKVEngine());
    auto stepdownEpoch = kvEngine->getStepDownEpoch();
    auto& provider = rss::ReplicatedStorageService::get(_opCtx).getPersistenceProvider();
    for (auto& [_, ts, state] : _createdTables) {
        // Writes that never had a timestamp are assigned the transaction's last timestamp at commit
        // (see RecoveryUnit::setTimestamp()); stamp such tables the same way so each publish epoch
        // matches the table's catalog writes.
        if (ts.isNull()) {
            if (commitTimestamp && !commitTimestamp->isNull()) {
                ts = *commitTimestamp;
            } else {
                // If this invariant fails a table was created in a transaction with no timestamp or
                // schema epoch set
                invariant(_schemaEpoch);
            }
        }
        if (!stepdownEpoch)
            continue;

        auto epoch = provider.getSchemaEpochForTimestamp(ts);
        switch (state) {
            case StepdownState::before:
                if (epoch > stepdownEpoch)
                    throwWriteConflictException(
                        "table created before the stepdown epoch was set cannot "
                        "publish with an epoch above it.");
                break;
            case StepdownState::after:
                if (epoch <= stepdownEpoch)
                    throwWriteConflictException(
                        "table created after the stepdown epoch was set cannot "
                        "publish at or below it");
                break;
        }
    }
}

void WiredTigerRecoveryUnit::_publishTables(boost::optional<uint64_t> schemaEpoch) {
    if (_createdTables.empty())
        return;

    auto* kvEngine = _connection->getKVEngine();
    if (schemaEpoch) {
        // setSchemaEpoch() is only used for the two tables that must exist before timestamping
        // is available (the catalog and the oplog itself), each created alone in its own
        // transaction.
        invariant(_createdTables.size() == 1);
        kvEngine->publishIdent(*this, _createdTables[0].uri, *schemaEpoch);
    } else {
        auto& provider = rss::ReplicatedStorageService::get(_opCtx).getPersistenceProvider();
        // Publish each table at the epoch of the write that introduced it, so any checkpoint
        // whose epoch covers a table's catalog entry also covers the table.
        for (const auto& table : _createdTables) {
            // If this invariant fails, a table was created without a timestamp in a transaction
            // that never called setSchemaEpoch().
            invariant(!table.timestamp.isNull());
            uint64_t epoch = provider.getSchemaEpochForTimestamp(table.timestamp);
            kvEngine->publishIdent(*this, table.uri, epoch);
        }
    }
}

void WiredTigerRecoveryUnit::_commitAndPublishTables(WiredTigerKVEngineBase* kvEngine,
                                                     bool needsAllDurablePin) {
    // _txnClose() resets per-transaction state including _schemaEpoch; snapshot it for publishing
    // untimestamped table creates after the commit.
    const boost::optional<uint64_t> schemaEpoch = _schemaEpoch;
    {
        // Pin the all_durable timestamp before committing to prevent the stable timestamp from
        // advancing past our commit timestamp before we can publish the tables.
        uint64_t pinnedTs = 0;
        if (needsAllDurablePin) {
            pinnedTs = kvEngine->getRawAllDurableTimestamp();
            kvEngine->pinAllDurableTimestamp(pinnedTs);
        }
        ON_BLOCK_EXIT([&] {
            if (needsAllDurablePin)
                kvEngine->unpinAllDurableTimestamp(pinnedTs);
        });

        _txnClose(true);
        _publishTables(schemaEpoch);
    }

    // Re-trigger the oplog visibility update now that the all_durable pin has been released. The
    // initial trigger inside _txnClose() fires while the pin is still held, so the visibility
    // thread may read a stale (pinned) all_durable value and skip the update. This second trigger
    // ensures the visibility thread re-reads the true all_durable.
    if (needsAllDurablePin && _oplogManager) {
        _oplogManager->triggerOplogVisibilityUpdate();
    }
}

void WiredTigerRecoveryUnit::_commit(boost::optional<Timestamp> commitTime) {
    auto* kvEngine = _connection->getKVEngine();
    bool willPublishTables = !_createdTables.empty() && kvEngine && kvEngine->usesSchemaEpochs();
    if (willPublishTables) {
        _setAndValidateTableTimestamps(commitTime);
    }

    bool notifyDone = !_prepareTimestamp.isNull();
    if (_session && _isActive()) {
        try {
            if (willPublishTables) {
                // In disaggregated storage mode, if this transaction created tables and has a
                // timestamp, pin all_durable before committing to prevent stable from advancing
                // past our commit timestamp before we can publish the tables. This is only needed
                // on primaries, where stable is derived from all_durable. On secondaries, the
                // stable timestamp is controlled by the replication machinery and only advances
                // after oplog batch application completes. We detect this case via _commitTimestamp
                // being set (by TimestampBlock before the WUOW on secondaries).
                bool needsAllDurablePin =
                    _commitTimestamp.isNull() && commitTime && !commitTime->isNull();
                _commitAndPublishTables(kvEngine, needsAllDurablePin);
            } else {
                _txnClose(true);
            }
        } catch (const StorageUnavailableException&) {
            if (_wtTransactionReleasedOnCommitFailure) {
                // WT_ROLLBACK from commit_transaction: the WT transaction is already released, but
                // the state is still kActiveInUnitOfWork.
                // Transition to kInactiveInUnitOfWork so that:
                //  - _isActive() returns false, preventing _abort() from calling
                //    rollback_transaction on the already-released WT session.
                //  - _inUnitOfWork() returns true, satisfying doAbortUnitOfWork() invariant
                //    when the WUOW/StorageWriteTransaction destructor calls abort().
                _setState(State::kInactiveInUnitOfWork);
                // Reset the flag.
                _wtTransactionReleasedOnCommitFailure = false;
            }
            throw;
        }
    } else {
        if (willPublishTables) {
            // Creating a published table without a data write can only happen in follower mode or
            // when replaying the oplog as part of magic restore, as a leader creating published
            // tables must replicate that creation
            invariant(!kvEngine->isInLeaderMode() || storageGlobalParams.magicRestore);
            _publishTables(_schemaEpoch);
        }
        _resetPerTransactionState();
    }
    _setState(State::kCommitting);

    if (notifyDone) {
        _connection->notifyPreparedUnitOfWorkHasCommittedOrAborted();
    }

    commitRegisteredChanges(commitTime);
    _setState(State::kInactive);
    _createdTables.clear();
}

void WiredTigerRecoveryUnit::_abort() {
    bool notifyDone = !_prepareTimestamp.isNull();
    if (_session && _isActive()) {
        _txnClose(false);
    } else {
        _resetPerTransactionState();
    }
    _setState(State::kAborting);

    if (notifyDone) {
        _connection->notifyPreparedUnitOfWorkHasCommittedOrAborted();
    }

    abortRegisteredChanges();
    _createdTables.clear();
    _setState(State::kInactive);
}

void WiredTigerRecoveryUnit::doBeginUnitOfWork() {
    invariant(!_inUnitOfWork(), toString(_getState()));
    invariant(!_isCommittingOrAborting(),
              str::stream() << "cannot begin unit of work while commit or rollback handlers are "
                               "running: "
                            << toString(_getState()));
    _setState(_isActive() ? State::kActive : State::kInactiveInUnitOfWork);
}

void WiredTigerRecoveryUnit::prepareUnitOfWork() {
    invariant(_inUnitOfWork(), toString(_getState()));
    invariant(!_prepareTimestamp.isNull());

    auto session = getSession();

    logv2::DynamicAttributes attrs;
    attrs.add("prepareTimestamp", _prepareTimestamp);
    if (_preparedId.has_value()) {
        attrs.add("preparedId", _preparedId.value());
    }

    LOGV2_DEBUG(22410, 1, "preparing transaction at time: {prepareTimestamp}", attrs);

    std::stringstream conf;
    conf << "prepare_timestamp=" << unsignedHex(_prepareTimestamp.asULL());

    // The prepared_id is used to recover prepared transactions when restoring from a checkpoint.
    if (_preparedId.has_value()) {
        conf << ",prepared_id=" << unsignedHex(_preparedId.value());
    }
    std::string confStr = conf.str();

    // Prepare the transaction.
    invariantWTOK(session->prepare_transaction(confStr.c_str()), *session);

    // Avoids a situation where committing or rolling back a prepared transaction hangs with
    // concurrent operations trying to read documents modified by the prepared transaction. This
    // avoids the prepared transaction from being opted into optional eviction to avoid the
    // situation where it's unable to evict anything due to pages being pinned by the concurrent
    // operations hitting a prepare conflict.
    setNoEvictionAfterCommitOrRollback();
}

void WiredTigerRecoveryUnit::doCommitUnitOfWork(boost::optional<Timestamp> commitTime) {
    invariant(_inUnitOfWork(), toString(_getState()));
    _commit(commitTime);
}

void WiredTigerRecoveryUnit::doAbortUnitOfWork() {
    invariant(_inUnitOfWork(), toString(_getState()));
    _abort();
}

void WiredTigerRecoveryUnit::setPrefetching(bool enable) {
    invariant(!_inUnitOfWork(), toString(_getState()));
    invariant(getSessionNoTxn()->cursorsOut() == 0);

    auto session = getSessionNoTxn();
    StringBuilder config;
    config << "prefetch=(enabled=" << (enable ? "true" : "false") << ")";
    session->modifyConfiguration(config.str(), "prefetch=(enabled=false)");
}

void WiredTigerRecoveryUnit::assertInActiveTxn() const {
    if (_isActive()) {
        return;
    }
    LOGV2_FATAL(28575, "Recovery unit is not active.", "currentState"_attr = _getState());
}

void WiredTigerRecoveryUnit::setTxnModified() {
    if (_multiTimestampConstraintTracker.isTxnModified) {
        return;
    }

    _multiTimestampConstraintTracker.isTxnModified = true;
    if (!_lastTimestampSet) {
        _multiTimestampConstraintTracker.txnHasNonTimestampedWrite = true;
    }
}

boost::optional<int64_t> WiredTigerRecoveryUnit::getOplogVisibilityTs() {
    getSession();
    return _oplogVisibleTs;
}

void WiredTigerRecoveryUnit::setOplogVisibilityTs(boost::optional<int64_t> oplogVisibleTs) {
    _oplogVisibleTs = oplogVisibleTs;
}

bool WiredTigerRecoveryUnit::getReadOplogAheadOfVisibility() const {
    return _readOplogAheadOfVisibility;
}

void WiredTigerRecoveryUnit::setReadOplogAheadOfVisibility(bool value) {
    _readOplogAheadOfVisibility = value;
    if (value) {
        // Exempt already-open snapshots' future oplog cursors immediately.
        _oplogVisibleTs = boost::none;
    }
}

WiredTigerSession* WiredTigerRecoveryUnit::getSession() {
    if (_isolation != Isolation::snapshot) {
        return getSessionNoTxn();
    }
    if (!_isActive()) {
        _optionsUsedToOpenSnapshot = kDefaultOpenSnapshotOptions;
        _txnOpen();
        _setState(_inUnitOfWork() ? State::kActive : State::kActiveNotInUnitOfWork);
    }
    return _session;
}

void WiredTigerRecoveryUnit::doAbandonSnapshot() {
    invariant(!_inUnitOfWork(), toString(_getState()));
    if (_isActive()) {
        // Can't be in a WriteUnitOfWork, so safe to rollback if the AbandonSnapshotMode is
        // kAbort. If kCommit, however, then any active cursors will remain positioned and valid.
        _txnClose(/*commit=*/_abandonSnapshotMode == AbandonSnapshotMode::kCommit);
    }
    _setState(State::kInactive);
}

void WiredTigerRecoveryUnit::preallocateSnapshot(const OpenSnapshotOptions& options) {
    // Begin a new transaction, if one is not already started.
    if (!_isActive()) {
        _optionsUsedToOpenSnapshot = options;
        _txnOpen();
        _setState(_inUnitOfWork() ? State::kActive : State::kActiveNotInUnitOfWork);
    } else {
        invariant(options == _optionsUsedToOpenSnapshot);
    }
}

void WiredTigerRecoveryUnit::_resetPerTransactionState() {
    // We reset the _lastTimestampSet between transactions. Since it is legal for one
    // transaction on a RecoveryUnit to call setTimestamp() and another to call
    // setCommitTimestamp().
    _lastTimestampSet = boost::none;
    _multiTimestampConstraintTracker.isTxnModified = false;
    _multiTimestampConstraintTracker.txnHasNonTimestampedWrite = false;
    _multiTimestampConstraintTracker.ignoreAllMultiTimestampConstraints = false;
    while (!_multiTimestampConstraintTracker.timestampOrder.empty()) {
        _multiTimestampConstraintTracker.timestampOrder.pop();
    }
    _prepareTimestamp = Timestamp();
    _durableTimestamp = Timestamp();
    _rollbackTimestamp = Timestamp();
    _preparedId = boost::none;
    _oplogVisibleTs = boost::none;
    _schemaEpoch = boost::none;
    _orderedCommit = true;  // Default value is true; we assume all writes are ordered.
    _noEvictionAfterCommitOrRollback = false;
    if (_untimestampedWriteAssertionLevel !=
        RecoveryUnit::UntimestampedWriteAssertionLevel::kSuppressAlways) {
        _untimestampedWriteAssertionLevel =
            RecoveryUnit::UntimestampedWriteAssertionLevel::kEnforce;
    }
    // Reset the kLastApplied read source back to the default of kNoTimestamp. Any reader requiring
    // kLastApplied will set the read source again before reading. Resetting this read source
    // simplifies the handling when stepup happens concurrently with read operations.
    if (_timestampReadSource == ReadSource::kLastApplied) {
        _timestampReadSource = ReadSource::kNoTimestamp;
    }
}

void WiredTigerRecoveryUnit::_txnClose(bool commit) {
    invariant(_isActive(), toString(_getState()));
    WiredTigerConnection::BlockShutdown blockShutdown(_connection);
    if (_connection->isCleanShuttingDown()) {
        // The WT_CONNECTION is being torn down; the underlying WT_SESSION will be (or has already
        // been) freed by WT_CONNECTION::close, so calling rollback/commit_transaction here would
        // be a use-after-free. WT itself rolls back any active transactions during connection
        // close.
        return;
    }
    if (!_readAtTimestamp.isNull()) {
        _lastReadTimestampFromClosedTxn = _readAtTimestamp;
    }

    if (TestingProctor::instance().isEnabled() && shouldGatherWriteContextForDebugging() &&
        commit) {
        LOGV2(5703402,
              "Closing transaction with write context for debugging",
              "count"_attr = getWriteContextForDebugging().size());
        for (auto const& ctx : getWriteContextForDebugging()) {
            LOGV2_OPTIONS(5703403,
                          {logv2::LogTruncation::Disabled},
                          "Write context for debugging",
                          "context"_attr = ctx);
        }

        getWriteContextForDebugging().clear();
        // We clear the context here, but we don't unset the flag. We need it still set to prevent a
        // WCE loop in the multi-timestamp constraint code below. We are also expecting to hit the
        // LOGV2_FATAL below, and don't really need to worry about re-using this recovery unit. If
        // this changes in the future, we might need to unset _gatherWriteContextForDebugging under
        // some conditions.
    }

    if (!_multiTimestampConstraintTracker.ignoreAllMultiTimestampConstraints &&
        _multiTimestampConstraintTracker.txnHasNonTimestampedWrite &&
        _multiTimestampConstraintTracker.timestampOrder.size() >= 2) {
        // The first write in this transaction was not timestamped. Other writes have used at least
        // two different timestamps. This violates the multi timestamp constraint where if a
        // transaction sets multiple timestamps, the first timestamp must be set prior to any
        // writes. Vice-versa, if a transaction writes a document before setting a timestamp, it
        // must not set multiple timestamps.
        if (TestingProctor::instance().isEnabled() && !shouldGatherWriteContextForDebugging()) {
            setGatherWriteContextForDebugging(true);
            LOGV2_ERROR(5703401,
                        "Found a violation of multi-timestamp constraint. Retrying operation to "
                        "collect extra debugging context for the involved writes.");
            throwWriteConflictException("Violation of multi-timestamp constraint.");
        }
        if (commit) {
            LOGV2_FATAL(
                4877100,
                "Multi timestamp constraint violated. Transactions setting multiple timestamps "
                "must set the first timestamp prior to any writes.",
                "numTimestampsUsed"_attr = _multiTimestampConstraintTracker.timestampOrder.size(),
                "lastSetTimestamp"_attr = _multiTimestampConstraintTracker.timestampOrder.top());
        }
    }

    if (_timer) {
        const int transactionTime = _timer->millis();
        // `serverGlobalParams.slowMs` can be set to values <= 0. In those cases, give logging a
        // break.
        if (transactionTime >= std::max(1, serverGlobalParams.slowMS.load())) {
            LOGV2_DEBUG(22411,
                        kSlowTransactionSeverity.toInt(),
                        "Slow WT transaction. Lifetime of SnapshotId {snapshotId} was "
                        "{transactionTime}ms",
                        "snapshotId"_attr = getSnapshotId().toNumber(),
                        "transactionTime"_attr = transactionTime);
        }
    }

    int wtRet;
    if (commit) {
        if (!_commitTimestamp.isNull()) {
            // There is currently no scenario where it is intentional to commit before the current
            // read timestamp.
            invariant(_readAtTimestamp.isNull() || _commitTimestamp >= _readAtTimestamp);

            if (MONGO_likely(!doUntimestampedWritesForIdempotencyTests.shouldFail())) {
                _session->timestamp_transaction_uint(WT_TS_TXN_TYPE_COMMIT,
                                                     _commitTimestamp.asULL());
            }
            _isTimestamped = true;
        }

        if (!_durableTimestamp.isNull()) {
            _session->timestamp_transaction_uint(WT_TS_TXN_TYPE_DURABLE, _durableTimestamp.asULL());
        }

        if (_noEvictionAfterCommitOrRollback) {
            // The only point at which commit_transaction() can do eviction work is in the
            // bonus-eviction phase. Ignoring the cache size skips that phase, so the call cannot be
            // held up behind eviction.
            _session->modifyConfiguration("ignore_cache_size=true", "ignore_cache_size=false");
        }

        if (!_createdTables.empty() && _isTimestamped) {
            _forceCheckpointOnTableCreateForTestingIfEnabled();
        }

        if (MONGO_unlikely(WTStepDownRollbackAtCommit.shouldFail())) {
            // Simulate a WT_ROLLBACK error with WT_STEP_DOWN sub-error from commit_transaction.
            _session->rollback_transaction(nullptr);
            _resetPerTransactionState();
            _wtTransactionReleasedOnCommitFailure = true;
            throwWriteConflictException("WT_ROLLBACK due to WT_STEP_DOWN at commit_transaction");
        }
        wtRet = _session->commit_transaction(nullptr);

        LOGV2_DEBUG(
            22412, 3, "WT commit_transaction", "snapshotId"_attr = getSnapshotId().toNumber());
    } else {
        invariant(_abandonSnapshotMode == AbandonSnapshotMode::kAbort);
        if (_noEvictionAfterCommitOrRollback) {
            // The only point at which rollback_transaction() can do eviction work is in the
            // bonus-eviction phase. Ignoring the cache size skips that phase, so the call cannot be
            // held up behind eviction.
            _session->modifyConfiguration("ignore_cache_size=true", "ignore_cache_size=false");
        }

        std::string confStr;
        const char* conf = nullptr;
        if (!_rollbackTimestamp.isNull()) {
            confStr = fmt::format("rollback_timestamp={}", unsignedHex(_rollbackTimestamp.asULL()));
            conf = confStr.c_str();
        }

        wtRet = _session->rollback_transaction(conf);

        LOGV2_DEBUG(22413,
                    3,
                    "WT rollback_transaction",
                    "snapshotId"_attr = getSnapshotId().toNumber(),
                    "rollbackTimestamp"_attr = _rollbackTimestamp);
    }

    // Restore the session unless the recovery unit as a whole opted out of eviction, in which case
    // the flag must stay set for the sessions that outlive this transaction.
    if (_noEvictionAfterCommitOrRollback && !_ignoreCacheSize) {
        _session->modifyConfiguration("ignore_cache_size=false", "ignore_cache_size=false");
    }

    if (_isTimestamped) {
        if (!_orderedCommit && _oplogManager) {
            // We only need to update oplog visibility where commits can be out-of-order with
            // respect to their assigned optime. This will ensure the oplog read timestamp gets
            // updated when oplog 'holes' are filled: the last commit filling the last hole will
            // prompt the oplog read timestamp to be forwarded.
            //
            // This should happen only on primary nodes.
            _oplogManager->triggerOplogVisibilityUpdate();
        }
        _isTimestamped = false;
    }
    // TODO SERVER-132427: Handle prepared transactions during disagg stepdown.
    //
    // If the commit_transaction fails due to a concurrent stepdown, clean up the
    // per-transaction state so the recovery unit can be reused for a retry, and throw a
    // WriteConflictException so that callers (e.g. writeConflictRetry) can retry. We need to
    // clean up the per-transaction state because WT has already released the transaction
    // internally.
    if (commit && wtRet == WT_ROLLBACK) {
        auto gle = _session->getLastError();
        if (gle.sub_level_err == WT_STEP_DOWN) {
            _resetPerTransactionState();
            _wtTransactionReleasedOnCommitFailure = true;
            throwWriteConflictException(
                "Storage engine no longer in primary mode when committing storage transaction");
        }
    }

    // EFBIG means the commit log record exceeded WT's 4GB limit, and WT has already rolled back
    // and released the transaction. Leave the active state (staying in the unit of work if we
    // were in one, since doAbandonSnapshot can also reach here) so the later abort does not roll
    // back the released session, and report a user error instead of crashing.
    if (commit && wtRet == EFBIG) {
        txnLogRecordTooLargeCount.increment();
        _resetPerTransactionState();
        _setState(_inUnitOfWork() ? State::kInactiveInUnitOfWork : State::kInactive);
        auto gle = _session->getLastError();
        uasserted(ErrorCodes::TransactionTooLarge,
                  str::stream() << "Transaction too large to commit: the transaction's commit log "
                                   "record exceeds the maximum size supported "
                                   "by the storage engine"
                                << (gle.err_msg && gle.err_msg[0] != '\0'
                                        ? fmt::format(": {}", gle.err_msg)
                                        : ""));
    }
    invariantWTOK(wtRet, *_session);

    invariant(!_lastTimestampSet || _commitTimestamp.isNull(),
              str::stream() << "Cannot have both a _lastTimestampSet and a "
                               "_commitTimestamp. _lastTimestampSet: "
                            << _lastTimestampSet->toString()
                            << ". _commitTimestamp: " << _commitTimestamp.toString());

    _resetPerTransactionState();
}

void WiredTigerRecoveryUnit::_forceCheckpointOnTableCreateForTestingIfEnabled() {
    if (MONGO_unlikely(forceCheckpointOnTableCreate.shouldFail())) {
        auto cpSession = _connection->getUninterruptibleSession();
        int cpRet = cpSession->checkpoint("use_timestamp=true");
        if (cpRet != EBUSY && cpRet != ENOTSUP && cpRet != EINVAL) {
            invariantWTOK(cpRet, *cpSession);
        }
        LOGV2(11873600,
              "Forced checkpoint before committing table-creating transaction",
              "numCreatedTables"_attr = _createdTables.size(),
              "result"_attr = cpRet);
    }
}

Status WiredTigerRecoveryUnit::majorityCommittedSnapshotAvailable() const {
    invariant(_timestampReadSource == ReadSource::kMajorityCommitted);
    auto snapshotName = _connection->snapshotManager().getMinSnapshotForNextCommittedRead();
    if (!snapshotName) {
        return {ErrorCodes::ReadConcernMajorityNotAvailableYet,
                "Read concern majority reads are currently not possible."};
    }
    return Status::OK();
}

boost::optional<Timestamp> WiredTigerRecoveryUnit::getLastUsedReadTimestamp() const {
    return _lastReadTimestampFromClosedTxn;
}

boost::optional<Timestamp> WiredTigerRecoveryUnit::getPointInTimeReadTimestamp() {
    // After a ReadSource has been set on this RecoveryUnit, callers expect that this method returns
    // the read timestamp that will be used for current or future transactions. Because callers use
    // this timestamp to inform visibility of operations, it is therefore necessary to open a
    // transaction to establish a read timestamp, but only for ReadSources that are expected to have
    // read timestamps.
    switch (_timestampReadSource) {
        case ReadSource::kNoTimestamp:
            return boost::none;
        case ReadSource::kProvided:
            // The read timestamp is set by the user and does not require a transaction to be open.
            invariant(!_readAtTimestamp.isNull());
            return _readAtTimestamp;
        case ReadSource::kLastApplied:
            // The lastApplied timestamp is not always available if the system has not accepted
            // writes, so it is not possible to invariant that it exists.
            if (_readAtTimestamp.isNull()) {
                return boost::none;
            }
            return _readAtTimestamp;
        // The following ReadSources can only establish a read timestamp when a transaction is
        // opened.
        case ReadSource::kNoOverlap:
        case ReadSource::kAllDurableSnapshot:
        case ReadSource::kMajorityCommitted:
            break;
    }

    // Ensure a transaction is opened.
    getSession();

    switch (_timestampReadSource) {
        case ReadSource::kLastApplied:
        case ReadSource::kNoOverlap:
            // The lastApplied and allDurable timestamps are not always available if the system has
            // not accepted writes, so it is not possible to invariant that it exists as other
            // ReadSources do.
            if (!_readAtTimestamp.isNull()) {
                return _readAtTimestamp;
            }
            return boost::none;
        case ReadSource::kAllDurableSnapshot:
        case ReadSource::kMajorityCommitted:
            invariant(!_readAtTimestamp.isNull());
            return _readAtTimestamp;

        // The following ReadSources returned values in the first switch block.
        case ReadSource::kNoTimestamp:
        case ReadSource::kProvided:
            MONGO_UNREACHABLE;
    }
    MONGO_UNREACHABLE;
}


namespace {
inline boost::optional<int64_t> operationTimeoutArg(Milliseconds timeout) {
    if (timeout.count() > 0) {
        return durationCount<Milliseconds>(timeout);
    }
    return boost::none;
}
}  // namespace

void WiredTigerRecoveryUnit::_txnOpen() {
    invariant(!_isActive(), toString(_getState()));
    invariant(!_isCommittingOrAborting(),
              str::stream() << "commit or rollback handler reopened transaction: "
                            << toString(_getState()));

    tassert(10775300,
            "Must be using snapshot isolation to open a WT transaction",
            _isolation == Isolation::snapshot);

    _lastReadTimestampFromClosedTxn = boost::none;

    ensureSnapshot();
    _ensureSession();

    // WiredTiger's transaction stats are reset after a transaction is completed either by commit or
    // abort, so we need to reset the base value in case this recovery unit is used for more than
    // one transaction to be able to compute the difference correctly.
    _sessionStatsAfterLastOperation = WiredTigerStats();

    // Only start a timer for transaction's lifetime if we're going to log it.
    if (shouldLog(MONGO_LOGV2_DEFAULT_COMPONENT, kSlowTransactionSeverity)) {
        _timer.reset(new Timer());
    }

    // A non-empty _preparedId at transaction start means the caller intends to reclaim the
    // corresponding prepared transaction during startup recovery. In this case, a read source
    // must not be set, since it is not applicable.
    if (_preparedId) {
        tassert(11447700,
                "Read source should not be specified when recovering a prepared transaction.",
                _timestampReadSource == ReadSource::kNoTimestamp);
        tassert(
            11447701,
            "Rounding up prepared timestamps is incompatible with claiming a prepared transaction",
            !_optionsUsedToOpenSnapshot.roundUpPreparedTimestamps);
    }

    switch (_timestampReadSource) {
        case ReadSource::kNoTimestamp: {
            // Leave _oplogVisibleTs unset when reading oplog ahead of visibility.
            if (_oplogManager && !_readOplogAheadOfVisibility) {
                _oplogVisibleTs = static_cast<std::int64_t>(_oplogManager->getOplogReadTimestamp());
            }
            WiredTigerBeginTxnBlock(_session,
                                    _prepareConflictBehavior,
                                    _optionsUsedToOpenSnapshot.roundUpPreparedTimestamps,
                                    RoundUpReadTimestamp::kNoRoundError,
                                    _untimestampedWriteAssertionLevel,
                                    _preparedId,
                                    operationTimeoutArg(_operationTimeout))
                .done();
            break;
        }
        case ReadSource::kMajorityCommitted: {
            _readAtTimestamp = _connection->snapshotManager().beginTransactionOnCommittedSnapshot(
                _session,
                _prepareConflictBehavior,
                _optionsUsedToOpenSnapshot.roundUpPreparedTimestamps,
                _untimestampedWriteAssertionLevel,
                operationTimeoutArg(_operationTimeout));
            break;
        }
        case ReadSource::kLastApplied: {
            // Reads at lastApplied must still obey oplog visibility. Usually, oplog visibility is
            // ahead of lastApplied, so there should be no behavioral differences. However, during
            // step-up, the new primary writes a no-op that advances lastApplied
            // directly, before the asynchronous oplog visibility thread has caught up. This will
            // prevent secondaries from reading the no-op entry prematurely.
            if (_oplogManager) {
                _oplogVisibleTs = static_cast<std::int64_t>(_oplogManager->getOplogReadTimestamp());
            }
            _beginTransactionAtLastAppliedTimestamp();
            break;
        }
        case ReadSource::kNoOverlap: {
            _readAtTimestamp = _beginTransactionAtNoOverlapTimestamp();
            break;
        }
        case ReadSource::kAllDurableSnapshot: {
            if (_readAtTimestamp.isNull()) {
                _readAtTimestamp = _beginTransactionAtAllDurableTimestamp();
                break;
            }
            [[fallthrough]];  // Continue to the next case to read at the _readAtTimestamp.
        }
        case ReadSource::kProvided: {
            WiredTigerBeginTxnBlock txnOpen(_session,
                                            _prepareConflictBehavior,
                                            _optionsUsedToOpenSnapshot.roundUpPreparedTimestamps,
                                            RoundUpReadTimestamp::kNoRoundError,
                                            _untimestampedWriteAssertionLevel,
                                            /*claimPreparedId=*/boost::none,
                                            operationTimeoutArg(_operationTimeout));
            auto status = txnOpen.setReadSnapshot(_readAtTimestamp);

            if (!status.isOK() && status.code() == ErrorCodes::BadValue) {
                // SnapshotTooOld errors indicate that PIT ops are failing to find an available
                // snapshot at their specified atClusterTime.
                snapshotTooOldErrorCount.addAndFetch(1);
                uasserted(ErrorCodes::SnapshotTooOld,
                          str::stream() << "Read timestamp " << _readAtTimestamp.toString()
                                        << " is older than the oldest available timestamp.");
            }
            uassertStatusOK(status);
            txnOpen.done();
            break;
        }
    }

    LOGV2_DEBUG(22414,
                3,
                "WT begin_transaction",
                "snapshotId"_attr = getSnapshotId().toNumber(),
                "readSource"_attr = toString(_timestampReadSource));
}

Timestamp WiredTigerRecoveryUnit::_beginTransactionAtAllDurableTimestamp() {
    WiredTigerBeginTxnBlock txnOpen(_session,
                                    _prepareConflictBehavior,
                                    _optionsUsedToOpenSnapshot.roundUpPreparedTimestamps,
                                    RoundUpReadTimestamp::kRound,
                                    _untimestampedWriteAssertionLevel,
                                    /*claimPreparedId=*/boost::none,
                                    operationTimeoutArg(_operationTimeout));
    Timestamp txnTimestamp = _connection->getKVEngine()->getAllDurableTimestamp();
    auto status = txnOpen.setReadSnapshot(txnTimestamp);
    fassert(50948, status);

    // Since this is not in a critical section, we might have rounded to oldest between
    // calling getAllDurable and setReadSnapshot.  We need to get the actual read timestamp we
    // used.
    auto readTimestamp = _getTransactionReadTimestamp();
    txnOpen.done();
    return readTimestamp;
}

void WiredTigerRecoveryUnit::_beginTransactionAtLastAppliedTimestamp() {
    if (_readAtTimestamp.isNull()) {
        // When there is not a lastApplied timestamp available, read without a timestamp. Do not
        // round up the read timestamp to the oldest timestamp.

        // There is a race that allows new transactions to start between the time we check for a
        // read timestamp and start our transaction, which can temporarily violate the contract of
        // kLastApplied. That is, writes will be visible that occur after the lastApplied time. This
        // is only possible for readers that start immediately after an initial sync that did not
        // replicate any oplog entries. Future transactions will start reading at a timestamp once
        // timestamped writes have been made.
        WiredTigerBeginTxnBlock txnOpen(_session,
                                        _prepareConflictBehavior,
                                        _optionsUsedToOpenSnapshot.roundUpPreparedTimestamps,
                                        RoundUpReadTimestamp::kNoRoundError,
                                        _untimestampedWriteAssertionLevel,
                                        /*claimPreparedId=*/boost::none,
                                        operationTimeoutArg(_operationTimeout));
        LOGV2_DEBUG(4847500, 2, "no read timestamp available for kLastApplied");
        txnOpen.done();
        return;
    }

    WiredTigerBeginTxnBlock txnOpen(_session,
                                    _prepareConflictBehavior,
                                    _optionsUsedToOpenSnapshot.roundUpPreparedTimestamps,
                                    RoundUpReadTimestamp::kRound,
                                    _untimestampedWriteAssertionLevel,
                                    /*claimPreparedId=*/boost::none,
                                    operationTimeoutArg(_operationTimeout));
    auto status = txnOpen.setReadSnapshot(_readAtTimestamp);
    fassert(4847501, status);

    // We might have rounded to oldest between calling setTimestampReadSource and setReadSnapshot.
    // We need to get the actual read timestamp we used.
    auto actualTimestamp = _getTransactionReadTimestamp();
    txnOpen.done();
    _readAtTimestamp = actualTimestamp;
}

Timestamp WiredTigerRecoveryUnit::_beginTransactionAtNoOverlapTimestamp() {
    auto lastApplied = _connection->snapshotManager().getLastApplied();
    Timestamp allDurable = Timestamp(_connection->getKVEngine()->getAllDurableTimestamp());

    // When using timestamps for reads and writes, it's important that readers and writers don't
    // overlap with the timestamps they use. In other words, at any point in the system there should
    // be a timestamp T such that writers only commit at times greater than T and readers only read
    // at, or earlier than T. This time T is called the no-overlap point. Using the `kNoOverlap`
    // ReadSource will compute the most recent known time that is safe to read at.

    // The no-overlap point is computed as the minimum of the storage engine's all_durable time
    // and replication's last applied time. On primaries, the last applied time is updated as
    // transactions commit, which is not necessarily in the order they appear in the oplog. Thus
    // the all_durable time is an appropriate value to read at.

    // On secondaries, however, the all_durable time, as computed by the storage engine, can
    // advance before oplog application completes a batch. This is because the all_durable time
    // is only computed correctly if the storage engine is informed of commit timestamps in
    // increasing order. Because oplog application processes a batch of oplog entries out of order,
    // the timestamping requirement is not satisfied. Secondaries, however, only update the last
    // applied time after a batch completes. Thus last applied is a valid no-overlap point on
    // secondaries.

    // By taking the minimum of the two values, storage can compute a legal time to read at without
    // knowledge of the replication state. The no-overlap point is the minimum of the all_durable
    // time, which represents the point where no transactions will commit any earlier, and
    // lastApplied, which represents the highest optime a node has applied, a point no readers
    // should read afterward.
    Timestamp readTimestamp = (lastApplied) ? std::min(*lastApplied, allDurable) : allDurable;

    if (readTimestamp.isNull()) {
        // When there is not an all_durable or lastApplied timestamp available, read without a
        // timestamp. Do not round up the read timestamp to the oldest timestamp.

        // There is a race that allows new transactions to start between the time we check for a
        // read timestamp and start our transaction, which can temporarily violate the contract of
        // kNoOverlap. That is, writes will be visible that occur after the all_durable time. This
        // is only possible for readers that start immediately after an initial sync that did not
        // replicate any oplog entries. Future transactions will start reading at a timestamp once
        // timestamped writes have been made.
        WiredTigerBeginTxnBlock txnOpen(_session,
                                        _prepareConflictBehavior,
                                        _optionsUsedToOpenSnapshot.roundUpPreparedTimestamps,
                                        RoundUpReadTimestamp::kNoRoundError,
                                        _untimestampedWriteAssertionLevel,
                                        /*claimPreparedId=*/boost::none,
                                        operationTimeoutArg(_operationTimeout));
        LOGV2_DEBUG(4452900, 1, "no read timestamp available for kNoOverlap");
        txnOpen.done();
        return readTimestamp;
    }

    WiredTigerBeginTxnBlock txnOpen(_session,
                                    _prepareConflictBehavior,
                                    _optionsUsedToOpenSnapshot.roundUpPreparedTimestamps,
                                    RoundUpReadTimestamp::kRound,
                                    _untimestampedWriteAssertionLevel,
                                    /*claimPreparedId=*/boost::none,
                                    operationTimeoutArg(_operationTimeout));
    auto status = txnOpen.setReadSnapshot(readTimestamp);
    fassert(51066, status);

    // We might have rounded to oldest between calling getAllDurable and setReadSnapshot. We
    // need to get the actual read timestamp we used.
    readTimestamp = _getTransactionReadTimestamp();
    txnOpen.done();
    return readTimestamp;
}

Timestamp WiredTigerRecoveryUnit::_getTransactionReadTimestamp() {
    char buf[(2 * 8 /*bytes in hex*/) + 1 /*nul terminator*/];
    auto wtStatus = _session->query_timestamp(buf, "get=read");
    invariantWTOK(wtStatus, *_session);
    uint64_t read_timestamp;
    fassert(50949, NumberParser().base(16)(buf, &read_timestamp));
    return Timestamp(read_timestamp);
}

void WiredTigerRecoveryUnit::_updateMultiTimestampConstraint(Timestamp timestamp) {
    auto& timestampOrder = _multiTimestampConstraintTracker.timestampOrder;
    if (!timestampOrder.empty() && timestampOrder.top() == timestamp) {
        // We're still on the same timestamp.
        return;
    }

    timestampOrder.push(timestamp);
}

Status WiredTigerRecoveryUnit::setTimestamp(Timestamp timestamp) {
    _ensureSession();
    LOGV2_DEBUG(22415,
                3,
                "WT set timestamp of future write operations to {timestamp}",
                "timestamp"_attr = timestamp);
    invariant(_inUnitOfWork(), toString(_getState()));
    invariant(_prepareTimestamp.isNull());
    invariant(_commitTimestamp.isNull(),
              str::stream() << "Commit timestamp set to " << _commitTimestamp.toString()
                            << " and trying to set WUOW timestamp to " << timestamp.toString());
    invariant(_readAtTimestamp.isNull() || timestamp >= _readAtTimestamp,
              str::stream() << "future commit timestamp " << timestamp.toString()
                            << " cannot be older than read timestamp "
                            << _readAtTimestamp.toString());
    invariant(!_schemaEpoch,
              str::stream() << "Schema epoch is set to " << *_schemaEpoch
                            << " and trying to set the transaction timestamp to "
                            << timestamp.toString());

    _updateMultiTimestampConstraint(timestamp);
    _lastTimestampSet = timestamp;

    if (TestingProctor::instance().isEnabled()) {
        handleWriteContextForDebugging(*this, timestamp);
    }

    // Starts the WT transaction associated with this session.
    getSession();

    if (MONGO_unlikely(doUntimestampedWritesForIdempotencyTests.shouldFail())) {
        _isTimestamped = true;
        return Status::OK();
    }

    auto rc = _session->timestamp_transaction_uint(WT_TS_TXN_TYPE_COMMIT, timestamp.asULL());
    if (rc == 0) {
        _isTimestamped = true;
    }
    return wtRCToStatus(rc, *_session, "timestamp_transaction");
}

boost::optional<Timestamp> WiredTigerRecoveryUnit::getTimestamp() const {
    return _lastTimestampSet;
}

void WiredTigerRecoveryUnit::setCommitTimestamp(Timestamp timestamp) {
    // This can be called either outside of a WriteUnitOfWork or in a prepared transaction after
    // setPrepareTimestamp() is called. Prepared transactions ensure the correct timestamping
    // semantics and the set-once commitTimestamp behavior is exactly what prepared transactions
    // want.
    invariant(!_inUnitOfWork() || !_prepareTimestamp.isNull(),
              str::stream() << "Current state: " << toString(_getState())
                            << ". Invalid internal state while setting commit timestamp to: "
                            << timestamp.toString() << ". prepareTimestamp is currently set to: "
                            << _prepareTimestamp.toString());
    invariant(_commitTimestamp.isNull(),
              str::stream() << "Commit timestamp set to " << _commitTimestamp.toString()
                            << " and trying to set it to " << timestamp.toString());
    invariant(!_lastTimestampSet,
              str::stream() << "Last timestamp set is " << _lastTimestampSet->toString()
                            << " and trying to set commit timestamp to " << timestamp.toString());
    invariant(!_isTimestamped);
    invariant(!_schemaEpoch,
              str::stream() << "Schema epoch is set to " << *_schemaEpoch
                            << " and trying to set the commit timestamp to "
                            << timestamp.toString());

    _commitTimestamp = timestamp;
}

Timestamp WiredTigerRecoveryUnit::getCommitTimestamp() const {
    return _commitTimestamp;
}

void WiredTigerRecoveryUnit::setSchemaEpoch(uint64_t schemaEpoch) {
    invariant(schemaEpoch > KVEngine::kInitialSchemaEpoch);
    invariant(_inUnitOfWork(), toString(_getState()));
    invariant(!_schemaEpoch.has_value(),
              str::stream() << "Schema epoch already set to " << *_schemaEpoch
                            << " and trying to set it to " << schemaEpoch);
    invariant(_commitTimestamp.isNull(),
              str::stream() << "Commit timestamp is " << _commitTimestamp.toString()
                            << " and trying to set schema epoch to " << schemaEpoch);
    invariant(!_lastTimestampSet,
              str::stream() << "Last timestamp set is " << _lastTimestampSet->toString()
                            << " and trying to set schema epoch to " << schemaEpoch);
    _schemaEpoch = schemaEpoch;
}

boost::optional<Timestamp> WiredTigerRecoveryUnit::_determineCommitTimestamp() const {
    // Since we cannot have both a _lastTimestampSet and a _commitTimestamp, we set the
    // commit time as whichever is non-empty. If both are empty, then _lastTimestampSet will
    // be boost::none and we'll set the commit time to that.
    return _commitTimestamp.isNull() ? _lastTimestampSet : _commitTimestamp;
}

void WiredTigerRecoveryUnit::setDurableTimestamp(Timestamp timestamp) {
    invariant(
        _durableTimestamp.isNull(),
        str::stream() << "Trying to reset durable timestamp when it was already set. wasSetTo: "
                      << _durableTimestamp.toString() << " setTo: " << timestamp.toString());

    _durableTimestamp = timestamp;
}

Timestamp WiredTigerRecoveryUnit::getDurableTimestamp() const {
    return _durableTimestamp;
}

void WiredTigerRecoveryUnit::clearCommitTimestamp() {
    invariant(!_inUnitOfWork(), toString(_getState()));
    invariant(!_commitTimestamp.isNull());
    invariant(!_lastTimestampSet,
              str::stream() << "Last timestamp set is " << _lastTimestampSet->toString()
                            << " and trying to clear commit timestamp.");
    invariant(!_isTimestamped);

    _commitTimestamp = Timestamp();
}

void WiredTigerRecoveryUnit::setRollbackTimestamp(Timestamp timestamp) {
    invariant(_inUnitOfWork(), toString(_getState()));
    invariant(!_prepareTimestamp.isNull(),
              str::stream() << "Trying to set rollback timestamp to " << timestamp.toString()
                            << " without a prepare timestamp set");
    invariant(timestamp >= _prepareTimestamp,
              str::stream() << "Trying to set rollback timestamp to " << timestamp.toString()
                            << " which is older than the prepare timestamp of "
                            << _prepareTimestamp.toString());
    invariant(_rollbackTimestamp.isNull(),
              str::stream() << "Trying to set rollback timestamp to " << timestamp.toString()
                            << ". It's already set to " << _rollbackTimestamp.toString());
    _rollbackTimestamp = timestamp;
}

Timestamp WiredTigerRecoveryUnit::getRollbackTimestamp() const {
    invariant(_inUnitOfWork(), toString(_getState()));
    invariant(!_rollbackTimestamp.isNull());
    invariant(!_prepareTimestamp.isNull(),
              str::stream() << "Trying to get rollback timestamp of "
                            << _rollbackTimestamp.toString()
                            << " without setting the prepare timestamp.");
    invariant(_rollbackTimestamp >= _prepareTimestamp,
              str::stream() << "Trying to get rollback timestamp of "
                            << _rollbackTimestamp.toString()
                            << " which is older than the prepare timestamp of "
                            << _prepareTimestamp.toString());
    return _rollbackTimestamp;
}

void WiredTigerRecoveryUnit::setPrepareTimestamp(Timestamp timestamp) {
    invariant(_inUnitOfWork(), toString(_getState()));
    invariant(_prepareTimestamp.isNull(),
              str::stream() << "Trying to set prepare timestamp to " << timestamp.toString()
                            << ". It's already set to " << _prepareTimestamp.toString());
    invariant(_commitTimestamp.isNull(),
              str::stream() << "Commit timestamp is " << _commitTimestamp.toString()
                            << " and trying to set prepare timestamp to " << timestamp.toString());
    invariant(!_lastTimestampSet,
              str::stream() << "Last timestamp set is " << _lastTimestampSet->toString()
                            << " and trying to set prepare timestamp to " << timestamp.toString());

    _prepareTimestamp = timestamp;
}

Timestamp WiredTigerRecoveryUnit::getPrepareTimestamp() const {
    invariant(_inUnitOfWork(), toString(_getState()));
    invariant(!_prepareTimestamp.isNull());
    invariant(_commitTimestamp.isNull(),
              str::stream() << "Commit timestamp is " << _commitTimestamp.toString()
                            << " and trying to get prepare timestamp of "
                            << _prepareTimestamp.toString());
    invariant(!_lastTimestampSet,
              str::stream() << "Last timestamp set is " << _lastTimestampSet->toString()
                            << " and trying to get prepare timestamp of "
                            << _prepareTimestamp.toString());

    return _prepareTimestamp;
}

void WiredTigerRecoveryUnit::setPreparedId(uint64_t preparedId) {
    // This is either called during a live transaction right before preparing it, in which case a
    // prepare timestamp must be set OR during prepared transaction recovery when there will not yet
    // be an active unit of work so the prepare timestamp will not be set.
    invariant((_inUnitOfWork() && !_prepareTimestamp.isNull()) ||
                  (!_inUnitOfWork() && _prepareTimestamp.isNull()),
              str::stream() << "Trying to set prepared id to " << preparedId
                            << " incorrectly based on the current state: "
                            << toString(_getState()));
    invariant(!_preparedId.has_value(),
              str::stream() << "Trying to set prepared id to " << preparedId
                            << ". It's already set to " << _preparedId.value());
    invariant(_commitTimestamp.isNull(),
              str::stream() << "Commit timestamp is " << _commitTimestamp.toString()
                            << " and trying to set prepared id of " << preparedId);
    invariant(!_lastTimestampSet,
              str::stream() << "Last timestamp set is " << _lastTimestampSet->toString()
                            << " and trying to get prepared id of " << preparedId);
    _preparedId = preparedId;
}

boost::optional<uint64_t> WiredTigerRecoveryUnit::getPreparedId() const {
    invariant(_inUnitOfWork(), toString(_getState()));
    invariant(_preparedId.has_value());
    invariant(!_prepareTimestamp.isNull(),
              str::stream() << "Trying to get prepared id of " << _preparedId.value()
                            << " without setting the prepare timestamp.");
    invariant(_commitTimestamp.isNull(),
              str::stream() << "Commit timestamp is " << _commitTimestamp.toString()
                            << " and trying to get prepare id of " << _preparedId.value());
    invariant(!_lastTimestampSet,
              str::stream() << "Last timestamp set is " << _lastTimestampSet->toString()
                            << " and trying to get prepared id " << _preparedId.value());
    return _preparedId;
}

void WiredTigerRecoveryUnit::setPrepareConflictBehavior(PrepareConflictBehavior behavior) {
    // If there is an open storage transaction, it is not valid to try to change the behavior of
    // ignoring prepare conflicts, since that behavior is applied when the transaction is opened.
    invariant(
        !_isActive(),
        str::stream() << "Current state: " << toString(_getState())
                      << ". Invalid internal state while setting prepare conflict behavior to: "
                      << static_cast<int>(behavior));

    _prepareConflictBehavior = behavior;
}

PrepareConflictBehavior WiredTigerRecoveryUnit::getPrepareConflictBehavior() const {
    return _prepareConflictBehavior;
}

uint64_t WiredTigerRecoveryUnit::getPrepareCommitOrAbortCount() const {
    return _connection->getPrepareCommitOrAbortCount();
}

void WiredTigerRecoveryUnit::waitForPrepareConflictResolution(Interruptible& interruptible,
                                                              uint64_t generation) {
    invariant(!_isActive());
    if (!getBlockingAllowed()) {
        throwWriteConflictException(
            "Cannot wait for prepare-conflict resolution when blocking is disallowed");
    }
    _connection->waitUntilPreparedUnitOfWorkCommitsOrAborts(interruptible, generation);
}

void WiredTigerRecoveryUnit::setTimestampReadSource(ReadSource readSource,
                                                    boost::optional<Timestamp> provided) {
    tassert(5863604, "Cannot change ReadSource as it is pinned.", !isReadSourcePinned());

    LOGV2_DEBUG(22416,
                3,
                "setting timestamp read source",
                "readSource"_attr = toString(readSource),
                "provided"_attr = ((provided) ? provided->toString() : "none"));
    invariant(!_isActive() || _timestampReadSource == readSource,
              str::stream() << "Current state: " << toString(_getState())
                            << ". Invalid internal state while setting timestamp read source: "
                            << toString(readSource) << ", provided timestamp: "
                            << (provided ? provided->toString() : "none"));
    invariant(!provided == (readSource != ReadSource::kProvided));
    invariant(!(provided && provided->isNull()));

    _timestampReadSource = readSource;
    if (readSource == kLastApplied) {
        // The lastApplied timestamp is not always available if the system has not accepted writes.
        if (auto lastApplied = _connection->snapshotManager().getLastApplied()) {
            _readAtTimestamp = *lastApplied;
        } else {
            _readAtTimestamp = Timestamp();
        }
    } else {
        _readAtTimestamp = (provided) ? *provided : Timestamp();
    }
}

RecoveryUnit::ReadSource WiredTigerRecoveryUnit::getTimestampReadSource() const {
    return _timestampReadSource;
}

void WiredTigerRecoveryUnit::pinReadSource() {
    LOGV2_DEBUG(5863602, 3, "Pinning read source on WT recovery unit");
    _readSourcePinned = true;
}

void WiredTigerRecoveryUnit::unpinReadSource() {
    LOGV2_DEBUG(5863603, 3, "Unpinning WT recovery unit read source");
    _readSourcePinned = false;
}

bool WiredTigerRecoveryUnit::isReadSourcePinned() const {
    return _readSourcePinned;
}

void WiredTigerRecoveryUnit::_setIsolation(Isolation isolation) {
    if (!_session) {
        return;
    }
    WiredTigerConnection::BlockShutdown blockShutdown(_connection);
    if (!_connection->isShuttingDown()) {
        _session->reconfigure(getIsolationConfig(isolation));
    }
}

void WiredTigerRecoveryUnit::beginIdle() {
    // Close all cursors, we don't want to keep any old cached cursors around.
    if (_session) {
        _session->closeAllCursors("");
    }
}

std::unique_ptr<StorageStats> WiredTigerRecoveryUnit::computeOperationStatisticsSinceLastCall() {
    if (!_session)
        return nullptr;

    // We compute operation statistics as the difference between the current session statistics and
    // the session statistics of the last time the method was called, which should correspond to the
    // end of one operation.
    WiredTigerStats currentSessionStats{*_session};

    auto operationStats =
        std::make_unique<WiredTigerStats>(currentSessionStats - _sessionStatsAfterLastOperation);

    _sessionStatsAfterLastOperation = std::move(currentSessionStats);

    return operationStats;
}

void WiredTigerRecoveryUnit::setOperationContext(OperationContext* opCtx) {
    if (_opCtx && _session) {
        _session->detachOperationContext();
    }
    RecoveryUnit::setOperationContext(opCtx);
    if (_opCtx && _session) {
        _session->attachOperationContext(*opCtx);
    }
}

void WiredTigerRecoveryUnit::onCreateTable(const char* uri, StepdownState state) {
    // Two timestamping modes:
    //   1. _commitTimestamp (one timestamp for the whole transaction, set before it begins, e.g.
    //      oplog application).
    //   2. _lastTimestampSet (advances per write on primaries).
    // Null if neither is set yet; _commit() fills it with the transaction's commit timestamp,
    // matching what the table's untimestamped catalog writes are assigned.
    Timestamp ts =
        !_commitTimestamp.isNull() ? _commitTimestamp : _lastTimestampSet.value_or(Timestamp());
    _createdTables.push_back({uri, ts, state});
}

void WiredTigerRecoveryUnit::optOutOfCacheEviction() {
    // Save the flag because if there is currently no session, the next session that is opened will
    // set it.
    _ignoreCacheSize = true;
    WiredTigerConnection::BlockShutdown blockShutdown(_connection);
    if (_session && !_connection->isShuttingDown()) {
        _session->modifyConfiguration("ignore_cache_size=true", "ignore_cache_size=false");
    }
}

void WiredTigerRecoveryUnit::setOperationTimeout(Milliseconds timeout) {
    invariant(!_isActive());
    _operationTimeout = timeout;
}

size_t WiredTigerRecoveryUnit::getCacheDirtyBytes() {
    auto session = getSessionNoTxn();
    auto result = WiredTigerUtil::getStatisticsValue(
        *session, "statistics:session", "statistics=(fast)", WT_STAT_SESSION_TXN_BYTES_DIRTY);
    return result.isOK() ? result.getValue() : 0;
}

WiredTigerCursor::Params getWiredTigerCursorParams(WiredTigerRecoveryUnit& wtRu,
                                                   uint64_t tableID,
                                                   bool allowOverwrite,
                                                   bool random) {
    WiredTigerCursor::Params cursorParams;
    cursorParams.tableID = tableID;
    cursorParams.readOnce = wtRu.getReadOnce();
    cursorParams.allowOverwrite = allowOverwrite;
    cursorParams.random = random;
    cursorParams.sizeStats = wtRu.getSizeStatsCursor();
    return cursorParams;
}

}  // namespace mongo
