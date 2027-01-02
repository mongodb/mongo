// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#include "mongo/db/repl/initial_sync/initial_syncer.h"

#include "mongo/base/error_codes.h"
#include "mongo/base/status.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/timestamp.h"
#include "mongo/client/fetcher.h"
#include "mongo/client/read_preference.h"
#include "mongo/client/remote_command_retry_scheduler.h"
#include "mongo/db/client.h"
#include "mongo/db/feature_compatibility_version_parser.h"
#include "mongo/db/index_builds/index_builds_coordinator.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/repl/initial_sync/all_database_cloner.h"
#include "mongo/db/repl/initial_sync/collection_cloner.h"
#include "mongo/db/repl/initial_sync/database_cloner.h"
#include "mongo/db/repl/initial_sync/fast_count_initial_sync_aggregator.h"
#include "mongo/db/repl/initial_sync/initial_sync_base_cloner.h"
#include "mongo/db/repl/initial_sync/initial_sync_state.h"
#include "mongo/db/repl/initial_sync/initial_syncer_common_stats.h"
#include "mongo/db/repl/initial_sync/initial_syncer_factory.h"
#include "mongo/db/repl/intent_registry.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/repl/oplog_applier_batcher.h"
#include "mongo/db/repl/oplog_buffer.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/oplog_fetcher.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/read_concern_args.h"
#include "mongo/db/repl/repl_server_parameters_gen.h"
#include "mongo/db/repl/repl_settings.h"
#include "mongo/db/repl/replication_consistency_markers.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/repl/replication_process.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/repl/sync_source_selector.h"
#include "mongo/db/repl/transaction_oplog_application.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_enabled.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_init.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_manager.h"
#include "mongo/db/replicated_fast_count/size_count_timestamp_store_oplog.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/db/server_options.h"
#include "mongo/db/service_context.h"
#include "mongo/db/session/session_txn_record_gen.h"
#include "mongo/db/shard_role/lock_manager/d_concurrency.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/shard_role/transaction_resources.h"
#include "mongo/db/storage/ident.h"
#include "mongo/db/storage/kv/kv_engine.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/executor/remote_command_request.h"
#include "mongo/executor/task_executor.h"
#include "mongo/idl/idl_parser.h"
#include "mongo/logv2/log.h"
#include "mongo/platform/compiler.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/future.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/str.h"
#include "mongo/util/time_support.h"
#include "mongo/util/timer.h"
#include "mongo/util/version/releases.h"

#include <algorithm>
#include <functional>
#include <memory>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include <boost/move/utility_core.hpp>
#include <boost/none.hpp>
#include <boost/optional/optional.hpp>
#include <boost/smart_ptr.hpp>
// IWYU pragma: no_include "cxxabi.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kReplicationInitialSync


namespace mongo {
namespace repl {
using namespace std::literals::string_view_literals;

// Failpoint which causes the initial sync function to hang after getting the oldest active
// transaction timestamp from the sync source.
MONGO_FAIL_POINT_DEFINE(initialSyncHangAfterGettingBeginFetchingTimestamp);

// Failpoint which causes the initial sync function to hang before creating shared data and
// splitting control flow between the oplog fetcher and the cloners.
MONGO_FAIL_POINT_DEFINE(initialSyncHangBeforeSplittingControlFlow);

// Failpoint which causes the initial sync function to hang before copying databases.
MONGO_FAIL_POINT_DEFINE(initialSyncHangBeforeCopyingDatabases);

// Failpoint which causes the initial sync function to hang before finishing.
MONGO_FAIL_POINT_DEFINE(initialSyncHangBeforeFinish);

// Failpoint which causes the initial sync function to hang before creating the oplog.
MONGO_FAIL_POINT_DEFINE(initialSyncHangBeforeCreatingOplog);

// Failpoint which stops the applier.
MONGO_FAIL_POINT_DEFINE(rsSyncApplyStop);

// Failpoint which causes the initial sync function to hang after cloning all databases.
MONGO_FAIL_POINT_DEFINE(initialSyncHangAfterDataCloning);

// Failpoint which skips clearing _initialSyncState after a successful initial sync attempt.
MONGO_FAIL_POINT_DEFINE(skipClearInitialSyncState);

// Failpoint which causes the initial sync function to fail and hang before starting a new attempt.
MONGO_FAIL_POINT_DEFINE(failAndHangInitialSync);

// Failpoint which fails initial sync before it applies the next batch of oplog entries.
MONGO_FAIL_POINT_DEFINE(failInitialSyncBeforeApplyingBatch);

// Failpoint which fasserts if applying a batch fails.
MONGO_FAIL_POINT_DEFINE(initialSyncFassertIfApplyingBatchFails);

// Failpoint which causes the initial sync function to hang before stopping the oplog fetcher.
MONGO_FAIL_POINT_DEFINE(initialSyncHangBeforeCompletingOplogFetching);

// Failpoint which causes the initial sync function to hang before choosing a sync source.
MONGO_FAIL_POINT_DEFINE(initialSyncHangBeforeChoosingSyncSource);

// Failpoint which causes the initial sync function to hang after finishing.
MONGO_FAIL_POINT_DEFINE(initialSyncHangAfterFinish);

// Failpoint which causes the initial sync function to hang after resetting the in-memory FCV.
MONGO_FAIL_POINT_DEFINE(initialSyncHangAfterResettingFCV);

// Failpoint which caused the initial sync function to hang after getting the begin applying
// timestamp.
MONGO_FAIL_POINT_DEFINE(initialSyncHangAfterGettingBeginApplyingTimestamp);

// Failpoints for synchronization, shared with cloners.
extern FailPoint initialSyncFuzzerSynchronizationPoint1;
extern FailPoint initialSyncFuzzerSynchronizationPoint2;

namespace {
using namespace executor;
using CallbackArgs = executor::TaskExecutor::CallbackArgs;
using Event = executor::TaskExecutor::EventHandle;
using Handle = executor::TaskExecutor::CallbackHandle;
using QueryResponseStatus = StatusWith<Fetcher::QueryResponse>;
using UniqueLock = std::unique_lock<std::mutex>;
using LockGuard = std::lock_guard<std::mutex>;

// Used to reset the oldest timestamp during initial sync to a non-null timestamp.
const Timestamp kTimestampOne(0, 1);

ServiceContext::UniqueOperationContext makeOpCtx() {
    return cc().makeOperationContext();
}

StatusWith<OpTimeAndWallTime> parseOpTimeAndWallTime(const QueryResponseStatus& fetchResult) {
    if (!fetchResult.isOK()) {
        return fetchResult.getStatus();
    }
    const auto docs = fetchResult.getValue().documents;
    const auto hasDoc = docs.begin() != docs.end();
    if (!hasDoc) {
        return StatusWith<OpTimeAndWallTime>{ErrorCodes::NoMatchingDocument,
                                             "no oplog entry found"};
    }

    return OpTimeAndWallTime::parseOpTimeAndWallTimeFromOplogEntry(docs.front());
}

void pauseAtInitialSyncFuzzerSyncronizationPoints(std::string msg) {
    // Set and unset by the InitialSyncTest fixture to cause initial sync to pause so that the
    // Initial Sync Fuzzer can run commands on the sync source.
    if (MONGO_unlikely(initialSyncFuzzerSynchronizationPoint1.shouldFail())) {
        LOGV2(21158,
              "initialSyncFuzzerSynchronizationPoint1 fail point enabled",
              "failpointMessage"_attr = msg);
        initialSyncFuzzerSynchronizationPoint1.pauseWhileSet();
    }

    if (MONGO_unlikely(initialSyncFuzzerSynchronizationPoint2.shouldFail())) {
        LOGV2(21160, "initialSyncFuzzerSynchronizationPoint2 fail point enabled");
        initialSyncFuzzerSynchronizationPoint2.pauseWhileSet();
    }
}

/**
 * Returns whether 'entry' is a new-primary no-op that contradicts membership in 'group': one after
 * the group's founding that announces a different group, or none.
 */
bool contradictsRecordIdsGroup(const OplogEntry& entry, const RecordIdsGroupMembership& group) {
    return entry.isNewPrimaryNoop() && entry.getTimestamp() > group.foundingOpTime.getTimestamp() &&
        entry.getNewPrimaryRecordIdsGroup() != group;
}

/**
 * Returns the membership in the sync source's 'local.replset.recordIdsGroupId' find 'response', or
 * none if it found no document. A document that does not parse is logged and also returns none,
 * so the sync treats that source as groupless.
 */
boost::optional<RecordIdsGroupMembership> parseSourceRecordIdsGroup(
    const Fetcher::QueryResponse& response) {
    if (response.documents.empty()) {
        return boost::none;
    }
    const auto& doc = response.documents.front();
    try {
        auto parsed = RecordIdsGroupIdDocument::parse(doc, IDLParserContext("recordIdsGroupId"));
        return RecordIdsGroupMembership{parsed.getGroupId(), parsed.getFoundingOpTime()};
    } catch (const DBException& e) {
        LOGV2_WARNING(13823100,
                      "Treating the sync source as groupless because its recordIdsGroupId "
                      "document does not parse",
                      "document"_attr = doc,
                      "error"_attr = e);
        return boost::none;
    }
}

}  // namespace

ServiceContext::ConstructorActionRegisterer initialSyncerRegisterer(
    "InitialSyncerRegisterer",
    {"InitialSyncerFactoryRegisterer"} /* dependency list */,
    [](ServiceContext* service) {
        InitialSyncerFactory::get(service)->registerInitialSyncer(
            "logical",
            [](InitialSyncerInterface::Options opts,
               std::unique_ptr<DataReplicatorExternalState> dataReplicatorExternalState,
               ThreadPool* workerPool,
               StorageInterface* storage,
               ReplicationProcess* replicationProcess,
               const InitialSyncerInterface::OnCompletionFn& onCompletion) {
                return std::make_shared<InitialSyncer>(opts,
                                                       std::move(dataReplicatorExternalState),
                                                       workerPool,
                                                       storage,
                                                       replicationProcess,
                                                       onCompletion);
            });
    });

InitialSyncer::InitialSyncer(
    InitialSyncerInterface::Options opts,
    std::unique_ptr<DataReplicatorExternalState> dataReplicatorExternalState,
    ThreadPool* workerPool,
    StorageInterface* storage,
    ReplicationProcess* replicationProcess,
    const OnCompletionFn& onCompletion)
    : _fetchCount(0),
      _opts(opts),
      _dataReplicatorExternalState(std::move(dataReplicatorExternalState)),
      _exec(_dataReplicatorExternalState->getSharedTaskExecutor()),
      _clonerExec(_exec),
      _workerPool(workerPool),
      _storage(storage),
      _replicationProcess(replicationProcess),
      _onCompletion(onCompletion),
      _createClientFn([] {
          return std::make_unique<DBClientConnection>(DBClientConnectionOptions{
              .autoReconnect = true,
              .connectionPurpose = ConnectionPurpose::kReplication,
              .disableCompression = disableReplicationNetworkCompression});
      }),
      _createOplogFetcherFn(CreateOplogFetcherFn::get()),
      _currentPhase(Phase::kNotStarted) {
    uassert(ErrorCodes::BadValue, "task executor cannot be null", _exec);
    uassert(ErrorCodes::BadValue, "invalid storage interface", _storage);
    uassert(ErrorCodes::BadValue, "invalid replication process", _replicationProcess);
    uassert(ErrorCodes::BadValue, "invalid getMyLastOptime function", _opts.getMyLastOptime);
    uassert(ErrorCodes::BadValue, "invalid setMyLastOptime function", _opts.setMyLastOptime);
    uassert(ErrorCodes::BadValue, "invalid resetOptimes function", _opts.resetOptimes);
    uassert(ErrorCodes::BadValue, "invalid sync source selector", _opts.syncSourceSelector);
    uassert(ErrorCodes::BadValue, "callback function cannot be null", _onCompletion);
}

InitialSyncer::~InitialSyncer() {
    try {
        shutdown().transitional_ignore();
        join();
    } catch (...) {
        reportFailedDestructor(MONGO_SOURCE_LOCATION());
    }
}

bool InitialSyncer::isActive() const {
    std::lock_guard<std::mutex> lock(_mutex);
    return _isActive(lock);
}

bool InitialSyncer::_isActive(WithLock lk) const {
    return State::kRunning == _state || State::kShuttingDown == _state;
}

std::string InitialSyncer::getInitialSyncMethod() const {
    return "logical";
}

Status InitialSyncer::startup(OperationContext* opCtx,
                              std::uint32_t initialSyncMaxAttempts) noexcept {
    invariant(opCtx);
    invariant(initialSyncMaxAttempts >= 1U);

    std::lock_guard<std::mutex> lock(_mutex);
    switch (_state) {
        case State::kPreStart:
            _state = State::kRunning;
            break;
        case State::kRunning:
            return Status(ErrorCodes::IllegalOperation, "initial syncer already started");
        case State::kShuttingDown:
            return Status(ErrorCodes::ShutdownInProgress, "initial syncer shutting down");
        case State::kComplete:
            return Status(ErrorCodes::ShutdownInProgress, "initial syncer completed");
    }

    _setUp(lock, opCtx, initialSyncMaxAttempts);

    // Start first initial sync attempt.
    std::uint32_t initialSyncAttempt = 0;
    _attemptExec = std::make_unique<executor::ScopedTaskExecutor>(
        _exec, Status(ErrorCodes::CallbackCanceled, "Initial Sync Attempt Canceled"));
    _clonerAttemptExec = std::make_unique<executor::ScopedTaskExecutor>(
        _clonerExec, Status(ErrorCodes::CallbackCanceled, "Initial Sync Attempt Canceled"));
    auto status = _scheduleWorkAndSaveHandle(
        lock,
        [=, this](const executor::TaskExecutor::CallbackArgs& args) {
            _startInitialSyncAttemptCallback(args, initialSyncAttempt, initialSyncMaxAttempts);
        },
        &_startInitialSyncAttemptHandle,
        str::stream() << "_startInitialSyncAttemptCallback-" << initialSyncAttempt);

    if (!status.isOK()) {
        _state = State::kComplete;
        return status;
    }

    return Status::OK();
}

Status InitialSyncer::shutdown() {
    std::lock_guard<std::mutex> lock(_mutex);
    switch (_state) {
        case State::kPreStart:
            // Transition directly from PreStart to Complete if not started yet.
            _state = State::kComplete;
            return Status::OK();
        case State::kRunning:
            _state = State::kShuttingDown;
            break;
        case State::kShuttingDown:
        case State::kComplete:
            // Nothing to do if we are already in ShuttingDown or Complete state.
            return Status::OK();
    }

    _cancelRemainingWork(lock);

    return Status::OK();
}

void InitialSyncer::cancelCurrentAttempt() {
    std::lock_guard lk(_mutex);
    if (_isActive(lk)) {
        LOGV2_DEBUG(4427201,
                    1,
                    "Cancelling the current initial sync attempt.",
                    "currentAttempt"_attr = _stats.failedInitialSyncAttempts + 1);
        _cancelRemainingWork(lk);
    } else {
        LOGV2_DEBUG(4427202,
                    1,
                    "There is no initial sync attempt to cancel because the initial syncer is not "
                    "currently active.");
    }
}

void InitialSyncer::_cancelRemainingWork(WithLock lk) {
    _cancelHandle(lk, _startInitialSyncAttemptHandle);
    _cancelHandle(lk, _chooseSyncSourceHandle);
    _cancelHandle(lk, _getBaseRollbackIdHandle);
    _cancelHandle(lk, _getLastRollbackIdHandle);
    _cancelHandle(lk, _cleanShutdownCheckHandle);
    _cancelHandle(lk, _getNextApplierBatchHandle);

    _shutdownComponent(lk, _oplogFetcher);
    if (_sharedData) {
        // We actually hold the required lock, but the lock object itself is not passed through.
        _clearRetriableError(WithLock::withoutLock());
        std::lock_guard<InitialSyncSharedData> lock(*_sharedData);
        _sharedData->setStatusIfOK(
            lock, Status{ErrorCodes::CallbackCanceled, "Initial sync attempt canceled"});
    }
    if (_client) {
        _client->shutdownAndDisallowReconnect();
    }
    _shutdownComponent(lk, _applier);
    _shutdownComponent(lk, _fCVFetcher);
    _shutdownComponent(lk, _recordIdsGroupIdFetcher);
    _shutdownComponent(lk, _lastOplogEntryFetcher);
    _shutdownComponent(lk, _beginFetchingOpTimeFetcher);
    _shutdownComponent(lk, _oldestOplogEntryFetcher);
    _shutdownComponent(lk, _fastCountTimestampStoreFetcher);
    _shutdownComponent(lk, _fastCountOldestOplogEntryFetcher);
    (*_attemptExec)->shutdown();
    (*_clonerAttemptExec)->shutdown();
    _attemptCanceled = true;
}

void InitialSyncer::join() {
    std::unique_lock<std::mutex> lk(_mutex);
    _stateCondition.wait(lk, [&]() { return !_isActive(lk); });
}

InitialSyncer::State InitialSyncer::getState_forTest() const {
    std::lock_guard<std::mutex> lk(_mutex);
    return _state;
}

Date_t InitialSyncer::getWallClockTime_forTest() const {
    std::lock_guard<std::mutex> lk(_mutex);
    return _lastApplied.wallTime;
}

void InitialSyncer::setAllowedOutageDuration_forTest(Milliseconds allowedOutageDuration) {
    std::lock_guard<std::mutex> lk(_mutex);
    _allowedOutageDuration = allowedOutageDuration;
    if (_sharedData) {
        std::lock_guard<InitialSyncSharedData> lk(*_sharedData);
        _sharedData->setAllowedOutageDuration_forTest(lk, allowedOutageDuration);
    }
}

Milliseconds InitialSyncer::getAllowedOutageDuration_forTest() const {
    std::lock_guard<std::mutex> lk(_mutex);
    return _allowedOutageDuration;
}

bool InitialSyncer::_isShuttingDown() const {
    std::lock_guard<std::mutex> lock(_mutex);
    return _isShuttingDown(lock);
}

bool InitialSyncer::_isShuttingDown(WithLock lk) const {
    return State::kShuttingDown == _state;
}

BSONObj InitialSyncer::getInitialSyncProgress() const {
    LockGuard lk(_mutex);

    // We return an empty BSON object after an initial sync attempt has been successfully
    // completed. When an initial sync attempt completes successfully, initialSyncCompletes is
    // incremented and then _initialSyncState is cleared. We check that _initialSyncState has been
    // cleared because an initial sync attempt can fail even after initialSyncCompletes is
    // incremented, and we also check that initialSyncCompletes is positive because an initial sync
    // attempt can also fail before _initialSyncState is initialized.
    if (!_initialSyncState && initial_sync_common_stats::getInitialSyncCompleteCount() > 0L) {
        return BSONObj();
    }
    return _getInitialSyncProgress(lk);
}

void InitialSyncer::_appendInitialSyncProgressMinimal(WithLock lk, BSONObjBuilder* bob) const {
    bob->append("method", "logical");
    _stats.append(bob);
    if (_currentPhase != Phase::kNotStarted) {
        bob->append("phase", phaseToString(_currentPhase));
    }
    if (!_initialSyncState) {
        return;
    }
    if (_initialSyncState->allDatabaseCloner) {
        const auto allDbClonerStats = _initialSyncState->allDatabaseCloner->getStats();
        const auto approxTotalDataSize = allDbClonerStats.dataSize;
        bob->appendNumber("approxTotalDataSize", approxTotalDataSize);
        long long approxTotalBytesCopied = 0;
        for (auto&& dbClonerStats : allDbClonerStats.databaseStats) {
            for (auto&& collClonerStats : dbClonerStats.collectionStats) {
                approxTotalBytesCopied += collClonerStats.approxBytesCopied;
            }
        }
        bob->appendNumber("approxTotalBytesCopied", approxTotalBytesCopied);
        if (approxTotalBytesCopied > 0) {
            const auto statsObj = bob->asTempObj();
            auto totalInitialSyncElapsedMillis =
                statsObj.getField("totalInitialSyncElapsedMillis").safeNumberLong();
            const auto downloadRate =
                (double)totalInitialSyncElapsedMillis / (double)approxTotalBytesCopied;
            const auto remainingInitialSyncEstimatedMillis =
                downloadRate * (double)(approxTotalDataSize - approxTotalBytesCopied);
            bob->appendNumber("remainingInitialSyncEstimatedMillis",
                              (long long)remainingInitialSyncEstimatedMillis);
        }
    }
    bob->appendNumber("appliedOps", static_cast<long long>(_initialSyncState->appliedOps));
    bob->appendNumber("writtenNotAppliedOps",
                      static_cast<long long>(_initialSyncState->writtenNotAppliedOps));
    if (!_initialSyncState->beginApplyingTimestamp.isNull()) {
        bob->append("initialSyncOplogStart", _initialSyncState->beginApplyingTimestamp);
    }
    // Only include the beginFetchingTimestamp if it's different from the beginApplyingTimestamp.
    if (!_initialSyncState->beginFetchingTimestamp.isNull() &&
        _initialSyncState->beginFetchingTimestamp != _initialSyncState->beginApplyingTimestamp) {
        bob->append("initialSyncOplogFetchingStart", _initialSyncState->beginFetchingTimestamp);
    }
    if (!_initialSyncState->stopTimestamp.isNull()) {
        bob->append("initialSyncOplogEnd", _initialSyncState->stopTimestamp);
    }
    if (_sharedData) {
        std::lock_guard<InitialSyncSharedData> sdLock(*_sharedData);
        auto unreachableSince = _sharedData->getSyncSourceUnreachableSince(sdLock);
        if (unreachableSince != Date_t()) {
            bob->append("syncSourceUnreachableSince", unreachableSince);
            bob->append("currentOutageDurationMillis",
                        durationCount<Milliseconds>(_sharedData->getCurrentOutageDuration(sdLock)));
        }
        bob->append("totalTimeUnreachableMillis",
                    durationCount<Milliseconds>(_sharedData->getTotalTimeUnreachable(sdLock)));
    }
}

BSONObj InitialSyncer::_getInitialSyncProgress(WithLock lk) const {
    try {
        BSONObjBuilder bob;
        _appendInitialSyncProgressMinimal(lk, &bob);
        if (_initialSyncState) {
            if (_initialSyncState->allDatabaseCloner) {
                BSONObjBuilder dbsBuilder(bob.subobjStart("databases"));
                _initialSyncState->allDatabaseCloner->getStats().append(&dbsBuilder);
                dbsBuilder.doneFast();
            }
        }
        BSONObj bobObj = bob.obj();
        uassertStatusOK(bobObj.validateBSONObjSize().addContext(
            "Building initial sync progress object failed."));
        return bobObj;
    } catch (const DBException& e) {
        LOGV2(21161, "Error creating initial sync progress object", "error"_attr = e.toString());
    }
    BSONObjBuilder bob;
    _appendInitialSyncProgressMinimal(lk, &bob);
    return bob.obj();
}

BSONObj InitialSyncer::getInitialSyncProgressSummary() const {

    auto phase = _summaryStats->phase.loadRelaxed();
    if (static_cast<Phase>(phase) == Phase::kNotStarted ||
        static_cast<Phase>(phase) == Phase::kComplete) {
        return BSONObj();
    }
    return _summaryStats->getReport();
}

void InitialSyncer::setCreateClientFn_forTest(const CreateClientFn& createClientFn) {
    LockGuard lk(_mutex);
    _createClientFn = createClientFn;
}

void InitialSyncer::setCreateOplogFetcherFn_forTest(
    std::unique_ptr<OplogFetcherFactory> createOplogFetcherFn) {
    LockGuard lk(_mutex);
    _createOplogFetcherFn = std::move(createOplogFetcherFn);
}

OplogFetcher* InitialSyncer::getOplogFetcher_forTest() const {
    // Wait up to 10 seconds.
    for (auto i = 0; i < 100; i++) {
        {
            LockGuard lk(_mutex);
            if (_oplogFetcher) {
                return _oplogFetcher.get();
            }
        }
        sleepmillis(100);
    }
    invariant(false, "Timed out getting OplogFetcher pointer for test");
    return nullptr;
}

void InitialSyncer::setClonerExecutor_forTest(std::shared_ptr<executor::TaskExecutor> clonerExec) {
    _clonerExec = clonerExec;
}

void InitialSyncer::waitForCloner_forTest() {
    _initialSyncState->allDatabaseClonerFuture.wait();
}

void InitialSyncer::_setUp(WithLock lk,
                           OperationContext* opCtx,
                           std::uint32_t initialSyncMaxAttempts) {

    // 'opCtx' is passed through from startup().
    _replicationProcess->getConsistencyMarkers()->setInitialSyncFlag(opCtx);
    _replicationProcess->getConsistencyMarkers()->clearInitialSyncId(opCtx);

    // Start without a Replicated RecordIds group, so that only this sync's completion can give this
    // node one.
    auto consistencyMarkers = _replicationProcess->getConsistencyMarkers();
    if (consistencyMarkers->getRecordIdsGroupId(opCtx)) {
        writeConflictRetry(
            opCtx,
            "clearRecordIdsGroupId",
            NamespaceString::kDefaultRecordIdsGroupIdNamespace,
            [&] {
                WriteUnitOfWork wuow(opCtx);
                consistencyMarkers->clearRecordIdsGroupId(
                    opCtx, ReplicationConsistencyMarkers::RecordIdsGroupIdClearMode::kUnfenced);
                wuow.commit();
            });
        // The unfenced clear dropped the collection. Recreate it empty, as replication startup
        // does, for this sync's join or a later mint to write into.
        fassert(13823105, consistencyMarkers->initInternalCollections(opCtx));
    }

    auto serviceCtx = opCtx->getServiceContext();
    _storage->setInitialDataTimestamp(serviceCtx, Timestamp::kAllowUnstableCheckpointsSentinel);
    invariant(serviceCtx->getStorageEngine()->getStableTimestamp().isNull());

    LOGV2_DEBUG(21162, 1, "Creating oplogBuffer");
    _oplogBuffer = _dataReplicatorExternalState->makeInitialSyncOplogBuffer(opCtx);
    _oplogBuffer->startup(opCtx);

    _stats.initialSyncStart = _exec->now();
    _stats.maxFailedInitialSyncAttempts = initialSyncMaxAttempts;
    _stats.failedInitialSyncAttempts = 0;
    _stats.exec = std::weak_ptr<executor::TaskExecutor>(_exec);

    _summaryStats->initialSyncStart.storeRelaxed(_stats.initialSyncStart);
    _summaryStats->maxFailedInitialSyncAttempts.set(initialSyncMaxAttempts);
    _summaryStats->failedInitialSyncAttempts.set(0);

    _allowedOutageDuration = Seconds(initialSyncTransientErrorRetryPeriodSeconds.load());
}

void InitialSyncer::_tearDown(WithLock lk,
                              OperationContext* opCtx,
                              const StatusWith<OpTimeAndWallTime>& lastApplied) {
    _stats.initialSyncEnd = _exec->now();
    _summaryStats->initialSyncEnd.storeRelaxed(_stats.initialSyncEnd);

    // This might not be necessary if we failed initial sync.
    invariant(_oplogBuffer);
    _oplogBuffer->shutdown(opCtx);

    if (!lastApplied.isOK()) {
        return;
    }
    const auto lastAppliedOpTime = lastApplied.getValue().opTime;
    auto initialDataTimestamp = lastAppliedOpTime.getTimestamp();

    // A node coming out of initial sync must guarantee at least one oplog document is visible
    // such that others can sync from this node. Oplog visibility is only advanced when applying
    // oplog entries during initial sync. Correct the visibility to match the initial sync time
    // before transitioning to steady state replication.
    const bool orderedCommit = true;
    _storage->oplogDiskLocRegister(opCtx, initialDataTimestamp, orderedCommit);

    // Now that the oplog has been fully replayed, re-derive the in-memory replicated fast count
    // values from the seeded persisted stores combined with the oplog from the validAsOf timestamp
    // onwards. This must run before reconstructPreparedTransactions(): that call materializes
    // in-flight prepared transactions as prepared (uncommitted) updates in user collections, which
    // would cause the per-collection scan inside finalizeMetadataFromInitialSync() to block on a
    // prepare conflict that cannot resolve until initial sync completes. Running beforehand, the
    // collections hold only committed data, which is also the correct fast count (a prepared
    // transaction's delta is counted when its commitTransaction oplog entry applies).
    if (isReplicatedFastCountEnabled(opCtx)) {
        replicated_fast_count::ReplicatedFastCountManager::get(opCtx->getServiceContext())
            .finalizeMetadataFromInitialSync(opCtx);
    }

    reconstructPreparedTransactions(opCtx, repl::OplogApplication::Mode::kInitialSync);

    _replicationProcess->getConsistencyMarkers()->setInitialSyncIdIfNotSet(opCtx);

    // We set the initial data timestamp before clearing the initial sync flag. See comments in
    // clearInitialSyncFlag.
    _storage->setInitialDataTimestamp(opCtx->getServiceContext(), initialDataTimestamp);

    // This must precede the first stable checkpoint, which the initial sync flag clear and the
    // stable timestamp below allow, so that the checkpoint holds the membership with the data.
    _joinRecordIdsGroupOrLogWhyNot(lk, opCtx, initialDataTimestamp);

    _replicationProcess->getConsistencyMarkers()->clearInitialSyncFlag(opCtx);

    auto currentLastAppliedOpTime = _opts.getMyLastOptime();
    if (currentLastAppliedOpTime.isNull()) {
        _opts.setMyLastOptime(lastApplied.getValue());
    } else {
        invariant(currentLastAppliedOpTime == lastAppliedOpTime);
    }

    // Set stable timestamp before transitioning to steady state replication. This is specifically
    // for the case where initial sync only went through the data clone phase and not the oplog
    // application phase. allDurable timestamp advances when we apply oplog entries and when
    // reserving opTimes. If there are no oplogs to apply during initial sync, allDurable will stay
    // at kTimestampOne since initial sync sets oldestTimestamp and allDurable to kTimestampOne in
    // the beginning (_startInitialSyncAttemptCallback). If the initial sync node steps up to become
    // a primary right after initial sync, the allDurable will still be at kTimestampOne and we will
    // hit an invariant when refreshing oplogTruncateAfterPoint while stepping up. So we will
    // advance stable timestamp here to make sure allDurable is advanced before we exit initial
    // sync. This call will also trigger the first stable checkpoint.
    _storage->setStableTimestamp(opCtx->getServiceContext(), initialDataTimestamp, /*force=*/true);

    LOGV2(21163,
          "Initial sync done",
          "duration"_attr =
              duration_cast<Seconds>(_stats.initialSyncEnd - _stats.initialSyncStart));
    initial_sync_common_stats::incrementInitialSyncCompleteMetric(
        initial_sync_common_stats::InitialSyncKind::kLogical);
}

void InitialSyncer::_joinRecordIdsGroupOrLogWhyNot(WithLock lk,
                                                   OperationContext* opCtx,
                                                   Timestamp initialDataTimestamp) {
    invariant(_sharedData);
    boost::optional<RecordIdsGroupMembership> group;
    boost::optional<RecordIdsGroupGrouplessReason> grouplessReason;
    Timestamp grouplessAt;
    {
        std::lock_guard<InitialSyncSharedData> sharedDataLock(*_sharedData);
        group = _sharedData->getRecordIdsGroup(sharedDataLock);
        grouplessReason = _sharedData->getRecordIdsGrouplessReason(sharedDataLock);
        grouplessAt = _sharedData->getRecordIdsGrouplessAt(sharedDataLock);
    }

    if (!group) {
        LOGV2(13823104,
              "Initial sync completed without joining a Replicated RecordIds group",
              "reason"_attr = grouplessReason ? toString(*grouplessReason) : "unknown"sv,
              "timestamp"_attr = grouplessAt);
        return;
    }

    auto consistencyMarkers = _replicationProcess->getConsistencyMarkers();

    // The membership becomes visible with the data, at the initialDataTimestamp.
    writeConflictRetry(
        opCtx, "joinRecordIdsGroup", NamespaceString::kDefaultRecordIdsGroupIdNamespace, [&] {
            WriteUnitOfWork wuow(opCtx);
            uassertStatusOK(
                shard_role_details::getRecoveryUnit(opCtx)->setTimestamp(initialDataTimestamp));
            consistencyMarkers->adoptRecordIdsGroupId(opCtx, group->groupId, group->foundingOpTime);
            wuow.commit();
        });
    LOGV2(13823106,
          "Initial sync joined the sync source's Replicated RecordIds group",
          "groupId"_attr = group->groupId,
          "foundingOpTime"_attr = group->foundingOpTime);
}

void InitialSyncer::_startInitialSyncAttemptCallback(
    const executor::TaskExecutor::CallbackArgs& callbackArgs,
    std::uint32_t initialSyncAttempt,
    std::uint32_t initialSyncMaxAttempts) noexcept {
    auto status = [&] {
        std::lock_guard<std::mutex> lock(_mutex);
        return _checkForShutdownAndConvertStatus(
            lock,
            callbackArgs,
            str::stream() << "error while starting initial sync attempt "
                          << (initialSyncAttempt + 1) << " of " << initialSyncMaxAttempts);
    }();

    if (!status.isOK()) {
        _finishInitialSyncAttempt(status);
        return;
    }

    LOGV2(21164,
          "Starting initial sync attempt",
          "initialSyncAttempt"_attr = (initialSyncAttempt + 1),
          "initialSyncMaxAttempts"_attr = initialSyncMaxAttempts);

    // This completion guard invokes _finishInitialSyncAttempt on destruction.
    auto cancelRemainingWork = [this](WithLock lk) {
        _cancelRemainingWork(lk);
    };
    auto finishInitialSyncAttemptFn = [this](const StatusWith<OpTimeAndWallTime>& lastApplied) {
        _finishInitialSyncAttempt(lastApplied);
    };
    auto onCompletionGuard =
        std::make_shared<OnCompletionGuard>(cancelRemainingWork, finishInitialSyncAttemptFn);

    // Lock guard must be declared after completion guard because completion guard destructor
    // has to run outside lock.
    std::lock_guard<std::mutex> lock(_mutex);
    _phaseTransitions.clear();
    _setPhase(lock, Phase::kInitializing);
    _oplogApplier = {};

    // Reload the transient error retry period from the server parameter so that runtime changes
    // are picked up on each new initial sync attempt.
    _allowedOutageDuration = Seconds(initialSyncTransientErrorRetryPeriodSeconds.load());

    LOGV2_DEBUG(
        21165, 2, "Resetting sync source so a new one can be chosen for this initial sync attempt");
    _syncSource = HostAndPort();

    LOGV2_DEBUG(21166, 2, "Resetting all optimes before starting this initial sync attempt");
    _opts.resetOptimes();
    _lastApplied = {OpTime(), Date_t()};
    _lastFetched = {};
    _attemptRewoundToInitiatingSet = false;
    _transactionsBeginFetchingTimestamp = Timestamp();

    LOGV2_DEBUG(
        21167, 2, "Resetting the oldest timestamp before starting this initial sync attempt");
    auto storageEngine = getGlobalServiceContext()->getStorageEngine();
    if (storageEngine) {
        // Set the oldestTimestamp to one because WiredTiger does not allow us to set it to zero
        // since that would also set the all_durable point to zero. We specifically don't set
        // the stable timestamp here because that will trigger taking a first stable checkpoint even
        // though the initialDataTimestamp is still set to kAllowUnstableCheckpointsSentinel.
        // We need to use force in case we are resetting the oldest timestamp backwards after a
        // failed initial sync attempt.
        storageEngine->setOldestTimestamp(kTimestampOne, /*force=*/true);
    }

    LOGV2_DEBUG(21168,
                2,
                "Resetting feature compatibility version to last-lts. If the sync source is in "
                "latest feature compatibility version, we will find out when we clone the "
                "server configuration collection (admin.system.version)");
    serverGlobalParams.mutableFCV.reset();
    serverGlobalParams.featureCompatibility.acquireFCVSnapshot().logFCVWithContext(
        "initialSyncReset"sv);

    if (MONGO_unlikely(initialSyncHangAfterResettingFCV.shouldFail())) {
        LOGV2(8206400, "initialSyncHangAfterResettingFCV fail point enabled");
        initialSyncHangAfterResettingFCV.pauseWhileSet();
    }

    // Clear the oplog buffer.
    _oplogBuffer->clear(makeOpCtx().get());

    // Get sync source.
    std::uint32_t chooseSyncSourceAttempt = 0;
    std::uint32_t chooseSyncSourceMaxAttempts =
        static_cast<std::uint32_t>(numInitialSyncConnectAttempts.load());

    // _scheduleWorkAndSaveHandle() is shutdown-aware.
    status = _scheduleWorkAndSaveHandle(
        lock,
        [=, this](const executor::TaskExecutor::CallbackArgs& args) {
            _chooseSyncSourceCallback(
                args, chooseSyncSourceAttempt, chooseSyncSourceMaxAttempts, onCompletionGuard);
        },
        &_chooseSyncSourceHandle,
        str::stream() << "_chooseSyncSourceCallback-" << chooseSyncSourceAttempt);
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }
}

void InitialSyncer::_chooseSyncSourceCallback(
    const executor::TaskExecutor::CallbackArgs& callbackArgs,
    std::uint32_t chooseSyncSourceAttempt,
    std::uint32_t chooseSyncSourceMaxAttempts,
    std::shared_ptr<OnCompletionGuard> onCompletionGuard) noexcept try {
    if (MONGO_unlikely(initialSyncHangBeforeChoosingSyncSource.shouldFail())) {
        LOGV2(5284800, "initialSyncHangBeforeChoosingSyncSource fail point enabled");
        initialSyncHangBeforeChoosingSyncSource.pauseWhileSet();
    }

    std::unique_lock<std::mutex> lock(_mutex);
    _setPhase(lock, Phase::kSelectingSyncSource);
    // Cancellation should be treated the same as other errors. In this case, the most likely cause
    // of a failed _chooseSyncSourceCallback() task is a cancellation triggered by
    // InitialSyncer::shutdown() or the task executor shutting down.
    auto status =
        _checkForShutdownAndConvertStatus(lock, callbackArgs, "error while choosing sync source");
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    auto syncSource = _chooseSyncSource(lock);
    if (!syncSource.isOK()) {
        if (chooseSyncSourceAttempt + 1 >= chooseSyncSourceMaxAttempts) {
            onCompletionGuard->setResultAndCancelRemainingWork(
                lock,
                Status(ErrorCodes::InitialSyncOplogSourceMissing,
                       "No valid sync source found in current replica set to do an initial sync."));
            return;
        }

        auto when = (*_attemptExec)->now() + _opts.syncSourceRetryWait;
        LOGV2_DEBUG(21169,
                    1,
                    "Error getting sync source. Waiting to retry",
                    "error"_attr = syncSource.getStatus(),
                    "syncSourceRetryWait"_attr = _opts.syncSourceRetryWait,
                    "retryTime"_attr = when.toString(),
                    "chooseSyncSourceAttempt"_attr = (chooseSyncSourceAttempt + 1),
                    "numInitialSyncConnectAttempts"_attr = numInitialSyncConnectAttempts.load());
        auto status = _scheduleWorkAtAndSaveHandle(
            lock,
            when,
            [=, this](const executor::TaskExecutor::CallbackArgs& args) {
                _chooseSyncSourceCallback(args,
                                          chooseSyncSourceAttempt + 1,
                                          chooseSyncSourceMaxAttempts,
                                          onCompletionGuard);
            },
            &_chooseSyncSourceHandle,
            str::stream() << "_chooseSyncSourceCallback-" << (chooseSyncSourceAttempt + 1));
        if (!status.isOK()) {
            onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
            return;
        }
        return;
    }

    if (MONGO_unlikely(initialSyncHangBeforeCreatingOplog.shouldFail())) {
        // This log output is used in js tests so please leave it.
        LOGV2(21170,
              "initial sync - initialSyncHangBeforeCreatingOplog fail point "
              "enabled. Blocking until fail point is disabled.");
        lock.unlock();
        while (MONGO_unlikely(initialSyncHangBeforeCreatingOplog.shouldFail()) &&
               !_isShuttingDown()) {
            mongo::sleepsecs(1);
        }
        lock.lock();
    }

    // There is no need to schedule separate task to create oplog collection since we are already in
    // a callback and we are certain there's no existing operation context (required for creating
    // collections and dropping user databases) attached to the current thread.
    _setPhase(lock, Phase::kPreparingStorage);
    status = _truncateOplogAndDropReplicatedDatabases();
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    _syncSource = syncSource.getValue();

    // Schedule rollback ID checker.
    _rollbackChecker = std::make_unique<RollbackChecker>(*_attemptExec, _syncSource);
    auto scheduleResult = _rollbackChecker->reset([=, this](const RollbackChecker::Result& result) {
        return _rollbackCheckerResetCallback(result, onCompletionGuard);
    });
    status = scheduleResult.getStatus();
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }
    _getBaseRollbackIdHandle = scheduleResult.getValue();
} catch (const DBException&) {
    // Report exception as an initial syncer failure.
    std::unique_lock<std::mutex> lock(_mutex);
    onCompletionGuard->setResultAndCancelRemainingWork(lock, exceptionToStatus());
}

Status InitialSyncer::_truncateOplogAndDropReplicatedDatabases() {
    // truncate oplog; drop user databases.
    LOGV2_DEBUG(4540700,
                1,
                "About to truncate the oplog, if it exists, and drop all user databases (so that "
                "we can clone them)",
                logAttrs(NamespaceString::kRsOplogNamespace));

    auto opCtx = makeOpCtx();
    // This code can make untimestamped writes (deletes) to the _mdb_catalog on top of existing
    // timestamped updates.
    shard_role_details::getRecoveryUnit(opCtx.get())->allowAllUntimestampedWrites();

    // We are not replicating nor validating these writes.
    UnreplicatedWritesBlock unreplicatedWritesBlock(opCtx.get());

    // 1.) Truncate the oplog.
    LOGV2_DEBUG(
        4540701, 2, "Truncating the existing oplog", logAttrs(NamespaceString::kRsOplogNamespace));
    Timer timer;
    auto status = _storage->truncateCollection(opCtx.get(), NamespaceString::kRsOplogNamespace);
    LOGV2(
        21173, "Initial syncer oplog truncation finished", "durationMillis"_attr = timer.millis());
    if (!status.isOK()) {
        // 1a.) Create the oplog.
        LOGV2_DEBUG(4540702, 2, "Creating the oplog", logAttrs(NamespaceString::kRsOplogNamespace));
        status = _storage->createOplog(opCtx.get(), NamespaceString::kRsOplogNamespace);
        if (!status.isOK()) {
            return status;
        }
    }

    // 2a.) Abort any index builds started during initial sync.
    IndexBuildsCoordinator::get(opCtx.get())
        ->abortAllIndexBuildsForInitialSync(opCtx.get(), "Aborting index builds for initial sync");

    // 2b.) Drop user databases.
    LOGV2_DEBUG(21175, 2, "Dropping user databases");
    status = _storage->dropReplicatedDatabases(opCtx.get());
    if (!status.isOK()) {
        return status;
    }

    // 2c.) Drop the internal replicated fast count containers. They are internal idents that aren't
    // dropped on startup and live outside of any database, so dropReplicatedDatabases() does not
    // touch them.
    dropInternalFastCountContainers(opCtx.get());

    return Status::OK();
}

void InitialSyncer::_rollbackCheckerResetCallback(
    const RollbackChecker::Result& result, std::shared_ptr<OnCompletionGuard> onCompletionGuard) {
    std::lock_guard<std::mutex> lock(_mutex);
    _setPhase(lock, Phase::kCheckingSourceRollback);
    auto status = _checkForShutdownAndConvertStatus(
        lock, result.getStatus(), "error while getting base rollback ID");
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    // Read the parameter once here and use that value for the whole attempt. Every check site then
    // agrees about whether the check is running, and the baseline can never be absent while the
    // checks are on. Changing the parameter takes effect on the next attempt.
    _cleanShutdownCheckEnabled = enableInitialSyncCleanShutdownCheck.load();
    if (!_cleanShutdownCheckEnabled) {
        _scheduleDefaultBeginFetchingOpTimeFetcher(lock, onCompletionGuard);
        return;
    }

    // Capture the sync source's clean shutdown baseline immediately after the base rollback ID, and
    // before any further work. A clean shutdown of the sync source from this point on must land
    // after the baseline so that a later check can evaluate it; anything captured later would
    // absorb such a shutdown into the baseline itself and silently never look at it again.
    _setPhase(lock, Phase::kCheckingSourceCleanShutdown);
    _cleanShutdownChecker = std::make_unique<CleanShutdownChecker>(*_attemptExec, _syncSource);
    auto cleanShutdownScheduleResult =
        _cleanShutdownChecker->reset([=, this](const Status& resetStatus) {
            _cleanShutdownCheckerResetCallback(resetStatus, onCompletionGuard);
        });
    if (!cleanShutdownScheduleResult.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock,
                                                           cleanShutdownScheduleResult.getStatus());
        return;
    }
    _cleanShutdownCheckHandle = cleanShutdownScheduleResult.getValue();
}

void InitialSyncer::_cleanShutdownCheckerResetCallback(
    const Status& result, std::shared_ptr<OnCompletionGuard> onCompletionGuard) {
    std::lock_guard<std::mutex> lock(_mutex);
    auto status = _checkForShutdownAndConvertStatus(
        lock, result, "error while getting base clean shutdown ID");
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    _scheduleDefaultBeginFetchingOpTimeFetcher(lock, onCompletionGuard);
}

// Called either straight from _rollbackCheckerResetCallback when the clean shutdown check is off
// for this attempt, or from _cleanShutdownCheckerResetCallback once the baseline is captured.
void InitialSyncer::_scheduleDefaultBeginFetchingOpTimeFetcher(
    const std::lock_guard<std::mutex>& lock, std::shared_ptr<OnCompletionGuard> onCompletionGuard) {
    // Since the beginFetchingOpTime is retrieved before significant work is done copying
    // data from the sync source, we allow the OplogEntryFetcher to use its default retry strategy
    // which retries up to 'numInitialSyncOplogFindAttempts' times'.  This will fail relatively
    // quickly in the presence of network errors, allowing us to choose a different sync source.
    auto status = _scheduleLastOplogEntryFetcher(
        lock,
        [=, this](const StatusWith<mongo::Fetcher::QueryResponse>& response,
                  mongo::Fetcher::NextAction*,
                  mongo::BSONObjBuilder*) mutable {
            _lastOplogEntryFetcherCallbackForDefaultBeginFetchingOpTime(response,
                                                                        onCompletionGuard);
        },
        kFetcherHandlesRetries);
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }
}

void InitialSyncer::_lastOplogEntryFetcherCallbackForDefaultBeginFetchingOpTime(
    const StatusWith<Fetcher::QueryResponse>& result,
    std::shared_ptr<OnCompletionGuard> onCompletionGuard) {
    std::unique_lock<std::mutex> lock(_mutex);
    _setPhase(lock, Phase::kDeterminingStartOpTime);
    auto status = _checkForShutdownAndConvertStatus(
        lock, result.getStatus(), "error while getting last oplog entry for begin timestamp");
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    const auto opTimeResult = parseOpTimeAndWallTime(result);
    status = opTimeResult.getStatus();
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    // This is the top of the oplog before we query for the oldest active transaction timestamp. If
    // that query returns that there are no active transactions, we will use this as the
    // beginFetchingTimestamp.
    const auto& defaultBeginFetchingOpTime = opTimeResult.getValue().opTime;

    std::string logMsg = str::stream() << "Initial Syncer got the defaultBeginFetchingTimestamp: "
                                       << defaultBeginFetchingOpTime.toString();
    pauseAtInitialSyncFuzzerSyncronizationPoints(logMsg);
    LOGV2_DEBUG(6608900,
                1,
                "Initial Syncer got the defaultBeginFetchingOpTime",
                "defaultBeginFetchingOpTime"_attr = defaultBeginFetchingOpTime);

    status = _scheduleGetBeginFetchingOpTime(lock, onCompletionGuard, defaultBeginFetchingOpTime);
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }
}

Status InitialSyncer::_scheduleGetBeginFetchingOpTime(
    WithLock lk,
    std::shared_ptr<OnCompletionGuard> onCompletionGuard,
    const OpTime& defaultBeginFetchingOpTime) {

    const auto preparedState = idl::serialize(DurableTxnStateEnum::kPrepared);
    const auto inProgressState = idl::serialize(DurableTxnStateEnum::kInProgress);

    // Obtain the oldest active transaction timestamp from the remote by querying their transactions
    // table. To prevent oplog holes (primary) or a stale lastAppliedSnapshot (secondary) from
    // causing this query to return an inaccurate timestamp, we specify an afterClusterTime of the
    // defaultBeginFetchingOpTime so that we wait for all previous writes to be visible.
    BSONObjBuilder cmd;
    cmd.append("find", std::string{NamespaceString::kSessionTransactionsTableNamespace.coll()});
    cmd.append("filter",
               BSON("state" << BSON("$in" << BSON_ARRAY(preparedState << inProgressState))));
    cmd.append("sort", BSON(SessionTxnRecord::kStartOpTimeFieldName << 1));
    cmd.append("readConcern",
               BSON("level" << "local"
                            << "afterClusterTime" << defaultBeginFetchingOpTime.getTimestamp()));
    cmd.append("limit", 1);

    _beginFetchingOpTimeFetcher = std::make_unique<Fetcher>(
        *_attemptExec,
        _syncSource,
        NamespaceString::kSessionTransactionsTableNamespace.dbName(),
        cmd.obj(),
        [=, this](const StatusWith<mongo::Fetcher::QueryResponse>& response,
                  mongo::Fetcher::NextAction*,
                  mongo::BSONObjBuilder*) mutable {
            _getBeginFetchingOpTimeCallback(
                response, onCompletionGuard, defaultBeginFetchingOpTime);
        },
        ReadPreferenceSetting::secondaryPreferredMetadata(),
        RemoteCommandRequest::kNoTimeout /* find network timeout */,
        RemoteCommandRequest::kNoTimeout /* getMore network timeout */,
        std::make_unique<DefaultRetryStrategy>(numInitialSyncOplogFindAttempts.load()));
    Status scheduleStatus = _beginFetchingOpTimeFetcher->schedule();
    if (!scheduleStatus.isOK()) {
        _beginFetchingOpTimeFetcher.reset();
    }
    return scheduleStatus;
}

void InitialSyncer::_getBeginFetchingOpTimeCallback(
    const StatusWith<Fetcher::QueryResponse>& result,
    std::shared_ptr<OnCompletionGuard> onCompletionGuard,
    const OpTime& defaultBeginFetchingOpTime) {
    std::unique_lock<std::mutex> lock(_mutex);
    auto status = _checkForShutdownAndConvertStatus(
        lock,
        result.getStatus(),
        "error while getting oldest active transaction timestamp for begin fetching timestamp");
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    const auto docs = result.getValue().documents;
    if (docs.size() > 1) {
        onCompletionGuard->setResultAndCancelRemainingWork(
            lock,
            Status(ErrorCodes::TooManyMatchingDocuments,
                   str::stream() << "Expected to receive one document for the oldest active "
                                    "transaction entry, but received: "
                                 << docs.size() << ". First: " << redact(docs.front())
                                 << ". Last: " << redact(docs.back())));
        return;
    }

    // Set beginFetchingOpTime if the oldest active transaction timestamp actually exists. Otherwise
    // use the sync source's top of the oplog from before querying for the oldest active transaction
    // timestamp. This will mean that even if a transaction is started on the sync source after
    // querying for the oldest active transaction timestamp, the node will still fetch its oplog
    // entries.
    OpTime beginFetchingOpTime = defaultBeginFetchingOpTime;
    if (docs.size() != 0) {
        auto entry = SessionTxnRecord::parse(
            docs.front(), IDLParserContext("oldest active transaction optime for initial sync"));
        auto optime = entry.getStartOpTime();
        if (optime) {
            beginFetchingOpTime = optime.value();
        }
    }
    _transactionsBeginFetchingTimestamp = beginFetchingOpTime.getTimestamp();

    std::string logMsg = str::stream()
        << "Initial Syncer got the beginFetchingTimestamp: " << beginFetchingOpTime.toString();
    pauseAtInitialSyncFuzzerSyncronizationPoints(logMsg);

    if (MONGO_unlikely(initialSyncHangAfterGettingBeginFetchingTimestamp.shouldFail())) {
        LOGV2(21176, "initialSyncHangAfterGettingBeginFetchingTimestamp fail point enabled");
        initialSyncHangAfterGettingBeginFetchingTimestamp.pauseWhileSet();
    }

    // Before moving on, check whether the sync source's oplog still begins at the 'initiating set'
    // entry. See _handleOldestOplogEntryForInitiatingSetResponse().
    if (initialSyncFetchFromInitiatingSetEntry && !_skipInitiatingSetRewind) {
        _scheduleGetOldestOplogEntryForInitiatingSet(lock, onCompletionGuard, beginFetchingOpTime);
    } else {
        _scheduleFastCountOrBeginApplyingTimestampFetcher(
            lock, onCompletionGuard, beginFetchingOpTime);
    }
}

void InitialSyncer::_scheduleGetOldestOplogEntryForInitiatingSet(
    WithLock lock,
    std::shared_ptr<OnCompletionGuard> onCompletionGuard,
    OpTime beginFetchingOpTime) {
    // Bound the find the same way the oplog fetcher bounds its initial find on the sync source's
    // oplog, so that an unresponsive sync source fails this attempt instead of hanging it.
    const Milliseconds findMaxTime = Seconds(oplogInitialFindMaxSeconds.load());
    const Milliseconds networkTimeout =
        findMaxTime + Seconds(oplogNetworkTimeoutBufferSeconds.load());
    BSONObj query = BSON(
        "find" << NamespaceString::kRsOplogNamespace.coll() << "sort" << BSON("$natural" << 1)
               << "limit" << 1 << "maxTimeMS" << durationCount<Milliseconds>(findMaxTime)
               << ReadConcernArgs::kReadConcernFieldName << ReadConcernArgs::kLocal.toBSONInner());

    _oldestOplogEntryFetcher = std::make_unique<Fetcher>(
        *_attemptExec,
        _syncSource,
        NamespaceString::kRsOplogNamespace.dbName(),
        query,
        [=, this](const StatusWith<mongo::Fetcher::QueryResponse>& response,
                  mongo::Fetcher::NextAction*,
                  mongo::BSONObjBuilder*) mutable {
            _handleOldestOplogEntryForInitiatingSetResponse(
                response, onCompletionGuard, beginFetchingOpTime);
        },
        ReadPreferenceSetting::secondaryPreferredMetadata(),
        networkTimeout /* find network timeout */,
        networkTimeout /* getMore network timeout */,
        std::make_unique<DefaultRetryStrategy>(numInitialSyncOplogFindAttempts.load()));
    Status scheduleStatus = _oldestOplogEntryFetcher->schedule();
    if (!scheduleStatus.isOK()) {
        _oldestOplogEntryFetcher.reset();
        onCompletionGuard->setResultAndCancelRemainingWork(lock, scheduleStatus);
    }
}

void InitialSyncer::_handleOldestOplogEntryForInitiatingSetResponse(
    const StatusWith<Fetcher::QueryResponse>& result,
    std::shared_ptr<OnCompletionGuard> onCompletionGuard,
    OpTime beginFetchingOpTime) {
    std::unique_lock lk(_mutex);
    auto status = _checkForShutdownAndConvertStatus(
        lk, result.getStatus(), "error while getting oldest oplog entry from sync source");
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lk, status);
        return;
    }

    // If the sync source's oldest oplog entry is the 'initiating set' entry, its oplog has never
    // been truncated. Rewinding the beginFetchingTimestamp to that entry makes it the first entry
    // of this node's oplog too. Change streams rely on it to prove that nothing has fallen off a
    // node's oplog (see initCursorAndAssertTsHasNotFallenOff() in collection_scan.cpp); without it,
    // a stream resumed against a freshly initial synced member of a new replica set fails with
    // ChangeStreamHistoryLost even though the sync source could have served it.
    //
    // Only the fetch start moves. The extra entries are all at or before the
    // beginApplyingTimestamp, so they are written to the oplog but never applied, the same
    // treatment already given to entries fetched to reconstruct transaction history. In particular,
    // a 'setFeatureCompatibilityVersion' entry in this range is skipped before it reaches the check
    // in applyOperation() that rejects FCV changes during initial sync.
    //
    // The rewind is best-effort: we keep the beginFetchingTimestamp we already have if the sync
    // source's oplog has truncated, if its oldest entry cannot be parsed, or if the rewind would
    // fetch more than 'initialSyncFetchFromInitiatingSetEntryMaxSecs' of additional oplog.
    const auto& docs = result.getValue().documents;
    if (!docs.empty()) {
        try {
            const OplogEntryParserNonStrict oldestEntry{docs.front()};
            const auto oldestOpTime = oldestEntry.getOpTime();
            const bool isInitiatingSetEntry = oldestEntry.getOpType() == OpTypeEnum::kNoop &&
                oldestEntry.getObject().getStringField(kNewPrimaryMsgField) == kInitiatingSetMsg;
            const auto rewindSecs = static_cast<long long>(beginFetchingOpTime.getSecs()) -
                static_cast<long long>(oldestOpTime.getSecs());
            const auto maxRewindSecs = initialSyncFetchFromInitiatingSetEntryMaxSecs;
            if (isInitiatingSetEntry && oldestOpTime < beginFetchingOpTime) {
                if (rewindSecs <= maxRewindSecs) {
                    LOGV2(12195600,
                          "Rewinding the beginFetchingTimestamp to the sync source's 'initiating "
                          "set' oplog entry",
                          "syncSource"_attr = _syncSource,
                          "previousBeginFetchingOpTime"_attr = beginFetchingOpTime,
                          "initiatingSetOpTime"_attr = oldestOpTime);
                    beginFetchingOpTime = oldestOpTime;
                    _attemptRewoundToInitiatingSet = true;
                    initial_sync_common_stats::incrementInitiatingSetRewindMetric(
                        initial_sync_common_stats::InitiatingSetRewindOutcome::kRewound);
                } else {
                    LOGV2(12195601,
                          "Not rewinding the beginFetchingTimestamp to the sync source's "
                          "'initiating set' oplog entry because it is too old",
                          "syncSource"_attr = _syncSource,
                          "beginFetchingOpTime"_attr = beginFetchingOpTime,
                          "initiatingSetOpTime"_attr = oldestOpTime,
                          "rewindSecs"_attr = rewindSecs,
                          "initialSyncFetchFromInitiatingSetEntryMaxSecs"_attr = maxRewindSecs);
                    initial_sync_common_stats::incrementInitiatingSetRewindMetric(
                        initial_sync_common_stats::InitiatingSetRewindOutcome::kSkippedTooOld);
                }
            }
        } catch (const DBException& ex) {
            LOGV2_WARNING(12195602,
                          "Failed to parse the sync source's oldest oplog entry; not rewinding the "
                          "beginFetchingTimestamp",
                          "syncSource"_attr = _syncSource,
                          "error"_attr = redact(ex));
            initial_sync_common_stats::incrementInitiatingSetRewindMetric(
                initial_sync_common_stats::InitiatingSetRewindOutcome::kOldestEntryParseFailure);
        }
    }

    _scheduleFastCountOrBeginApplyingTimestampFetcher(lk, onCompletionGuard, beginFetchingOpTime);
}

void InitialSyncer::_scheduleFastCountOrBeginApplyingTimestampFetcher(
    WithLock lock,
    std::shared_ptr<OnCompletionGuard> onCompletionGuard,
    OpTime beginFetchingOpTime) {
    // When replicated fast count is enabled, beginFetchingTimestamp must be no later than the sync
    // source's persisted fast-count validAsOf so that, after seeding the counts during cloning, we
    // retain the oplog needed to advance them. We discover validAsOf by scanning the sync source's
    // oplog for the last write to the fast count timestamp store before fetching the
    // beginApplyingTimestamp. Otherwise we proceed directly to fetching the beginApplyingTimestamp.
    const bool fastCountEnabled = [&] {
        auto gateOpCtx = makeOpCtx();
        return isReplicatedFastCountInitialSyncEnabled(gateOpCtx.get());
    }();
    if (fastCountEnabled) {
        _scheduleGetFastCountTimestampStoreWrite(lock, onCompletionGuard, beginFetchingOpTime);
    } else {
        _scheduleBeginApplyingTimestampFetcher(lock, onCompletionGuard, beginFetchingOpTime);
    }
}

void InitialSyncer::_scheduleBeginApplyingTimestampFetcher(
    WithLock lock,
    std::shared_ptr<OnCompletionGuard> onCompletionGuard,
    OpTime beginFetchingOpTime) {
    // Since the beginFetchingOpTime is retrieved before significant work is done copying
    // data from the sync source, we allow the OplogEntryFetcher to use its default retry strategy
    // which retries up to 'numInitialSyncOplogFindAttempts' times'. This will fail relatively
    // quickly in the presence of network errors, allowing us to choose a different sync source.
    auto status = _scheduleLastOplogEntryFetcher(
        lock,
        [=, this](const StatusWith<mongo::Fetcher::QueryResponse>& response,
                  mongo::Fetcher::NextAction*,
                  mongo::BSONObjBuilder*) mutable {
            _lastOplogEntryFetcherCallbackForBeginApplyingTimestamp(
                response, onCompletionGuard, beginFetchingOpTime);
        },
        kFetcherHandlesRetries);
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
    }
}

void InitialSyncer::_scheduleGetFastCountTimestampStoreWrite(
    WithLock lock,
    std::shared_ptr<OnCompletionGuard> onCompletionGuard,
    OpTime beginFetchingOpTime) {
    // Find the most recent oplog write to the fast count timestamp store and extract the validAsOf
    // it persisted.
    BSONObj query = BSON("find" << NamespaceString::kRsOplogNamespace.coll() << "filter"
                                << replicated_fast_count::fastCountValidAsOfScanFilter() << "sort"
                                << BSON("$natural" << -1) << "limit" << 1
                                << ReadConcernArgs::kReadConcernFieldName
                                << ReadConcernArgs::kLocal.toBSONInner());

    _fastCountTimestampStoreFetcher = std::make_unique<Fetcher>(
        *_attemptExec,
        _syncSource,
        NamespaceString::kRsOplogNamespace.dbName(),
        query,
        [=, this](const StatusWith<mongo::Fetcher::QueryResponse>& response,
                  mongo::Fetcher::NextAction*,
                  mongo::BSONObjBuilder*) mutable {
            _handleFastCountTimestampStoreWriteResponse(
                response, onCompletionGuard, beginFetchingOpTime);
        },
        ReadPreferenceSetting::secondaryPreferredMetadata(),
        RemoteCommandRequest::kNoTimeout /* find network timeout */,
        RemoteCommandRequest::kNoTimeout /* getMore network timeout */,
        std::make_unique<DefaultRetryStrategy>(numInitialSyncOplogFindAttempts.load()));
    Status scheduleStatus = _fastCountTimestampStoreFetcher->schedule();
    if (!scheduleStatus.isOK()) {
        _fastCountTimestampStoreFetcher.reset();
        onCompletionGuard->setResultAndCancelRemainingWork(lock, scheduleStatus);
    }
}

void InitialSyncer::_handleFastCountTimestampStoreWriteResponse(
    const StatusWith<Fetcher::QueryResponse>& result,
    std::shared_ptr<OnCompletionGuard> onCompletionGuard,
    OpTime beginFetchingOpTime) {
    std::unique_lock<std::mutex> lock(_mutex);
    auto status = _checkForShutdownAndConvertStatus(
        lock, result.getStatus(), "error scanning sync source oplog for fast count validAsOf");
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    // If the sync source has a fast count timestamp store write in its retained oplog, clamp
    // beginFetchingTimestamp to be no later than the validAsOf it persisted, so that the oplog
    // history needed to advance the seeded counts is retained. validAsOf is the timestamp of the
    // newest oplog entry the sync source had applied when it flushed the store, so it is itself a
    // real oplog entry timestamp and can be used directly as a beginFetchingTimestamp; we do not
    // need a second scan to resolve it. The oplog fetcher requires a full OpTime (ts and term)
    // whose first fetched entry matches exactly; the store write is emitted in the same term as the
    // entry at validAsOf, so we take the term from the write entry (already in this response).
    //
    // If there is no such write (the store was never flushed), fall back to the oldest oplog entry
    // because a future fast count flush from the sync source can have a validAsOf at any retained
    // point in the oplog.
    const auto docs = result.getValue().documents;
    if (docs.empty()) {
        _scheduleGetOldestOplogEntryForFastCount(lock, onCompletionGuard, beginFetchingOpTime);
        return;
    }

    const auto validAsOf =
        replicated_fast_count::getTimestampStoreValidAsOfFromOplogEntry(docs.front());

    if (validAsOf < beginFetchingOpTime.getTimestamp()) {
        const auto writeOpTime = OpTime::parseFromOplogEntry(docs.front());
        const auto term =
            writeOpTime.isOK() ? writeOpTime.getValue().getTerm() : beginFetchingOpTime.getTerm();
        const OpTime validAsOfOpTime(validAsOf, term);
        LOGV2(12984800,
              "Clamping beginFetchingTimestamp to sync source's replicated fast count validAsOf",
              "beginFetchingOpTime"_attr = beginFetchingOpTime,
              "validAsOfOpTime"_attr = validAsOfOpTime);
        beginFetchingOpTime = validAsOfOpTime;
    }

    _scheduleBeginApplyingTimestampFetcher(lock, onCompletionGuard, beginFetchingOpTime);
}

void InitialSyncer::_scheduleGetOldestOplogEntryForFastCount(
    WithLock lock,
    std::shared_ptr<OnCompletionGuard> onCompletionGuard,
    OpTime beginFetchingOpTime) {
    BSONObj query =
        BSON("find" << NamespaceString::kRsOplogNamespace.coll() << "sort" << BSON("$natural" << 1)
                    << "limit" << 1 << ReadConcernArgs::kReadConcernFieldName
                    << ReadConcernArgs::kLocal.toBSONInner());

    _fastCountOldestOplogEntryFetcher = std::make_unique<Fetcher>(
        *_attemptExec,
        _syncSource,
        NamespaceString::kRsOplogNamespace.dbName(),
        query,
        [=, this](const StatusWith<mongo::Fetcher::QueryResponse>& response,
                  mongo::Fetcher::NextAction*,
                  mongo::BSONObjBuilder*) mutable {
            _handleOldestOplogEntryForFastCountResponse(
                response, onCompletionGuard, beginFetchingOpTime);
        },
        ReadPreferenceSetting::secondaryPreferredMetadata(),
        RemoteCommandRequest::kNoTimeout /* find network timeout */,
        RemoteCommandRequest::kNoTimeout /* getMore network timeout */,
        std::make_unique<DefaultRetryStrategy>(numInitialSyncOplogFindAttempts.load()));
    Status scheduleStatus = _fastCountOldestOplogEntryFetcher->schedule();
    if (!scheduleStatus.isOK()) {
        _fastCountOldestOplogEntryFetcher.reset();
        onCompletionGuard->setResultAndCancelRemainingWork(lock, scheduleStatus);
    }
}

void InitialSyncer::_handleOldestOplogEntryForFastCountResponse(
    const StatusWith<Fetcher::QueryResponse>& result,
    std::shared_ptr<OnCompletionGuard> onCompletionGuard,
    OpTime beginFetchingOpTime) {
    std::unique_lock<std::mutex> lock(_mutex);
    auto status = _checkForShutdownAndConvertStatus(
        lock, result.getStatus(), "error getting oldest oplog entry for fast count validAsOf");
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    const auto docs = result.getValue().documents;
    tassert(12984807,
            "sync source's oplog must not be empty when fetching the oldest entry for fast "
            "count beginFetchingTimestamp",
            !docs.empty());

    const auto opTimeResult = parseOpTimeAndWallTime(result);
    status = opTimeResult.getStatus();
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    const auto oldestOplogEntryOpTime = opTimeResult.getValue().opTime;
    LOGV2(12984801,
          "Using sync source's oldest oplog entry as replicated fast count beginFetchingTimestamp",
          "beginFetchingOpTime"_attr = beginFetchingOpTime,
          "oldestOplogEntryOpTime"_attr = oldestOplogEntryOpTime);
    _scheduleBeginApplyingTimestampFetcher(lock, onCompletionGuard, oldestOplogEntryOpTime);
}

void InitialSyncer::_lastOplogEntryFetcherCallbackForBeginApplyingTimestamp(
    const StatusWith<Fetcher::QueryResponse>& result,
    std::shared_ptr<OnCompletionGuard> onCompletionGuard,
    OpTime& beginFetchingOpTime) {
    std::unique_lock<std::mutex> lock(_mutex);
    auto status = _checkForShutdownAndConvertStatus(
        lock, result.getStatus(), "error while getting last oplog entry for begin timestamp");
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    const auto opTimeResult = parseOpTimeAndWallTime(result);
    status = opTimeResult.getStatus();
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    const auto& lastOpTime = opTimeResult.getValue().opTime;

    std::string logMsg = str::stream()
        << "Initial Syncer got the beginApplyingTimestamp: " << lastOpTime.toString();
    pauseAtInitialSyncFuzzerSyncronizationPoints(logMsg);

    initialSyncHangAfterGettingBeginApplyingTimestamp.pauseWhileSet();

    BSONObjBuilder queryBob;
    queryBob.append("find", NamespaceString::kServerConfigurationNamespace.coll());
    auto filterBob = BSONObjBuilder(queryBob.subobjStart("filter"));
    filterBob.append("_id", multiversion::kParameterName);
    filterBob.done();
    // As part of reading the FCV, we ensure the source node's all_durable timestamp has advanced
    // to at least the timestamp of the last optime that we found in the lastOplogEntryFetcher.
    // When document locking is used, there could be oplog "holes" which would result in
    // inconsistent initial sync data if we didn't do this.
    auto readConcernBob = BSONObjBuilder(queryBob.subobjStart("readConcern"));
    readConcernBob.append("afterClusterTime", lastOpTime.getTimestamp());
    readConcernBob.done();

    _fCVFetcher = std::make_unique<Fetcher>(
        *_attemptExec,
        _syncSource,
        NamespaceString::kServerConfigurationNamespace.dbName(),
        queryBob.obj(),
        [=, this](const StatusWith<mongo::Fetcher::QueryResponse>& response,
                  mongo::Fetcher::NextAction*,
                  mongo::BSONObjBuilder*) mutable {
            _fcvFetcherCallback(response, onCompletionGuard, lastOpTime, beginFetchingOpTime);
        },
        ReadPreferenceSetting::secondaryPreferredMetadata(),
        RemoteCommandRequest::kNoTimeout /* find network timeout */,
        RemoteCommandRequest::kNoTimeout /* getMore network timeout */,
        std::make_unique<DefaultRetryStrategy>(numInitialSyncOplogFindAttempts.load()));
    Status scheduleStatus = _fCVFetcher->schedule();
    if (!scheduleStatus.isOK()) {
        _fCVFetcher.reset();
        onCompletionGuard->setResultAndCancelRemainingWork(lock, scheduleStatus);
        return;
    }
}

void InitialSyncer::_fcvFetcherCallback(const StatusWith<Fetcher::QueryResponse>& result,
                                        std::shared_ptr<OnCompletionGuard> onCompletionGuard,
                                        const OpTime& lastOpTime,
                                        OpTime& beginFetchingOpTime) {
    std::unique_lock<std::mutex> lock(_mutex);
    _setPhase(lock, Phase::kFetchingFCV);

    auto status = _checkForShutdownAndConvertStatus(
        lock, result.getStatus(), "error while getting the remote feature compatibility version");
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    const auto docs = result.getValue().documents;
    if (docs.size() > 1) {
        onCompletionGuard->setResultAndCancelRemainingWork(
            lock,
            Status(ErrorCodes::TooManyMatchingDocuments,
                   str::stream() << "Expected to receive one feature compatibility version "
                                    "document, but received: "
                                 << docs.size() << ". First: " << redact(docs.front())
                                 << ". Last: " << redact(docs.back())));
        return;
    }
    const auto hasDoc = docs.begin() != docs.end();
    if (!hasDoc) {
        onCompletionGuard->setResultAndCancelRemainingWork(
            lock,
            Status(ErrorCodes::IncompatibleServerVersion,
                   "Sync source had no feature compatibility version document"));
        return;
    }

    auto fCVParseSW = FeatureCompatibilityVersionParser::parse(docs.front());
    if (!fCVParseSW.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, fCVParseSW.getStatus());
        return;
    }

    auto version = fCVParseSW.getValue();

    // Changing the featureCompatibilityVersion during initial sync is unsafe.
    // (Generic FCV reference): This FCV check should exist across LTS binary versions.
    if (serverGlobalParams.featureCompatibility.acquireFCVSnapshot().isUpgradingOrDowngrading(
            version)) {
        onCompletionGuard->setResultAndCancelRemainingWork(
            lock,
            Status(ErrorCodes::IncompatibleServerVersion,
                   str::stream() << "Sync source had unsafe feature compatibility version: "
                                 << multiversion::toString(version)));
        return;
    } else {
        // Since we don't guarantee that we always clone the "admin.system.version" collection first
        // and collection/index creation can depend on FCV, we set the in-memory FCV value to match
        // the version on the sync source. We won't persist the FCV on disk nor will we update our
        // minWireVersion until we clone the actual document.
        serverGlobalParams.mutableFCV.setVersion(version);
        serverGlobalParams.featureCompatibility.acquireFCVSnapshot().logFCVWithContext(
            "initialSyncSourceFCV"sv);
    }

    invariant(!result.getValue().documents.empty());
    _scheduleRecordIdsGroupRead(lock, onCompletionGuard, lastOpTime, beginFetchingOpTime);
}

void InitialSyncer::_scheduleRecordIdsGroupRead(
    std::unique_lock<std::mutex>& lock,
    std::shared_ptr<OnCompletionGuard> onCompletionGuard,
    const OpTime& lastOpTime,
    OpTime beginFetchingOpTime) {
    // The in-memory FCV is the sync source's, which _fcvFetcherCallback just installed.
    if (!gFeatureFlagRecordIdsReplicated.isEnabled(
            kNoVersionContext, serverGlobalParams.featureCompatibility.acquireFCVSnapshot())) {
        _startCloningAndFetching(lock,
                                 onCompletionGuard,
                                 lastOpTime,
                                 beginFetchingOpTime,
                                 RecordIdsGroupGrouplessReason::kFeatureDisabled);
        return;
    }

    _setPhase(lock, Phase::kFetchingRecordIdsGroupId);

    // This read follows the beginApplyingTimestamp read of the sync source's oplog, which saw the
    // sync source's lastApplied. So any change to the sync source's membership at or before the
    // beginApplyingTimestamp is visible here. A later change either has an oplog entry that this
    // attempt applies (see _checkBatchAgainstRecordIdsGroup) or, if it happens during cloning, is
    // seen by the recheck after cloning (see _scheduleRecordIdsGroupRecheck).
    auto scheduleStatus = _scheduleRecordIdsGroupIdFetcher(
        lock,
        [=, this](const StatusWith<mongo::Fetcher::QueryResponse>& response,
                  mongo::Fetcher::NextAction*,
                  mongo::BSONObjBuilder*) {
            _recordIdsGroupReadCallback(
                response, onCompletionGuard, lastOpTime, beginFetchingOpTime);
        },
        std::make_unique<DefaultRetryStrategy>(numInitialSyncOplogFindAttempts.load()));
    if (!scheduleStatus.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, scheduleStatus);
        return;
    }
}

Status InitialSyncer::_scheduleRecordIdsGroupIdFetcher(
    WithLock, Fetcher::CallbackFn callback, std::unique_ptr<RetryStrategy> retryStrategy) {
    BSONObj query = BSON("find" << NamespaceString::kDefaultRecordIdsGroupIdNamespace.coll()
                                << "filter" << BSON("_id" << kRecordIdsGroupIdDocId)
                                << ReadConcernArgs::kReadConcernFieldName
                                << ReadConcernArgs::kLocal.toBSONInner());
    _recordIdsGroupIdFetcher =
        std::make_unique<Fetcher>(*_attemptExec,
                                  _syncSource,
                                  NamespaceString::kDefaultRecordIdsGroupIdNamespace.dbName(),
                                  query,
                                  std::move(callback),
                                  ReadPreferenceSetting::secondaryPreferredMetadata(),
                                  RemoteCommandRequest::kNoTimeout /* find network timeout */,
                                  RemoteCommandRequest::kNoTimeout /* getMore network timeout */,
                                  std::move(retryStrategy));
    Status scheduleStatus = _recordIdsGroupIdFetcher->schedule();
    if (!scheduleStatus.isOK()) {
        _recordIdsGroupIdFetcher.reset();
    }
    return scheduleStatus;
}

void InitialSyncer::_recordIdsGroupReadCallback(
    const StatusWith<Fetcher::QueryResponse>& result,
    std::shared_ptr<OnCompletionGuard> onCompletionGuard,
    const OpTime& lastOpTime,
    OpTime beginFetchingOpTime) {
    std::unique_lock<std::mutex> lock(_mutex);
    auto status = _checkForShutdownAndConvertStatus(
        lock,
        result.getStatus(),
        "error while getting the sync source's Replicated RecordIds group");
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    const auto sourceGroup = [&]() -> SourceRecordIdsGroup {
        const auto group = parseSourceRecordIdsGroup(result.getValue());
        if (!group) {
            return RecordIdsGroupGrouplessReason::kSourceGroupless;
        }
        // Transactions this attempt reconstructs or applies from before the beginApplyingTimestamp
        // may predate the group, so their writes would not carry the group's recordIds.
        // TODO SERVER-140071: Once a group cannot be founded while prepared transactions are
        // outstanding, consider comparing against the beginApplyingTimestamp instead.
        if (group->foundingOpTime.getTimestamp() > _transactionsBeginFetchingTimestamp) {
            LOGV2(13823103,
                  "Initial sync will not join the sync source's Replicated RecordIds group because "
                  "it was founded after this attempt's beginFetchingTimestamp",
                  "groupId"_attr = group->groupId,
                  "foundingOpTime"_attr = group->foundingOpTime,
                  "beginFetchingTimestamp"_attr = _transactionsBeginFetchingTimestamp);
            return RecordIdsGroupGrouplessReason::kFoundedAfterBeginFetchingTxnTimestamp;
        }
        return *group;
    }();

    _startCloningAndFetching(lock, onCompletionGuard, lastOpTime, beginFetchingOpTime, sourceGroup);
}

void InitialSyncer::_startCloningAndFetching(std::unique_lock<std::mutex>& lock,
                                             std::shared_ptr<OnCompletionGuard> onCompletionGuard,
                                             const OpTime& lastOpTime,
                                             OpTime beginFetchingOpTime,
                                             const SourceRecordIdsGroup& sourceGroup) {
    if (MONGO_unlikely(initialSyncHangBeforeSplittingControlFlow.shouldFail())) {
        lock.unlock();
        LOGV2(5032000,
              "initial sync - initialSyncHangBeforeSplittingControlFlow fail point "
              "enabled. Blocking until fail point is disabled.");
        while (MONGO_unlikely(initialSyncHangBeforeSplittingControlFlow.shouldFail()) &&
               !_isShuttingDown()) {
            mongo::sleepsecs(1);
        }
        lock.lock();
    }

    // This is where the flow of control starts to split into two parallel tracks:
    // - oplog fetcher
    // - data cloning and applier
    _sharedData = std::make_unique<InitialSyncSharedData>(
        _rollbackChecker->getBaseRBID(),
        _cleanShutdownCheckEnabled,
        _cleanShutdownCheckEnabled ? _cleanShutdownChecker->getBaseCleanShutdownId()
                                   : kNoCleanShutdownId,
        lastOpTime.getTimestamp(),
        _allowedOutageDuration,
        getGlobalServiceContext()->getFastClockSource());
    {
        // The cloners read this when they are constructed, so it must be set before them.
        std::lock_guard<InitialSyncSharedData> sharedDataLock(*_sharedData);
        if (const auto* group = std::get_if<RecordIdsGroupMembership>(&sourceGroup)) {
            _sharedData->setRecordIdsGroup(sharedDataLock, *group);
        } else {
            _sharedData->markRecordIdsGroupless(
                sharedDataLock, std::get<RecordIdsGroupGrouplessReason>(sourceGroup));
        }
    }
    _client = _createClientFn();
    auto fastCountAggregator = std::make_shared<FastCountInitialSyncAggregator>();
    _initialSyncState =
        std::make_unique<InitialSyncState>(std::make_unique<AllDatabaseCloner>(_sharedData.get(),
                                                                               _syncSource,
                                                                               _client.get(),
                                                                               _storage,
                                                                               _workerPool,
                                                                               _summaryStats,
                                                                               fastCountAggregator),
                                           fastCountAggregator);

    // Create oplog applier.
    auto consistencyMarkers = _replicationProcess->getConsistencyMarkers();
    OplogApplier::Options options(OplogApplication::Mode::kInitialSync);
    options.beginApplyingOpTime = lastOpTime;
    _oplogApplier = _dataReplicatorExternalState->makeOplogApplier(_oplogBuffer.get(),
                                                                   &noopOplogApplierObserver,
                                                                   consistencyMarkers,
                                                                   _storage,
                                                                   options,
                                                                   _workerPool);

    _initialSyncState->beginApplyingTimestamp = lastOpTime.getTimestamp();
    _initialSyncState->beginFetchingTimestamp = beginFetchingOpTime.getTimestamp();

    _summaryStats->beginApplyingTimestamp.storeRelaxed(
        _initialSyncState->beginApplyingTimestamp.asULL());
    _summaryStats->beginFetchingTimestamp.storeRelaxed(
        _initialSyncState->beginFetchingTimestamp.asULL());

    invariant(_initialSyncState->beginApplyingTimestamp >=
                  _initialSyncState->beginFetchingTimestamp,
              str::stream() << "beginApplyingTimestamp was less than beginFetchingTimestamp. "
                               "beginApplyingTimestamp: "
                            << _initialSyncState->beginApplyingTimestamp.toBSON()
                            << " beginFetchingTimestamp: "
                            << _initialSyncState->beginFetchingTimestamp.toBSON());

    LOGV2_DEBUG(4431600,
                2,
                "Setting begin applying timestamp and begin fetching timestamp",
                "beginApplyingTimestamp"_attr = _initialSyncState->beginApplyingTimestamp,
                logAttrs(NamespaceString::kRsOplogNamespace),
                "beginFetchingTimestamp"_attr = _initialSyncState->beginFetchingTimestamp);

    const auto configResult = _dataReplicatorExternalState->getCurrentConfig();
    auto status = configResult.getStatus();
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        _initialSyncState.reset();
        return;
    }

    const auto& config = configResult.getValue();
    OplogFetcher::Config oplogFetcherConfig(
        beginFetchingOpTime,
        _syncSource,
        config,
        initialSyncOplogFetcherBatchSize.load(),
        OplogFetcher::RequireFresherSyncSource::kDontRequireFresherSyncSource,
        &_connectionTracker);
    oplogFetcherConfig.startingPoint = OplogFetcher::StartingPoint::kEnqueueFirstDoc;
    _oplogFetcher = (*_createOplogFetcherFn)(
        *_attemptExec,
        std::make_unique<OplogFetcherRestartDecisionInitialSyncer>(
            _sharedData.get(), _opts.oplogFetcherMaxFetcherRestarts),
        _dataReplicatorExternalState.get(),
        [=, this](OplogFetcher::Documents::const_iterator first,
                  OplogFetcher::Documents::const_iterator last,
                  const OplogFetcher::DocumentsInfo& info) {
            return _enqueueDocuments(first, last, info);
        },
        [=, this](const Status& s) { _oplogFetcherCallback(s, onCompletionGuard); },
        std::move(oplogFetcherConfig));

    LOGV2_DEBUG(21178, 2, "Starting OplogFetcher", "oplogFetcher"_attr = _oplogFetcher->toString());

    // _startupComponent is shutdown-aware.
    status = _startupComponent(lock, _oplogFetcher);
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        _initialSyncState->allDatabaseCloner.reset();
        return;
    }

    if (MONGO_unlikely(initialSyncHangBeforeCopyingDatabases.shouldFail())) {
        lock.unlock();
        // This could have been done with a scheduleWorkAt but this is used only by JS tests where
        // we run with multiple threads so it's fine to spin on this thread.
        // This log output is used in js tests so please leave it.
        LOGV2(21179,
              "initial sync - initialSyncHangBeforeCopyingDatabases fail point "
              "enabled. Blocking until fail point is disabled.");
        while (MONGO_unlikely(initialSyncHangBeforeCopyingDatabases.shouldFail()) &&
               !_isShuttingDown()) {
            mongo::sleepsecs(1);
        }
        lock.lock();
    }

    LOGV2_DEBUG(21180,
                2,
                "Starting AllDatabaseCloner",
                "allDatabaseCloner"_attr = _initialSyncState->allDatabaseCloner->toString());

    auto [startClonerFuture, startCloner] =
        _initialSyncState->allDatabaseCloner->runOnExecutorEvent(*_clonerAttemptExec);
    // runOnExecutorEvent ensures the future is not ready unless an error has occurred.
    if (startClonerFuture.isReady()) {
        status = startClonerFuture.getNoThrow();
        invariant(!status.isOK());
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }
    _initialSyncState->allDatabaseClonerFuture =
        std::move(startClonerFuture).onCompletion([this, onCompletionGuard](Status status) mutable {
            // The completion guard must run on the main executor, and never inline.  In unit tests,
            // without the executor call, it would run on the wrong executor.  In both production
            // and in unit tests, if the cloner finishes very quickly, the callback could run
            // in-line and result in self-deadlock.
            std::unique_lock<std::mutex> lock(_mutex);
            auto exec_status = (*_attemptExec)
                                   ->scheduleWork([this, status, onCompletionGuard](
                                                      executor::TaskExecutor::CallbackArgs args) {
                                       _allDatabaseClonerCallback(status, onCompletionGuard);
                                   });
            if (!exec_status.isOK()) {
                onCompletionGuard->setResultAndCancelRemainingWork(lock, exec_status.getStatus());
                // In the shutdown case, it is possible the completion guard will be run
                // from this thread (since the lambda holding another copy didn't schedule).
                // If it does, we will self-deadlock if we're holding the lock, so release it.
                lock.unlock();
            }
            // In unit tests, this reset ensures the completion guard does not run during the
            // destruction of the lambda (which occurs on the wrong executor), except in the
            // shutdown case.
            onCompletionGuard.reset();
        });
    _setPhase(lock, Phase::kCloningData);
    // Capture the cloner executor while still holding the lock. _clonerAttemptExec is an (X)
    // member, so this read is already serialized by running in an _exec callback; reading it into
    // a local before unlocking keeps the access under the lock as well. The raw pointer stays
    // valid past the unlock below because _clonerAttemptExec is only replaced or reset when the
    // current attempt finishes, and attempt completion is gated on every outstanding
    // onCompletionGuard reference being dropped; we are holding one for the lifetime of this
    // function, so the underlying ScopedTaskExecutor cannot be destroyed out from under us.
    auto* clonerAttemptExec = _clonerAttemptExec.get();
    lock.unlock();
    // Start (and therefore finish) the cloners outside the lock.  This ensures onCompletion
    // is not run with the mutex held, which would result in self-deadlock.
    (*clonerAttemptExec)->signalEvent(startCloner);
}

void InitialSyncer::_oplogFetcherCallback(const Status& oplogFetcherFinishStatus,
                                          std::shared_ptr<OnCompletionGuard> onCompletionGuard) {
    std::lock_guard<std::mutex> lock(_mutex);
    _connectionTracker.stopClock();
    LOGV2(21181,
          "Finished fetching oplog during initial sync",
          "oplogFetcherFinishStatus"_attr = redact(oplogFetcherFinishStatus),
          "lastFetched"_attr = _lastFetched.toString());

    auto status = _checkForShutdownAndConvertStatus(
        lock, oplogFetcherFinishStatus, "error fetching oplog during initial sync");

    // When the OplogFetcher completes early (instead of being canceled at shutdown), we log and let
    // our reference to 'onCompletionGuard' go out of scope. Since we know the
    // DatabasesCloner/MultiApplier will still have a reference to it, the actual function within
    // the guard won't be fired yet.
    // It is up to the DatabasesCloner and MultiApplier to determine if they can proceed without any
    // additional data going into the oplog buffer.
    // It is not common for the OplogFetcher to return with an OK status. The only time it returns
    // an OK status is when the 'stopReplProducer' fail point is enabled, which causes the
    // OplogFetcher to ignore the current sync source response and return early.
    if (status.isOK()) {
        LOGV2(21182,
              "Finished fetching oplog fetching early",
              "lastFetched"_attr = _lastFetched.toString());
        return;
    }

    // During normal operation, this call to onCompletion->setResultAndCancelRemainingWork
    // is a no-op because the other thread running the DatabasesCloner or MultiApplier will already
    // have called it with the success/failed status.
    // The OplogFetcher does not finish on its own because of the oplog tailing query it runs on the
    // sync source. The most common OplogFetcher completion status is CallbackCanceled due to either
    // a shutdown request or completion of the data cloning and oplog application phases.
    onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
}

void InitialSyncer::_allDatabaseClonerCallback(
    const Status& databaseClonerFinishStatus,
    std::shared_ptr<OnCompletionGuard> onCompletionGuard) {
    LOGV2(21183,
          "Finished cloning data. Beginning oplog replay",
          "databaseClonerFinishStatus"_attr = redact(databaseClonerFinishStatus));
    _client->shutdownAndDisallowReconnect();

    if (MONGO_unlikely(initialSyncHangAfterDataCloning.shouldFail())) {
        // This could have been done with a scheduleWorkAt but this is used only by JS tests where
        // we run with multiple threads so it's fine to spin on this thread.
        // This log output is used in js tests so please leave it.
        LOGV2(21184,
              "initial sync - initialSyncHangAfterDataCloning fail point "
              "enabled. Blocking until fail point is disabled.");
        while (MONGO_unlikely(initialSyncHangAfterDataCloning.shouldFail()) && !_isShuttingDown()) {
            mongo::sleepsecs(1);
        }
    }

    std::lock_guard<std::mutex> lock(_mutex);
    _client.reset();
    auto status = _checkForShutdownAndConvertStatus(
        lock, databaseClonerFinishStatus, "error cloning databases");
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    // Seed the local replicated fast count stores from data harvested during cloning so that
    // container writes applied during the upcoming oplog scan have a well-defined baseline to
    // converge from.
    _seedFastCountFromInitialSync(lock);

    // Check whether the sync source cleanly shut down while we were cloning before going on to
    // replay the oplog. This is an optimization to fail earlier in initial sync if our sync
    // source did fail. We will check again at the end of initial sync as a final verification.
    if (_cleanShutdownCheckEnabled) {
        status = _scheduleCleanShutdownCheck(lock,
                                             onCompletionGuard,
                                             [this](const std::lock_guard<std::mutex>& lock,
                                                    std::shared_ptr<OnCompletionGuard> guard) {
                                                 _scheduleRecordIdsGroupRecheck(lock, guard);
                                             });
        if (!status.isOK()) {
            onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        }
        return;
    }

    _scheduleRecordIdsGroupRecheck(lock, onCompletionGuard);
}

void InitialSyncer::_cleanShutdownCheckCallback(
    const Status& result,
    std::shared_ptr<OnCompletionGuard> onCompletionGuard,
    CleanShutdownCheckContinuation continuation) {
    std::lock_guard<std::mutex> lock(_mutex);
    auto status = _checkForShutdownAndConvertStatus(
        lock, result, "error while checking sync source for clean shutdowns");

    if (_shouldRetryError(lock, status)) {
        LOGV2_DEBUG(13224504,
                    1,
                    "Retrying clean shutdown check because of network error",
                    "error"_attr = status);
        auto scheduleStatus = _scheduleCleanShutdownCheck(lock, onCompletionGuard, continuation);
        if (!scheduleStatus.isOK()) {
            onCompletionGuard->setResultAndCancelRemainingWork(lock, scheduleStatus);
        }
        return;
    }

    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    continuation(lock, onCompletionGuard);
}

void InitialSyncer::_scheduleRecordIdsGroupRecheck(
    const std::lock_guard<std::mutex>& lock, std::shared_ptr<OnCompletionGuard> onCompletionGuard) {
    const bool joining = [&] {
        std::lock_guard<InitialSyncSharedData> sharedDataLock(*_sharedData);
        return _sharedData->getRecordIdsGroup(sharedDataLock).has_value();
    }();
    if (!joining) {
        _scheduleStopTimestampFetcher(lock, onCompletionGuard);
        return;
    }

    // Like the stopTimestamp fetch, this comes after all the cloning work, so this class retries
    // it for 'initialSyncTransientErrorRetryPeriodSeconds'.
    auto status = _scheduleRecordIdsGroupIdFetcher(
        lock,
        [=, this](const StatusWith<mongo::Fetcher::QueryResponse>& response,
                  mongo::Fetcher::NextAction*,
                  mongo::BSONObjBuilder*) {
            _recordIdsGroupRecheckCallback(response, onCompletionGuard);
        },
        std::make_unique<NoRetryStrategy>());
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
    }
}

void InitialSyncer::_recordIdsGroupRecheckCallback(
    const StatusWith<Fetcher::QueryResponse>& result,
    std::shared_ptr<OnCompletionGuard> onCompletionGuard) {
    std::lock_guard<std::mutex> lock(_mutex);
    auto status = _checkForShutdownAndConvertStatus(
        lock,
        result.getStatus(),
        "error while rechecking the sync source's Replicated RecordIds group");
    if (_shouldRetryError(lock, status)) {
        // A fetcher cannot be replaced from within its own callback, so schedule the retry.
        auto scheduleStatus = (*_attemptExec)
                                  ->scheduleWork([this, onCompletionGuard](
                                                     executor::TaskExecutor::CallbackArgs args) {
                                      std::lock_guard<std::mutex> lock(_mutex);
                                      _scheduleRecordIdsGroupRecheck(lock, onCompletionGuard);
                                  });
        if (scheduleStatus.isOK()) {
            return;
        }
        // Scheduling fails only when shutting down, so fail with the original status.
    }
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    const auto sourceGroup = parseSourceRecordIdsGroup(result.getValue());
    {
        std::lock_guard<InitialSyncSharedData> sharedDataLock(*_sharedData);
        const auto group = _sharedData->getRecordIdsGroup(sharedDataLock);
        if (group && sourceGroup != group) {
            const auto& docs = result.getValue().documents;
            LOGV2(13823102,
                  "Initial sync will not join a Replicated RecordIds group because the sync "
                  "source's membership changed during cloning",
                  "groupId"_attr = group->groupId,
                  "foundingOpTime"_attr = group->foundingOpTime,
                  "sourceDocument"_attr = docs.empty() ? BSONObj() : docs.front());
            _sharedData->markRecordIdsGroupless(
                sharedDataLock, RecordIdsGroupGrouplessReason::kSourceMembershipChanged);
        }
    }

    _scheduleStopTimestampFetcher(lock, onCompletionGuard);
}

void InitialSyncer::_scheduleStopTimestampFetcher(
    const std::lock_guard<std::mutex>& lock, std::shared_ptr<OnCompletionGuard> onCompletionGuard) {
    // Since the stopTimestamp is retrieved after we have done all the work of retrieving collection
    // data, we handle retries within this class by retrying for
    // 'initialSyncTransientErrorRetryPeriodSeconds' (default 24 hours).  This is the same retry
    // strategy used when retrieving collection data, and avoids retrieving all the data and then
    // throwing it away due to a transient network outage.
    auto status = _scheduleLastOplogEntryFetcher(
        lock,
        [=, this](const StatusWith<mongo::Fetcher::QueryResponse>& status,
                  mongo::Fetcher::NextAction*,
                  mongo::BSONObjBuilder*) {
            _lastOplogEntryFetcherCallbackForStopTimestamp(status, onCompletionGuard);
        },
        kInitialSyncerHandlesRetries);
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }
}

void InitialSyncer::_seedFastCountFromInitialSync(WithLock) {
    auto opCtxHolder = cc().makeOperationContext();
    auto* opCtxPtr = opCtxHolder.get();

    // Only seed when this node maintains a replicated fast count.
    if (!isReplicatedFastCountEnabled(opCtxPtr)) {
        return;
    }

    auto entries = _initialSyncState->fastCountAggregator->takeEntries();
    const auto tsStoreTs = _initialSyncState->fastCountAggregator->getTimestampStoreTs();

    LOGV2(12549702,
          "Seeding local replicated fast count stores from initial sync data",
          "numEntries"_attr = entries.size(),
          "timestampStoreTs"_attr = tsStoreTs);

    {
        auto& mgr =
            replicated_fast_count::ReplicatedFastCountManager::get(getGlobalServiceContext());

        // The secondary's local backing stores will not be created otherwise since containers
        // don't get picked up by regular collection cloning.
        massertStatusOK(createInternalFastCountContainers(opCtxPtr,
                                                          NamespaceString::kAdminCommandNamespace,
                                                          ident::kFastCountMetadataStore,
                                                          KeyFormat::String,
                                                          ident::kFastCountMetadataStoreTimestamps,
                                                          KeyFormat::Long,
                                                          /*writeToOplog=*/false));
        mgr.initializeContainerStores(opCtxPtr);

        // The secondary is in INITIAL_SYNC state and rejects regular Write intent. Take a
        // global IX lock with LocalWrite intent so populateFromInitialSync's writes don't
        // trip `canAcceptWritesFor()`.
        Lock::GlobalLock globalLock(
            opCtxPtr,
            MODE_IX,
            Lock::GlobalLockOptions{.explicitIntent =
                                        rss::consensus::IntentRegistry::Intent::LocalWrite});
        mgr.populateFromInitialSync(opCtxPtr, entries, tsStoreTs);
    }
}

Status InitialSyncer::_scheduleCleanShutdownCheck(
    const std::lock_guard<std::mutex>& lk,
    std::shared_ptr<OnCompletionGuard> onCompletionGuard,
    CleanShutdownCheckContinuation continuation) {
    auto scheduleResult = _cleanShutdownChecker->checkForCleanShutdown(
        _initialSyncState->beginApplyingTimestamp,
        [this, onCompletionGuard, continuation](const Status& status) {
            _cleanShutdownCheckCallback(status, onCompletionGuard, continuation);
        });
    if (!scheduleResult.isOK()) {
        return scheduleResult.getStatus();
    }
    _cleanShutdownCheckHandle = scheduleResult.getValue();
    return Status::OK();
}

void InitialSyncer::_lastOplogEntryFetcherCallbackForStopTimestamp(
    const StatusWith<Fetcher::QueryResponse>& result,
    std::shared_ptr<OnCompletionGuard> onCompletionGuard) {
    OpTimeAndWallTime resultOpTimeAndWallTime = {OpTime(), Date_t()};
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _setPhase(lock, Phase::kDeterminingStopTimestamp);

        auto status = _checkForShutdownAndConvertStatus(
            lock, result.getStatus(), "error fetching last oplog entry for stop timestamp");
        if (_shouldRetryError(lock, status)) {
            auto scheduleStatus =
                (*_attemptExec)
                    ->scheduleWork([this,
                                    onCompletionGuard](executor::TaskExecutor::CallbackArgs args) {
                        // It is not valid to schedule the retry from within this callback,
                        // hence we schedule a lambda to schedule the retry.
                        std::lock_guard<std::mutex> lock(_mutex);
                        // Since the stopTimestamp is retrieved after we have done all the
                        // work of retrieving collection data, we handle retries within this
                        // class by retrying for
                        // 'initialSyncTransientErrorRetryPeriodSeconds' (default 24 hours).
                        // This is the same retry strategy used when retrieving collection
                        // data, and avoids retrieving all the data and then throwing it
                        // away due to a transient network outage.
                        auto status = _scheduleLastOplogEntryFetcher(
                            lock,
                            [=, this](const StatusWith<mongo::Fetcher::QueryResponse>& status,
                                      mongo::Fetcher::NextAction*,
                                      mongo::BSONObjBuilder*) {
                                _lastOplogEntryFetcherCallbackForStopTimestamp(status,
                                                                               onCompletionGuard);
                            },
                            kInitialSyncerHandlesRetries);
                        if (!status.isOK()) {
                            onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
                        }
                    });
            if (scheduleStatus.isOK())
                return;
            // If scheduling failed, we're shutting down and cannot retry.
            // So just continue with the original failed status.
        }
        if (!status.isOK()) {
            onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
            return;
        }

        auto&& optimeStatus = parseOpTimeAndWallTime(result);
        if (!optimeStatus.isOK()) {
            onCompletionGuard->setResultAndCancelRemainingWork(lock, optimeStatus.getStatus());
            return;
        }
        resultOpTimeAndWallTime = optimeStatus.getValue();

        // Pass resultOpTimeAndWallTime.opTime to oplog apply as minValid
        _oplogApplier->setMinValid(resultOpTimeAndWallTime.opTime);

        _initialSyncState->stopTimestamp = resultOpTimeAndWallTime.opTime.getTimestamp();
        _summaryStats->stopTimestamp.storeRelaxed(_initialSyncState->stopTimestamp.asULL());

        // If the beginFetchingTimestamp is different from the stopTimestamp, it indicates that
        // there are oplog entries fetched by the oplog fetcher that need to be written to the oplog
        // and/or there are operations that need to be applied.
        if (_initialSyncState->beginFetchingTimestamp != _initialSyncState->stopTimestamp) {
            invariant(_lastApplied.opTime.isNull());
            _checkApplierProgressAndScheduleGetNextApplierBatch(lock, onCompletionGuard);
            return;
        }
    }

    // Oplog at sync source has not advanced since we started cloning databases, so we use the last
    // oplog entry to seed the oplog before checking the rollback ID.
    {
        const auto& documents = result.getValue().documents;
        invariant(!documents.empty());
        const BSONObj oplogSeedDoc = documents.front();
        LOGV2_DEBUG(21185,
                    2,
                    "Inserting oplog seed document",
                    "opTime"_attr = OpTime::parse(oplogSeedDoc),
                    "oplogSeedDocument"_attr = redact(oplogSeedDoc));

        auto opCtx = makeOpCtx();
        // StorageInterface::insertDocument() has to be called outside the lock because we may
        // override its behavior in tests. See InitialSyncerReturnsCallbackCanceledAndDoesNot-
        // ScheduleRollbackCheckerIfShutdownAfterInsertingInsertOplogSeedDocument in
        // initial_syncer_test.cpp
        //
        // Note that the initial seed oplog insertion is not timestamped, this is safe to do as the
        // logic for navigating the oplog is reliant on the timestamp value of the oplog document
        // itself. Additionally, this also prevents confusion in the storage engine as the last
        // insertion can be produced at precisely the stable timestamp, which could lead to invalid
        // data consistency due to the stable timestamp signalling that no operations before or at
        // that point will be rolled back. So transactions shouldn't happen at precisely that point.
        auto status = _storage->insertDocument(opCtx.get(),
                                               NamespaceString::kRsOplogNamespace,
                                               TimestampedBSONObj{oplogSeedDoc},
                                               resultOpTimeAndWallTime.opTime.getTerm());
        if (!status.isOK()) {
            std::lock_guard<std::mutex> lock(_mutex);
            onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
            return;
        }
        const bool orderedCommit = true;
        _storage->oplogDiskLocRegister(
            opCtx.get(), resultOpTimeAndWallTime.opTime.getTimestamp(), orderedCommit);
    }

    std::lock_guard<std::mutex> lock(_mutex);
    _lastApplied = resultOpTimeAndWallTime;
    LOGV2(21186,
          "No need to apply operations",
          "stopTimestamp"_attr = _initialSyncState->stopTimestamp.toBSON());

    // This sets the error in 'onCompletionGuard' and shuts down the OplogFetcher on error.
    _scheduleFinalSourceChecks(lock, onCompletionGuard);
}

void InitialSyncer::_getNextApplierBatchCallback(
    const executor::TaskExecutor::CallbackArgs& callbackArgs,
    std::shared_ptr<OnCompletionGuard> onCompletionGuard) noexcept try {
    std::lock_guard<std::mutex> lock(_mutex);
    auto status =
        _checkForShutdownAndConvertStatus(lock, callbackArgs, "error getting next applier batch");
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    auto batchResult = _getNextApplierBatch(lock);
    if (!batchResult.isOK()) {
        LOGV2_WARNING(21196,
                      "Failure creating next apply batch",
                      "error"_attr = redact(batchResult.getStatus()));
        onCompletionGuard->setResultAndCancelRemainingWork(lock, batchResult.getStatus());
        return;
    }

    std::string logMsg = str::stream()
        << "Initial Syncer is about to apply the next oplog batch of size: "
        << batchResult.getValue().count();
    pauseAtInitialSyncFuzzerSyncronizationPoints(logMsg);

    if (MONGO_unlikely(failInitialSyncBeforeApplyingBatch.shouldFail())) {
        LOGV2(21187,
              "initial sync - failInitialSyncBeforeApplyingBatch fail point enabled. Pausing until "
              "fail point is disabled, then will fail initial sync");
        failInitialSyncBeforeApplyingBatch.pauseWhileSet();
        status = Status(ErrorCodes::CallbackCanceled,
                        "failInitialSyncBeforeApplyingBatch fail point enabled");
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    // Schedule MultiApplier if we have operations to apply.
    const auto& ops = batchResult.getValue().getBatch();
    if (!ops.empty()) {
        _checkBatchAgainstRecordIdsGroup(lock, ops);
        _fetchCount.store(0);
        MultiApplier::MultiApplyFn applyBatchOfOperationsFn = [this](OperationContext* opCtx,
                                                                     std::vector<OplogEntry> ops) {
            return _oplogApplier->applyOplogBatch(opCtx, std::move(ops));
        };
        OpTime lastApplied = ops.back().getOpTime();
        Date_t lastAppliedWall = ops.back().getWallClockTime();

        const auto numOpsInBatch = static_cast<std::uint32_t>(ops.size());
        // The applier skips the entries at or before the beginApplyingTimestamp after writing them
        // to the oplog.
        const auto beginApplyingTimestamp = _initialSyncState->beginApplyingTimestamp;
        const auto numOpsToApply = static_cast<std::uint32_t>(
            std::count_if(ops.begin(), ops.end(), [&](const OplogEntry& op) {
                return op.getOpTime().getTimestamp() > beginApplyingTimestamp;
            }));
        MultiApplier::CallbackFn onCompletionFn = [=, this](const Status& s) {
            return _multiApplierCallback(
                s, {lastApplied, lastAppliedWall}, numOpsInBatch, numOpsToApply, onCompletionGuard);
        };

        _applier = std::make_unique<MultiApplier>(
            *_attemptExec, ops, std::move(applyBatchOfOperationsFn), std::move(onCompletionFn));
        status = _startupComponent(lock, _applier);
        if (!status.isOK()) {
            onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
            return;
        }
        return;
    }

    // If the oplog fetcher is no longer running (completed successfully) and the oplog buffer is
    // empty, we are not going to make any more progress with this initial sync. Report progress so
    // far and return a RemoteResultsUnavailable error.
    if (!_oplogFetcher->isActive()) {
        static constexpr char msg[] =
            "The oplog fetcher is no longer running and we have applied all the oplog entries "
            "in the oplog buffer. Aborting this initial sync attempt";
        LOGV2(21188,
              msg,
              "lastApplied"_attr = _lastApplied.opTime,
              "lastFetched"_attr = _lastFetched,
              "operationsApplied"_attr = _initialSyncState->appliedOps);
        status = Status(ErrorCodes::RemoteResultsUnavailable,
                        str::stream()
                            << msg << ". Last applied: " << _lastApplied.opTime.toString()
                            << ". Last fetched: " << _lastFetched.toString()
                            << ". Number of operations applied: " << _initialSyncState->appliedOps);
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    // If there are no operations at the moment to apply and the oplog fetcher is still waiting on
    // the sync source, we'll check the oplog buffer again in
    // '_opts.getApplierBatchCallbackRetryWait' ms.
    auto when = (*_attemptExec)->now() + _opts.getApplierBatchCallbackRetryWait;
    status = _scheduleWorkAtAndSaveHandle(
        lock,
        when,
        [=, this](const CallbackArgs& args) {
            _getNextApplierBatchCallback(args, onCompletionGuard);
        },
        &_getNextApplierBatchHandle,
        "_getNextApplierBatchCallback");
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }
} catch (const DBException&) {
    // Report exception as an initial syncer failure.
    std::unique_lock<std::mutex> lock(_mutex);
    onCompletionGuard->setResultAndCancelRemainingWork(lock, exceptionToStatus());
}

void InitialSyncer::_checkBatchAgainstRecordIdsGroup(WithLock, const std::vector<OplogEntry>& ops) {
    std::lock_guard<InitialSyncSharedData> sharedDataLock(*_sharedData);
    const auto group = _sharedData->getRecordIdsGroup(sharedDataLock);
    if (!group) {
        return;
    }

    // A new primary that announces a different group, or none, has fenced this group off, so a
    // node that applies its writes cannot join this group.
    auto contradiction = std::find_if(ops.begin(), ops.end(), [&](const OplogEntry& op) {
        return contradictsRecordIdsGroup(op, *group);
    });
    if (contradiction == ops.end()) {
        return;
    }
    LOGV2(13823107,
          "Initial sync will not join a Replicated RecordIds group because a new primary "
          "announced a different one",
          "groupId"_attr = group->groupId,
          "foundingOpTime"_attr = group->foundingOpTime,
          "newPrimaryNoopOpTime"_attr = contradiction->getOpTime(),
          "newPrimaryNoop"_attr = contradiction->getObject());
    _sharedData->markRecordIdsGroupless(sharedDataLock,
                                        RecordIdsGroupGrouplessReason::kNewPrimaryNoopMismatch,
                                        contradiction->getTimestamp());
}

void InitialSyncer::_multiApplierCallback(const Status& multiApplierStatus,
                                          OpTimeAndWallTime lastApplied,
                                          std::uint32_t numOpsInBatch,
                                          std::uint32_t numOpsToApply,
                                          std::shared_ptr<OnCompletionGuard> onCompletionGuard) {
    std::lock_guard<std::mutex> lock(_mutex);
    _setPhase(lock, Phase::kApplyingOplog);

    auto status =
        _checkForShutdownAndConvertStatus(lock, multiApplierStatus, "error applying batch");

    // Set to cause initial sync to fassert instead of restart if applying a batch fails, so that
    // tests can be robust to network errors but not oplog idempotency errors.
    if (MONGO_unlikely(initialSyncFassertIfApplyingBatchFails.shouldFail())) {
        LOGV2(21189, "initialSyncFassertIfApplyingBatchFails fail point enabled");
        fassert(31210, status);
    }

    if (!status.isOK()) {
        LOGV2_ERROR(21199,
                    "Failed to apply batch",
                    "error"_attr = redact(status),
                    "batchLastOpTime"_attr = lastApplied.opTime,
                    "numOpsInBatch"_attr = numOpsInBatch);
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    _initialSyncState->appliedOps += numOpsToApply;
    _initialSyncState->writtenNotAppliedOps += numOpsInBatch - numOpsToApply;
    _summaryStats->appliedOps.set(_initialSyncState->appliedOps);
    _lastApplied = lastApplied;
    const auto lastAppliedOpTime = _lastApplied.opTime;
    _opts.setMyLastOptime(_lastApplied);

    // Update oplog visibility after applying a batch so that while applying transaction oplog
    // entries, the TransactionHistoryIterator can get earlier oplog entries associated with the
    // transaction. Note that setting the oplog visibility timestamp here will be safe even if
    // initial sync was restarted because until initial sync ends, no one else will try to read our
    // oplog. It is also safe even if we tried to read from our own oplog because we never try to
    // read from the oplog before applying at least one batch and therefore setting a value for the
    // oplog visibility timestamp.
    auto opCtx = makeOpCtx();
    const bool orderedCommit = true;
    _storage->oplogDiskLocRegister(opCtx.get(), lastAppliedOpTime.getTimestamp(), orderedCommit);
    _checkApplierProgressAndScheduleGetNextApplierBatch(lock, onCompletionGuard);
}

void InitialSyncer::_rollbackCheckerCheckForRollbackCallback(
    const RollbackChecker::Result& result, std::shared_ptr<OnCompletionGuard> onCompletionGuard) {
    std::lock_guard<std::mutex> lock(_mutex);
    _setPhase(lock, Phase::kCheckingFinalRollback);

    auto status = _checkForShutdownAndConvertStatus(
        lock, result.getStatus(), "error while getting last rollback ID");
    if (_shouldRetryError(lock, status)) {
        LOGV2_DEBUG(
            21190, 1, "Retrying rollback checker because of network error", "error"_attr = status);
        _scheduleRollbackCheckerCheckForRollback(lock, onCompletionGuard);
        return;
    }

    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    auto hasHadRollback = result.getValue();
    if (hasHadRollback) {
        onCompletionGuard->setResultAndCancelRemainingWork(
            lock,
            Status(ErrorCodes::UnrecoverableRollbackError,
                   str::stream() << "Rollback occurred on our sync source " << _syncSource
                                 << " during initial sync"));
        return;
    }

    if (MONGO_unlikely(initialSyncHangBeforeCompletingOplogFetching.shouldFail())) {
        LOGV2(4599500, "initialSyncHangBeforeCompletingOplogFetching fail point enabled");
        initialSyncHangBeforeCompletingOplogFetching.pauseWhileSet();
    }

    // Success!
    onCompletionGuard->setResultAndCancelRemainingWork(lock, _lastApplied);
}

void InitialSyncer::_finishInitialSyncAttempt(const StatusWith<OpTimeAndWallTime>& lastApplied) {
    // Since _finishInitialSyncAttempt can be called from any component's callback function or
    // scheduled task, it is possible that we may not be in a TaskExecutor-managed thread when this
    // function is invoked.
    // For example, if CollectionCloner fails while inserting documents into the
    // CollectionBulkLoader, we will get here via one of CollectionCloner's TaskRunner callbacks
    // which has an active OperationContext bound to the current Client. This would lead to an
    // invariant when we attempt to create a new OperationContext for _tearDown(opCtx).
    // To avoid this, we schedule _finishCallback against the TaskExecutor rather than calling it
    // here synchronously.

    // Unless dismissed, a scope guard will schedule _finishCallback() upon exiting this function.
    // Since it is a requirement that _finishCallback be called outside the lock (which is possible
    // if the task scheduling fails and we have to invoke _finishCallback() synchronously), we
    // declare the scope guard before the lock guard.
    auto result = lastApplied;
    ScopeGuard finishCallbackGuard([this, &result] {
        auto scheduleResult =
            _exec->scheduleWork([=, this](const mongo::executor::TaskExecutor::CallbackArgs&) {
                _finishCallback(result);
            });
        if (!scheduleResult.isOK()) {
            LOGV2_WARNING(21197,
                          "Unable to schedule initial syncer completion task. Running callback on "
                          "current thread",
                          "error"_attr = redact(scheduleResult.getStatus()));
            _finishCallback(result);
        }
    });

    LOGV2(21191, "Initial sync attempt finishing up");

    std::lock_guard<std::mutex> lock(_mutex);

    auto runTime = _initialSyncState ? _initialSyncState->timer.millis() : 0;
    int rollBackId = ReplicationProcess::kUninitializedRollbackId;
    int operationsRetried = 0;
    int totalTimeUnreachableMillis = 0;
    if (_sharedData) {
        std::lock_guard<InitialSyncSharedData> sdLock(*_sharedData);
        rollBackId = _sharedData->getRollBackId();
        operationsRetried = _sharedData->getTotalRetries(sdLock);
        totalTimeUnreachableMillis =
            durationCount<Milliseconds>(_sharedData->getTotalTimeUnreachable(sdLock));
    }

    if (MONGO_unlikely(failAndHangInitialSync.shouldFail())) {
        LOGV2(21193, "failAndHangInitialSync fail point enabled");
        failAndHangInitialSync.pauseWhileSet();
        result = Status(ErrorCodes::InternalError, "failAndHangInitialSync fail point enabled");
    }

    if (result.isOK()) {
        _setPhase(lock, Phase::kComplete);
    }
    // Collect phase durations for stats.
    //
    // On success, Phase::kComplete is the last entry, so each phase's end time is
    // the next phase's start time. The loop stops before kComplete (i < size() - 1),
    // so kComplete itself is not included.
    //
    // On failure, there is no kComplete entry; the last phase's duration runs until now.
    std::vector<std::pair<Phase, int>> phaseDurations;

    for (size_t i = 0; !_phaseTransitions.empty() && i < _phaseTransitions.size() - 1; i++) {
        const auto& [phase, startTime] = _phaseTransitions[i];
        auto endTime = _phaseTransitions[i + 1].second;
        phaseDurations.emplace_back(phase, durationCount<Milliseconds>(endTime - startTime));
    }
    if (!result.isOK() && !_phaseTransitions.empty()) {
        const auto& [phase, startTime] = _phaseTransitions.back();
        const auto now = _exec->now();

        phaseDurations.emplace_back(phase, durationCount<Milliseconds>(now - startTime));
    }

    _stats.initialSyncAttemptInfos.emplace_back(InitialSyncer::InitialSyncAttemptInfo{
        runTime,
        result.getStatus(),
        _syncSource,
        rollBackId,
        operationsRetried,
        totalTimeUnreachableMillis,
        _currentPhase,
        static_cast<unsigned>(time(nullptr) - serverGlobalParams.started),
        std::move(phaseDurations)});
    _summaryStats->totalAttempts.incrementRelaxed();
    _phaseTransitions.clear();


    if (!result.isOK()) {
        // This increments the number of failed attempts for the current initial sync request.
        ++_stats.failedInitialSyncAttempts;
        _summaryStats->failedInitialSyncAttempts.set(_stats.failedInitialSyncAttempts);
        // This increments the number of failed attempts across all initial sync attempts since
        // process startup.
        initial_sync_common_stats::incrementInitialSyncFailedAttemptMetric(
            initial_sync_common_stats::InitialSyncKind::kLogical);
    }

    bool hasRetries = _stats.failedInitialSyncAttempts < _stats.maxFailedInitialSyncAttempts;

    // Capture throughput stats for top level initial sync stats object
    if (_initialSyncState && _initialSyncState->allDatabaseCloner) {
        const auto allDbClonerStats = _initialSyncState->allDatabaseCloner->getStats();
        _stats.approxTotalDataSize = static_cast<std::uint64_t>(allDbClonerStats.dataSize);

        std::uint64_t approxTotalBytesCopied = 0;
        for (auto&& dbClonerStats : allDbClonerStats.databaseStats) {
            for (auto&& collClonerStats : dbClonerStats.collectionStats) {
                approxTotalBytesCopied +=
                    static_cast<std::uint64_t>(collClonerStats.approxBytesCopied);
            }
        }
        _stats.approxTotalBytesCopied = approxTotalBytesCopied;
    }

    initial_sync_common_stats::LogInitialSyncAttemptStats(
        result, hasRetries, _getInitialSyncProgress(lock));

    if (result.isOK()) {
        // Scope guard will invoke _finishCallback().
        return;
    }

    LOGV2_ERROR(21200,
                "Initial sync attempt failed",
                "attemptsLeft"_attr =
                    (_stats.maxFailedInitialSyncAttempts - _stats.failedInitialSyncAttempts),
                "error"_attr = redact(result.getStatus()));

    // An attempt that rewound the beginFetchingTimestamp to the 'initiating set' entry also writes
    // older entries that steady state replication would never send to this node, for example
    // entries written under a feature compatibility version this binary does not support. If the
    // attempt failed after cloning but before applying anything past the beginApplyingTimestamp,
    // those entries may be the cause, so don't rewind for the rest of this initial sync.
    if (_attemptRewoundToInitiatingSet &&
        (_currentPhase == Phase::kDeterminingStopTimestamp ||
         _currentPhase == Phase::kApplyingOplog) &&
        (!_initialSyncState ||
         _lastApplied.opTime.getTimestamp() <= _initialSyncState->beginApplyingTimestamp)) {
        _skipInitiatingSetRewind = true;
        initial_sync_common_stats::incrementInitiatingSetRewindMetric(
            initial_sync_common_stats::InitiatingSetRewindOutcome::kDisabledAfterFailedAttempt);
        LOGV2_WARNING(12195603,
                      "Initial sync attempt failed after rewinding the beginFetchingTimestamp to "
                      "the sync source's 'initiating set' oplog entry; not rewinding it for the "
                      "remaining attempts",
                      "error"_attr = redact(result.getStatus()));
    }

    // Check if need to do more retries.
    if (!hasRetries) {
        LOGV2_FATAL_CONTINUE(21202,
                             "The maximum number of retries have been exhausted for initial sync");

        initial_sync_common_stats::incrementInitialSyncFailureMetric(
            initial_sync_common_stats::InitialSyncKind::kLogical);

        // Scope guard will invoke _finishCallback().
        return;
    }

    _attemptExec = std::make_unique<executor::ScopedTaskExecutor>(
        _exec, Status(ErrorCodes::CallbackCanceled, "Initial Sync Attempt Canceled"));
    _clonerAttemptExec = std::make_unique<executor::ScopedTaskExecutor>(
        _clonerExec, Status(ErrorCodes::CallbackCanceled, "Initial Sync Attempt Canceled"));
    _attemptCanceled = false;
    auto when = (*_attemptExec)->now() + _opts.initialSyncRetryWait;
    auto status = _scheduleWorkAtAndSaveHandle(
        lock,
        when,
        [=, this](const executor::TaskExecutor::CallbackArgs& args) {
            _startInitialSyncAttemptCallback(
                args, _stats.failedInitialSyncAttempts, _stats.maxFailedInitialSyncAttempts);
        },
        &_startInitialSyncAttemptHandle,
        str::stream() << "_startInitialSyncAttemptCallback-" << _stats.failedInitialSyncAttempts);

    if (!status.isOK()) {
        result = status;
        // Scope guard will invoke _finishCallback().
        return;
    }

    // Next initial sync attempt scheduled successfully and we do not need to call _finishCallback()
    // until the next initial sync attempt finishes.
    finishCallbackGuard.dismiss();
}

void InitialSyncer::_finishCallback(StatusWith<OpTimeAndWallTime> lastApplied) {
    // After running callback function, clear '_onCompletion' to release any resources that might be
    // held by this function object.
    // '_onCompletion' must be moved to a temporary copy and destroyed outside the lock in case
    // there is any logic that's invoked at the function object's destruction that might call into
    // this InitialSyncer. 'onCompletion' must be destroyed outside the lock and this should happen
    // before we transition the state to Complete.
    decltype(_onCompletion) onCompletion;
    {
        std::lock_guard<std::mutex> lock(_mutex);
        auto opCtx = makeOpCtx();
        _tearDown(lock, opCtx.get(), lastApplied);
        invariant(_onCompletion);
        std::swap(_onCompletion, onCompletion);
    }

    if (MONGO_unlikely(initialSyncHangBeforeFinish.shouldFail())) {
        // This log output is used in js tests so please leave it.
        LOGV2(21194,
              "initial sync - initialSyncHangBeforeFinish fail point "
              "enabled. Blocking until fail point is disabled.");
        while (MONGO_unlikely(initialSyncHangBeforeFinish.shouldFail()) && !_isShuttingDown()) {
            mongo::sleepsecs(1);
        }
    }

    // Any _retryingOperation is no longer active.  This must be done before signalling state
    // Complete.
    _retryingOperation = boost::none;

    // Completion callback must be invoked outside mutex.
    try {
        onCompletion(lastApplied);
    } catch (...) {
        LOGV2_WARNING(21198,
                      "Initial syncer finish callback threw exception",
                      "error"_attr = redact(exceptionToStatus()));
    }

    // Destroy the remaining reference to the completion callback before we transition the state to
    // Complete so that callers can expect any resources bound to '_onCompletion' to be released
    // before InitialSyncer::join() returns.
    onCompletion = {};

    {
        std::lock_guard<std::mutex> lock(_mutex);
        invariant(_state != State::kComplete);
        _state = State::kComplete;
        _stateCondition.notify_all();

        // Clear the initial sync progress after an initial sync attempt has been successfully
        // completed.
        if (lastApplied.isOK() && !MONGO_unlikely(skipClearInitialSyncState.shouldFail())) {
            _initialSyncState.reset();
        }

        // Destroy shared references to executors.
        _attemptExec = nullptr;
        _clonerAttemptExec = nullptr;
        _clonerExec = nullptr;
        _exec = nullptr;
    }

    if (MONGO_unlikely(initialSyncHangAfterFinish.shouldFail())) {
        LOGV2(5825800,
              "initial sync finished - initialSyncHangAfterFinish fail point "
              "enabled. Blocking until fail point is disabled.");
        while (MONGO_unlikely(initialSyncHangAfterFinish.shouldFail()) && !_isShuttingDown()) {
            mongo::sleepsecs(1);
        }
    }
}

Status InitialSyncer::_scheduleLastOplogEntryFetcher(
    WithLock lk, Fetcher::CallbackFn callback, LastOplogEntryFetcherRetryStrategy retryStrategy) {
    BSONObj query =
        BSON("find" << NamespaceString::kRsOplogNamespace.coll() << "sort" << BSON("$natural" << -1)
                    << "limit" << 1 << ReadConcernArgs::kReadConcernFieldName
                    << ReadConcernArgs::kLocal.toBSONInner());

    std::unique_ptr<mongo::RetryStrategy> retryStrategyPtr;
    if (retryStrategy == kFetcherHandlesRetries) {
        retryStrategyPtr =
            std::make_unique<DefaultRetryStrategy>(numInitialSyncOplogFindAttempts.load());
    } else {
        retryStrategyPtr = std::make_unique<NoRetryStrategy>();
    }

    _lastOplogEntryFetcher =
        std::make_unique<Fetcher>(*_attemptExec,
                                  _syncSource,
                                  NamespaceString::kRsOplogNamespace.dbName(),
                                  query,
                                  callback,
                                  ReadPreferenceSetting::secondaryPreferredMetadata(),
                                  RemoteCommandRequest::kNoTimeout /* find network timeout */,
                                  RemoteCommandRequest::kNoTimeout /* getMore network timeout */,
                                  std::move(retryStrategyPtr));
    Status scheduleStatus = _lastOplogEntryFetcher->schedule();
    if (!scheduleStatus.isOK()) {
        _lastOplogEntryFetcher.reset();
    }

    return scheduleStatus;
}

void InitialSyncer::_checkApplierProgressAndScheduleGetNextApplierBatch(
    const std::lock_guard<std::mutex>& lock, std::shared_ptr<OnCompletionGuard> onCompletionGuard) {
    // We should check our current state because shutdown() could have been called before
    // we re-acquired the lock.
    if (_isShuttingDown(lock)) {
        onCompletionGuard->setResultAndCancelRemainingWork(
            lock,
            Status(ErrorCodes::CallbackCanceled,
                   "failed to schedule applier to check for "
                   "rollback: initial syncer is shutting down"));
        return;
    }

    // Basic sanity check on begin/stop timestamps.
    if (_initialSyncState->beginApplyingTimestamp > _initialSyncState->stopTimestamp) {
        static constexpr char msg[] = "Possible rollback on sync source";
        LOGV2_ERROR(21201,
                    msg,
                    "syncSource"_attr = _syncSource,
                    "stopTimestamp"_attr = _initialSyncState->stopTimestamp.toBSON(),
                    "beginApplyingTimestamp"_attr =
                        _initialSyncState->beginApplyingTimestamp.toBSON());
        onCompletionGuard->setResultAndCancelRemainingWork(
            lock,
            Status(ErrorCodes::OplogOutOfOrder,
                   str::stream() << msg << " " << _syncSource.toString() << ". Currently at "
                                 << _initialSyncState->stopTimestamp.toBSON() << ". Started at "
                                 << _initialSyncState->beginApplyingTimestamp.toBSON()));
        return;
    }

    if (_lastApplied.opTime.isNull()) {
        // Check if any ops occurred while cloning or any ops need to be fetched.
        invariant(_initialSyncState->beginFetchingTimestamp < _initialSyncState->stopTimestamp);
        LOGV2(21195,
              "Writing to the oplog and applying operations until stopTimestamp before initial "
              "sync can complete",
              "stopTimestamp"_attr = _initialSyncState->stopTimestamp.toBSON(),
              "beginFetchingTimestamp"_attr = _initialSyncState->beginFetchingTimestamp.toBSON(),
              "beginApplyingTimestamp"_attr = _initialSyncState->beginApplyingTimestamp.toBSON());
        // Fall through to scheduling _getNextApplierBatchCallback().
    } else if (_lastApplied.opTime.getTimestamp() >= _initialSyncState->stopTimestamp) {
        // Check the sync source for rollback if we have applied far enough to be consistent.
        invariant(!_lastApplied.opTime.getTimestamp().isNull());
        _scheduleFinalSourceChecks(lock, onCompletionGuard);
        return;
    }

    // Get another batch to apply.
    // _scheduleWorkAndSaveHandle() is shutdown-aware.
    auto status = _scheduleWorkAndSaveHandle(
        lock,
        [=, this](const executor::TaskExecutor::CallbackArgs& args) {
            return _getNextApplierBatchCallback(args, onCompletionGuard);
        },
        &_getNextApplierBatchHandle,
        "_getNextApplierBatchCallback");
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }
}

void InitialSyncer::_scheduleFinalSourceChecks(
    const std::lock_guard<std::mutex>& lock, std::shared_ptr<OnCompletionGuard> onCompletionGuard) {
    // The rollback ID only moves on an unclean shutdown of the sync source, so check first that it
    // did not cleanly shut down either, which leaves the rollback ID alone but can still have
    // rolled back writes this attempt cloned.
    if (_cleanShutdownCheckEnabled) {
        _setPhase(lock, Phase::kCheckingSourceCleanShutdown);
        auto status =
            _scheduleCleanShutdownCheck(lock,
                                        onCompletionGuard,
                                        [this](const std::lock_guard<std::mutex>& lock,
                                               std::shared_ptr<OnCompletionGuard> guard) {
                                            _scheduleRollbackCheckerCheckForRollback(lock, guard);
                                        });
        if (!status.isOK()) {
            onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        }
        return;
    }

    _scheduleRollbackCheckerCheckForRollback(lock, onCompletionGuard);
}

void InitialSyncer::_scheduleRollbackCheckerCheckForRollback(
    const std::lock_guard<std::mutex>& lock, std::shared_ptr<OnCompletionGuard> onCompletionGuard) {
    // We should check our current state because shutdown() could have been called before
    // we re-acquired the lock.
    if (_isShuttingDown(lock)) {
        onCompletionGuard->setResultAndCancelRemainingWork(
            lock,
            Status(ErrorCodes::CallbackCanceled,
                   "failed to schedule rollback checker to check "
                   "for rollback: initial syncer is shutting "
                   "down"));
        return;
    }

    auto scheduleResult =
        _rollbackChecker->checkForRollback([=, this](const RollbackChecker::Result& result) {
            _rollbackCheckerCheckForRollbackCallback(result, onCompletionGuard);
        });

    auto status = scheduleResult.getStatus();
    if (!status.isOK()) {
        onCompletionGuard->setResultAndCancelRemainingWork(lock, status);
        return;
    }

    _getLastRollbackIdHandle = scheduleResult.getValue();
    return;
}

bool InitialSyncer::_shouldRetryError(WithLock lk, Status status) {
    if (ErrorCodes::isRetriableError(status)) {
        std::lock_guard<InitialSyncSharedData> sharedDataLock(*_sharedData);
        return _sharedData->shouldRetryOperation(sharedDataLock, &_retryingOperation);
    }
    // The status was OK or some error other than a retriable error, so clear the retriable error
    // state and indicate that we should not retry.
    _clearRetriableError(lk);
    return false;
}

void InitialSyncer::_clearRetriableError(WithLock lk) {
    _retryingOperation = boost::none;
}

Status InitialSyncer::_checkForShutdownAndConvertStatus(
    WithLock lk,
    const executor::TaskExecutor::CallbackArgs& callbackArgs,
    const std::string& message) {
    return _checkForShutdownAndConvertStatus(lk, callbackArgs.status, message);
}

Status InitialSyncer::_checkForShutdownAndConvertStatus(WithLock lk,
                                                        const Status& status,
                                                        const std::string& message) {

    if (_isShuttingDown(lk)) {
        return Status(ErrorCodes::CallbackCanceled, message + ": initial syncer is shutting down");
    }

    return status.withContext(message);
}

Status InitialSyncer::_scheduleWorkAndSaveHandle(WithLock lk,
                                                 executor::TaskExecutor::CallbackFn work,
                                                 executor::TaskExecutor::CallbackHandle* handle,
                                                 const std::string& name) {
    invariant(handle);
    if (_isShuttingDown(lk)) {
        return Status(ErrorCodes::CallbackCanceled,
                      str::stream() << "failed to schedule work " << name
                                    << ": initial syncer is shutting down");
    }
    auto result = (*_attemptExec)->scheduleWork(std::move(work));
    if (!result.isOK()) {
        return result.getStatus().withContext(str::stream() << "failed to schedule work " << name);
    }
    *handle = result.getValue();
    return Status::OK();
}

Status InitialSyncer::_scheduleWorkAtAndSaveHandle(WithLock lk,
                                                   Date_t when,
                                                   executor::TaskExecutor::CallbackFn work,
                                                   executor::TaskExecutor::CallbackHandle* handle,
                                                   const std::string& name) {
    invariant(handle);
    if (_isShuttingDown(lk)) {
        return Status(ErrorCodes::CallbackCanceled,
                      str::stream() << "failed to schedule work " << name << " at "
                                    << when.toString() << ": initial syncer is shutting down");
    }
    auto result = (*_attemptExec)->scheduleWorkAt(when, std::move(work));
    if (!result.isOK()) {
        return result.getStatus().withContext(str::stream() << "failed to schedule work " << name
                                                            << " at " << when.toString());
    }
    *handle = result.getValue();
    return Status::OK();
}

void InitialSyncer::_cancelHandle(WithLock lk, executor::TaskExecutor::CallbackHandle handle) {
    if (!handle) {
        return;
    }
    (*_attemptExec)->cancel(handle);
}

template <typename Component>
Status InitialSyncer::_startupComponent(WithLock lk, Component& component) {
    // It is necessary to check if shutdown or attempt cancelling happens before starting a
    // component; otherwise the component may call a callback function in line which will
    // cause a deadlock when the callback attempts to obtain the initial syncer mutex.
    if (_isShuttingDown(lk) || _attemptCanceled) {
        component.reset();
        if (_isShuttingDown(lk)) {
            return Status(ErrorCodes::CallbackCanceled,
                          "initial syncer shutdown while trying to call startup() on component");
        } else {
            return Status(
                ErrorCodes::CallbackCanceled,
                "initial sync attempt canceled while trying to call startup() on component");
        }
    }
    auto status = component->startup();
    if (!status.isOK()) {
        component.reset();
    }
    return status;
}

template <typename Component>
void InitialSyncer::_shutdownComponent(WithLock lk, Component& component) {
    if (!component) {
        return;
    }
    component->shutdown();
}

StatusWith<OplogApplierBatch> InitialSyncer::_getNextApplierBatch(WithLock lk) {
    // If the fail-point is active, delay the apply batch by returning an empty batch so that
    // _getNextApplierBatchCallback() will reschedule itself at a later time.
    // See InitialSyncerInterface::Options::getApplierBatchCallbackRetryWait.
    if (MONGO_unlikely(rsSyncApplyStop.shouldFail())) {
        return OplogApplierBatch();
    }

    // Obtain next batch of operations from OplogApplier.
    auto opCtx = makeOpCtx();
    OplogApplier::BatchLimits batchLimits;
    batchLimits.bytes = replBatchLimitBytes.load();
    batchLimits.ops = getBatchLimitOplogEntries();
    // We want a batch boundary after the beginApplyingTimestamp, to make sure all oplog entries
    // that are part of a transaction before that timestamp are written out before we start applying
    // entries after them.  This is because later entries may be commit or prepare and thus
    // expect to read the partial entries from the oplog.
    batchLimits.forceBatchBoundaryAfter = _initialSyncState->beginApplyingTimestamp;
    return _oplogApplier->getNextApplierBatch(opCtx.get(), batchLimits);
}

StatusWith<HostAndPort> InitialSyncer::_chooseSyncSource(WithLock lk) {
    auto syncSource = _opts.syncSourceSelector->chooseNewSyncSource(_lastFetched);
    if (syncSource.empty()) {
        return Status{ErrorCodes::InvalidSyncSource,
                      str::stream() << "No valid sync source available. Our last fetched optime: "
                                    << _lastFetched.toString()};
    }
    return syncSource;
}

Status InitialSyncer::_enqueueDocuments(OplogFetcher::Documents::const_iterator begin,
                                        OplogFetcher::Documents::const_iterator end,
                                        const OplogFetcher::DocumentsInfo& info) {
    if (info.toApplyDocumentCount == 0) {
        return Status::OK();
    }

    if (_isShuttingDown()) {
        return Status::OK();
    }

    invariant(_oplogBuffer);

    // Buffer docs for later application.
    OplogBuffer::Cost cost{info.toApplyDocumentBytes, info.toApplyDocumentCount};
    _oplogApplier->enqueue(makeOpCtx().get(), begin, end, cost);

    _lastFetched = info.lastDocument;

    // TODO SERVER-124475: updates metrics with "info".
    return Status::OK();
}

BSONObj InitialSyncer::Stats::toBSON() const {
    BSONObjBuilder bob;
    append(&bob);
    return bob.obj();
}

void InitialSyncer::Stats::append(BSONObjBuilder* builder) const {
    builder->appendNumber("failedInitialSyncAttempts",
                          static_cast<long long>(failedInitialSyncAttempts));
    builder->appendNumber("maxFailedInitialSyncAttempts",
                          static_cast<long long>(maxFailedInitialSyncAttempts));
    builder->append("totalAttempts", static_cast<long long>(initialSyncAttemptInfos.size()));

    long long elapsedMillis = 0;
    auto e = exec.lock();
    if (initialSyncStart != Date_t()) {
        builder->appendDate("initialSyncStart", initialSyncStart);
        auto elapsedDurationEnd = e ? e->now() : Date_t::now();
        if (initialSyncEnd != Date_t()) {
            builder->appendDate("initialSyncEnd", initialSyncEnd);
            elapsedDurationEnd = initialSyncEnd;
        }
        elapsedMillis = duration_cast<Milliseconds>(elapsedDurationEnd - initialSyncStart).count();
        builder->appendNumber("totalInitialSyncElapsedMillis", elapsedMillis);
    }

    double bytesPerSecond = 0.0;
    if (elapsedMillis > 0 && approxTotalBytesCopied > 0) {
        bytesPerSecond = (static_cast<double>(approxTotalBytesCopied) * 1000.0) /
            static_cast<double>(elapsedMillis);
    }
    builder->append("bytesPerSecond", bytesPerSecond);

    BSONArrayBuilder arrBuilder(builder->subarrayStart("initialSyncAttempts"));
    for (unsigned int i = 0; i < initialSyncAttemptInfos.size(); ++i) {
        arrBuilder.append(initialSyncAttemptInfos[i].toBSON());
    }
    arrBuilder.doneFast();
}

BSONObj InitialSyncSummaryStats::getReport() const {
    BSONObjBuilder bob;
    bob.append("method", "logical");
    bob.appendNumber("failedInitialSyncAttempts", (long long)failedInitialSyncAttempts.get());
    bob.appendNumber("maxFailedInitialSyncAttempts", (long long)maxFailedInitialSyncAttempts.get());
    bob.appendNumber("totalAttempts", totalAttempts.get());

    auto start = initialSyncStart.loadRelaxed();
    long long elapsedMillis = 0;
    if (start != Date_t()) {
        bob.appendDate("initialSyncStart", start);
        auto end = initialSyncEnd.loadRelaxed();
        auto elapsedDurationEnd = (end != Date_t()) ? end : Date_t::now();
        if (end != Date_t()) {
            bob.appendDate("initialSyncEnd", end);
        }
        elapsedMillis = duration_cast<Milliseconds>(elapsedDurationEnd - start).count();
        bob.appendNumber("totalInitialSyncElapsedMillis", elapsedMillis);
    }

    bob.appendNumber("phase", phase.loadRelaxed());

    auto totalDataSize = (long long)approxTotalDataSize.get();
    auto totalBytesCopied = approxTotalBytesCopied.get();
    bob.appendNumber("approxTotalDataSize", totalDataSize);
    bob.appendNumber("approxTotalBytesCopied", totalBytesCopied);
    if (totalBytesCopied > 0 && elapsedMillis > 0) {
        const auto downloadRate =
            static_cast<double>(elapsedMillis) / static_cast<double>(totalBytesCopied);
        const auto remainingEstimatedMillis =
            downloadRate * static_cast<double>(totalDataSize - totalBytesCopied);
        bob.appendNumber("remainingInitialSyncEstimatedMillis",
                         static_cast<long long>(remainingEstimatedMillis));
    }

    bob.appendNumber("appliedOps", (long long)appliedOps.get());

    auto beginApplying = beginApplyingTimestamp.loadRelaxed();
    if (beginApplying) {
        bob.append("initialSyncOplogStart", Timestamp(beginApplying));
    }
    auto beginFetching = beginFetchingTimestamp.loadRelaxed();
    if (beginFetching && beginFetching != beginApplying) {
        bob.append("initialSyncOplogFetchingStart", Timestamp(beginFetching));
    }
    auto stop = stopTimestamp.loadRelaxed();
    if (stop) {
        bob.append("initialSyncOplogEnd", Timestamp(stop));
    }

    {
        BSONObjBuilder dbsBuilder(bob.subobjStart("databases"));
        dbsBuilder.appendNumber("databasesToClone", (long long)databasesToClone.get());
        dbsBuilder.appendNumber("databasesCloned", (long long)databasesCloned.get());
        dbsBuilder.appendNumber("collectionsToClone", collectionsToClone.get());
        dbsBuilder.appendNumber("collectionsCloned", collectionsCloned.get());
        dbsBuilder.doneFast();
    }

    return bob.obj();
}

std::string_view InitialSyncer::phaseToString(Phase phase) {
    switch (phase) {
        case Phase::kNotStarted:
            return "notStarted"sv;
        case Phase::kInitializing:
            return "initializing"sv;
        case Phase::kSelectingSyncSource:
            return "selectingSyncSource"sv;
        case Phase::kPreparingStorage:
            return "preparingStorage"sv;
        case Phase::kCheckingSourceRollback:
            return "checkingSourceRollback"sv;
        case Phase::kCheckingSourceCleanShutdown:
            return "checkingSourceCleanShutdown"sv;
        case Phase::kDeterminingStartOpTime:
            return "determiningStartOpTime"sv;
        case Phase::kFetchingFCV:
            return "fetchingFCV"sv;
        case Phase::kFetchingRecordIdsGroupId:
            return "fetchingRecordIdsGroupId"sv;
        case Phase::kCloningData:
            return "cloningData"sv;
        case Phase::kDeterminingStopTimestamp:
            return "determiningStopTimestamp"sv;
        case Phase::kApplyingOplog:
            return "applyingOplog"sv;
        case Phase::kCheckingFinalRollback:
            return "checkingFinalRollback"sv;
        case Phase::kComplete:
            return "complete"sv;
    }
    MONGO_UNREACHABLE;
}

BSONObj InitialSyncer::InitialSyncAttemptInfo::toBSON() const {
    BSONObjBuilder bob;
    append(&bob);
    return bob.obj();
}

void InitialSyncer::InitialSyncAttemptInfo::append(BSONObjBuilder* builder) const {
    builder->appendNumber("durationMillis", durationMillis);
    builder->append("status", status.toString());
    builder->append("syncSource", syncSource.toString());
    if (rollBackId >= 0) {
        builder->append("rollBackId", rollBackId);
    }
    builder->append("operationsRetried", operationsRetried);
    builder->append("totalTimeUnreachableMillis", totalTimeUnreachableMillis);
    builder->append("phase", InitialSyncer::phaseToString(phase));
    builder->appendNumber("nodeUptimeSecs", static_cast<long long>(nodeUptimeSecs));
    {
        BSONArrayBuilder arr(builder->subarrayStart("phaseDurations"));
        for (const auto& [entryPhase, durationMs] : phaseDurations) {
            BSONObjBuilder entry(arr.subobjStart());
            entry.append("phase", InitialSyncer::phaseToString(entryPhase));
            entry.appendNumber("durationMillis", durationMs);
        }
    }
}

bool InitialSyncer::OplogFetcherRestartDecisionInitialSyncer::shouldContinue(OplogFetcher* fetcher,
                                                                             Status status) {
    if (ErrorCodes::isRetriableError(status)) {
        std::lock_guard<InitialSyncSharedData> lk(*_sharedData);
        return _sharedData->shouldRetryOperation(lk, &_retryingOperation);
    }
    // A non-network error occured, so clear any network error and use the default restart
    // strategy.
    _retryingOperation = boost::none;
    return _defaultDecision.shouldContinue(fetcher, status);
}

void InitialSyncer::OplogFetcherRestartDecisionInitialSyncer::fetchSuccessful(
    OplogFetcher* fetcher) {
    _retryingOperation = boost::none;
    _defaultDecision.fetchSuccessful(fetcher);
}

void InitialSyncer::_setPhase(WithLock, Phase phase) {
    if (_currentPhase == phase) {
        return;
    }
    _currentPhase = phase;
    _summaryStats->phase.storeRelaxed(static_cast<int>(phase));
    _phaseTransitions.emplace_back(phase, _exec->now());
}
}  // namespace repl
}  // namespace mongo
