// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0


#pragma once

#include "mongo/base/counter.h"
#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/timestamp.h"
#include "mongo/client/dbclient_connection.h"
#include "mongo/client/fetcher.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/repl/data_replicator_external_state.h"
#include "mongo/db/repl/initial_sync/callback_completion_guard.h"
#include "mongo/db/repl/initial_sync/clean_shutdown_checker.h"
#include "mongo/db/repl/initial_sync/initial_sync_shared_data.h"
#include "mongo/db/repl/initial_sync/initial_syncer_interface.h"
#include "mongo/db/repl/multiapplier.h"
#include "mongo/db/repl/oplog_applier.h"
#include "mongo/db/repl/oplog_buffer.h"
#include "mongo/db/repl/oplog_connection_stats.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/repl/oplog_fetcher.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/replication_process.h"
#include "mongo/db/repl/rollback_checker.h"
#include "mongo/db/repl/storage_interface.h"
#include "mongo/db/repl/sync_source_selector.h"
#include "mongo/dbtests/mock/mock_dbclient_connection.h"
#include "mongo/executor/scoped_task_executor.h"
#include "mongo/executor/task_executor.h"
#include "mongo/platform/atomic.h"
#include "mongo/stdx/condition_variable.h"
#include "mongo/util/concurrency/thread_pool.h"
#include "mongo/util/concurrency/with_lock.h"
#include "mongo/util/duration.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/modules.h"
#include "mongo/util/net/hostandport.h"
#include "mongo/util/system_tick_source.h"
#include "mongo/util/time_support.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <boost/move/utility_core.hpp>

namespace mongo {

namespace [[MONGO_MOD_PUBLIC]] repl {
// Failpoint which causes the initial sync function to hang before copying databases.
extern FailPoint initialSyncHangBeforeCopyingDatabases;

// Failpoint which stops the applier.
extern FailPoint rsSyncApplyStop;

}  // namespace repl

namespace repl {

struct InitialSyncState;
struct MemberState;
class ReplicationProcess;
class StorageInterface;

/**
 * Lock-free summary stats for initial sync progress reporting.
 * All fields are atomic. Written by InitialSyncer and the cloner hierarchy under their
 * respective mutexes; read without any lock by getInitialSyncProgressSummary().
 */
struct InitialSyncSummaryStats {
    // InitialSyncer-owned fields:
    Atomic64Metric failedInitialSyncAttempts;
    Atomic64Metric maxFailedInitialSyncAttempts;
    Counter64 totalAttempts;
    Atomic<Date_t> initialSyncStart;
    Atomic<Date_t> initialSyncEnd;
    Atomic<int> phase{0};  // Phase enum stored as int; cast to int only at write, to Phase at read.
    Atomic64Metric appliedOps;
    Atomic<unsigned long long> beginApplyingTimestamp{0};
    Atomic<unsigned long long> beginFetchingTimestamp{0};
    Atomic<unsigned long long> stopTimestamp{0};

    // AllDatabaseCloner-owned fields:
    Atomic64Metric approxTotalDataSize;
    Counter64 approxTotalBytesCopied;  // Rolling counter from collection cloners.
    Atomic64Metric databasesToClone;
    Atomic64Metric databasesCloned;
    Counter64 collectionsToClone;
    Counter64 collectionsCloned;

    BSONObj getReport() const;
};

/**
 * The initial syncer provides services to keep collection in sync by replicating
 * changes via an oplog source to the local system storage.
 *
 * This class will use existing machinery like the Executor to schedule work and
 * network tasks, as well as provide serial access and synchronization of state.
 *
 *
 * Entry Points:
 *      -- startup: Start initial sync.
 */
class [[MONGO_MOD_PRIVATE]] InitialSyncer : public InitialSyncerInterface {
    InitialSyncer(const InitialSyncer&) = delete;
    InitialSyncer& operator=(const InitialSyncer&) = delete;

public:
    /**
     * Callback completion guard for initial syncer.
     */
    using OnCompletionGuard = CallbackCompletionGuard<StatusWith<OpTimeAndWallTime>>;

    /**
     * Represents the high-level phase of a logical initial sync attempt.
     * The string representation of each enumerator is what appears in BSON output and log 21192.
     */
    enum class Phase {
        kNotStarted,
        kInitializing,
        kSelectingSyncSource,
        kPreparingStorage,
        kCheckingSourceRollback,
        kCheckingSourceCleanShutdown,
        kDeterminingStartOpTime,
        kFetchingFCV,
        kFetchingRecordIdsGroupId,
        kCloningData,
        kDeterminingStopTimestamp,
        kApplyingOplog,
        kCheckingFinalRollback,
        kComplete,
    };

    static std::string_view phaseToString(Phase phase);

    struct InitialSyncAttemptInfo {
        int durationMillis;
        Status status;
        HostAndPort syncSource;
        int rollBackId;
        int operationsRetried;
        int totalTimeUnreachableMillis;
        Phase phase;
        unsigned nodeUptimeSecs;
        std::vector<std::pair<Phase, int>> phaseDurations;  // {phase, durationMillis}

        BSONObj toBSON() const;
        void append(BSONObjBuilder* builder) const;
    };

    class [[MONGO_MOD_PRIVATE]] OplogFetcherRestartDecisionInitialSyncer
        : public OplogFetcher::OplogFetcherRestartDecision {

    public:
        OplogFetcherRestartDecisionInitialSyncer(InitialSyncSharedData* sharedData,
                                                 std::size_t maxFetcherRestarts)
            : _sharedData(sharedData), _defaultDecision(maxFetcherRestarts) {};

        bool shouldContinue(OplogFetcher* fetcher, Status status) final;

        void fetchSuccessful(OplogFetcher* fetcher) final;

    private:
        InitialSyncSharedData* _sharedData;

        // We delegate to the default strategy when it's a non-network error.
        OplogFetcher::OplogFetcherRestartDecisionDefault _defaultDecision;

        // The operation, if any, currently being retried because of a network error.
        InitialSyncSharedData::RetryableOperation _retryingOperation;
    };

    struct Stats {
        std::uint32_t failedInitialSyncAttempts{0};
        std::uint32_t maxFailedInitialSyncAttempts{0};

        std::uint64_t approxTotalDataSize{0};
        std::uint64_t approxTotalBytesCopied{0};

        Date_t initialSyncStart;
        Date_t initialSyncEnd;
        std::vector<InitialSyncer::InitialSyncAttemptInfo> initialSyncAttemptInfos;
        std::weak_ptr<executor::TaskExecutor> exec;

        BSONObj toBSON() const;
        void append(BSONObjBuilder* builder) const;
    };

    InitialSyncer(InitialSyncerInterface::Options opts,
                  std::unique_ptr<DataReplicatorExternalState> dataReplicatorExternalState,
                  ThreadPool* workerPool,
                  StorageInterface* storage,
                  ReplicationProcess* replicationProcess,
                  const OnCompletionFn& onCompletion);

    ~InitialSyncer() override;

    /**
     * Returns true if an initial sync is currently running or in the process of shutting down.
     */
    bool isActive() const;

    std::string getInitialSyncMethod() const final;

    bool allowLocalDbAccess() const final {
        return true;
    }

    Status startup(OperationContext* opCtx, std::uint32_t maxAttempts) noexcept final;

    Status shutdown() final;

    void join() final;

    BSONObj getInitialSyncProgress() const final;

    BSONObj getInitialSyncProgressSummary() const final;

    void cancelCurrentAttempt() final;

    /**
     *
     * Overrides how the initial syncer creates the client.
     *
     * For testing only
     */
    void setCreateClientFn_forTest(const CreateClientFn& createClientFn);

    /**
     *
     * Overrides how the initial syncer creates the OplogFetcher.
     *
     * For testing only.
     */
    void setCreateOplogFetcherFn_forTest(std::unique_ptr<OplogFetcherFactory> createOplogFetcherFn);

    /**
     *
     * Get a raw pointer to the OplogFetcher. Block up to 10s until the underlying OplogFetcher has
     * started. It is the caller's responsibility to not reuse this pointer beyond the lifetime of
     * the underlying OplogFetcher.
     *
     * For testing only.
     */
    OplogFetcher* getOplogFetcher_forTest() const;

    /**
     *
     * Provides a separate executor for the cloners, so network operations based on
     * TaskExecutor::scheduleRemoteCommand() can use the NetworkInterfaceMock while the cloners
     * are stopped on a failpoint.
     *
     * For testing only
     */
    void setClonerExecutor_forTest(std::shared_ptr<executor::TaskExecutor> clonerExec);

    /**
     *
     * Wait for the cloner thread to finish.
     *
     * For testing only
     */
    void waitForCloner_forTest();

    // State transitions:
    // PreStart --> Running --> ShuttingDown --> Complete
    // It is possible to skip intermediate states. For example, calling shutdown() when the data
    // replicator has not started will transition from PreStart directly to Complete.
    enum class State { kPreStart, kRunning, kShuttingDown, kComplete };

    /**
     * Returns current initial syncer state.
     * For testing only.
     */
    State getState_forTest() const;

    /**
     * Returns the wall clock time component of _lastApplied.
     * For testing only.
     */
    Date_t getWallClockTime_forTest() const;

    /**
     * Sets the allowed outage duration in _sharedData.
     * For testing only.
     */
    void setAllowedOutageDuration_forTest(Milliseconds allowedOutageDuration);

    /**
     * Gets the allowed outage duration.
     * For testing only.
     */
    Milliseconds getAllowedOutageDuration_forTest() const;

private:
    enum LastOplogEntryFetcherRetryStrategy {
        kFetcherHandlesRetries,
        kInitialSyncerHandlesRetries
    };

    /**
     * Returns true if we are still processing initial sync tasks (_state is either Running or
     * Shutdown).
     */
    bool _isActive(WithLock lk) const;

    /**
     * Cancels all outstanding work.
     * Used by shutdown() and CompletionGuard::setResultAndCancelRemainingWork().
     */
    void _cancelRemainingWork(WithLock lk);

    /**
     * Returns true if the initial syncer has received a shutdown request (_state is ShuttingDown).
     */
    bool _isShuttingDown() const;
    bool _isShuttingDown(WithLock lk) const;

    /**
     * Initial sync flowchart:
     *
     *     start()
     *         |
     *         |
     *         V
     *     _setUp()
     *         |
     *         |
     *         V
     *    _startInitialSyncAttemptCallback()
     *         |
     *         |
     *         |<-------+
     *         |        |
     *         |        | (bad sync source)
     *         |        |
     *         V        |
     *    _chooseSyncSourceCallback()
     *         |
     *         |
     *         | (good sync source found)
     *         |
     *         |
     *         V
     *    _truncateOplogAndDropReplicatedDatabases()
     *         |
     *         |
     *         V
     *    _rollbackCheckerResetCallback()
     *         |
     *         |
     *         V
     *    _cleanShutdownCheckerResetCallback()
     *         |
     *         |
     *         V
     *   _lastOplogEntryFetcherCallbackForDefaultBeginFetchingOpTime()
     *         |
     *         |
     *         V
     *   _getBeginFetchingOpTimeCallback()
     *         |
     *         |
     *         V
     *    _scheduleGetOldestOplogEntryForInitiatingSet()
     *         |  (skipped if initialSyncFetchFromInitiatingSetEntry is false)
     *         |
     *         V
     *    _handleOldestOplogEntryForInitiatingSetResponse()
     *         |
     *         |
     *         V
     *    _scheduleFastCountOrBeginApplyingTimestampFetcher()
     *         |
     *         |
     *         +--------------------------------------------------+
     *         |                                                  |
     *         |                                                  |
     *         | (replicated fast count enabled)                  |
     *         |                                                  |
     *         |                                                  |
     *         V                                                  |
     *    _scheduleGetFastCountTimestampStoreWrite()              |
     *         |                                                  |
     *         |                                                  |
     *         V                                                  |
     *    _handleFastCountTimestampStoreWriteResponse()           |
     *         |                    |                             |
     *         |                    |                             |
     *  (store write found,         | (no store write in          | (replicated fast count disabled)
     *   clamp beginFetching)       |  retained oplog)            |
     *         |                    |                             |
     *         |                    |                             |
     *         |                    V                             |
     *         |    _scheduleGetOldestOplogEntryForFastCount()    |
     *         |                    |                             |
     *         |                    |                             |
     *         |                    V                             |
     *         |    _handleOldestOplogEntryForFastCountResponse() |
     *         |                    |                             |
     *         |                    |                             |
     *         +--------+-----------+                             |
     *         |                                                  |
     *         |                                                  |
     *         V                                                  |
     *    _scheduleBeginApplyingTimestampFetcher() <--------------+
     *         |
     *         |
     *         V
     *    _lastOplogEntryFetcherCallbackForBeginApplyingTimestamp()
     *         |
     *         |
     *         V
     *    _fcvFetcherCallback()
     *         |
     *         |
     *         V
     *    _recordIdsGroupReadCallback()  (if enabled at the sync source's FCV)
     *         |
     *         |
     *         V
     *    _startCloningAndFetching()
     *         |
     *         |
     *         +------------------------------+
     *         |                              |
     *         |                              |
     *         V                              V
     *    _oplogFetcherCallback()         _allDatabaseClonerCallback
     *         |                              |
     *         |                              |
     *         |                              V
     *         |                          _recordIdsGroupRecheckCallback()  (if joining a group)
     *         |                              |
     *         |                              |
     *         |                              V
     *         |                          _lastOplogEntryFetcherCallbackForStopTimestamp()
     *         |                              |       |
     *         |                              |       |
     *         |            (no ops to apply) |       | (have ops to apply)
     *         |                              |       |
     *         |                              |       V
     *         |                              |   _getNextApplierBatchCallback()
     *         |                              |       |                       ^
     *         |                              |       |                       |
     *         |                              |       |             (end ts not reached)
     *         |                              |       |                       |
     *         |                              |       V                       |
     *         |                              |   _multiApplierCallback()-----+
     *         |                              |       |
     *         |                              |       |
     *         |                        (reached end timestamp)
     *         |                              |       |
     *         |                              V       V
     *         |                _cleanShutdownCheckCallback()  (if enabled)
     *         |                              |
     *         |                              |
     *         |                              V
     *         |                _rollbackCheckerCheckForRollbackCallback()
     *         |                              |
     *         |                              |
     *         +------------------------------+
     *         |
     *         |
     *         V
     *    _finishInitialSyncAttempt()
     *         |
     *         |
     *         V
     *    _finishCallback()
     */

    /**
     * Sets up internal state to begin initial sync.
     */
    void _setUp(WithLock lk, OperationContext* opCtx, std::uint32_t initialSyncMaxAttempts);

    /**
     * Tears down internal state before reporting final status to caller.
     */
    void _tearDown(WithLock lk,
                   OperationContext* opCtx,
                   const StatusWith<OpTimeAndWallTime>& lastApplied);

    /**
     * Callback to start a single initial sync attempt.
     */
    void _startInitialSyncAttemptCallback(const executor::TaskExecutor::CallbackArgs& callbackArgs,
                                          std::uint32_t initialSyncAttempt,
                                          std::uint32_t initialSyncMaxAttempts) noexcept;

    /**
     * Callback to obtain sync source from sync source selector.
     * For every initial sync attempt, we will try up to 'numInitialSyncConnectAttempts' times (at
     * an interval of '_opts.syncSourceRetryWait' ms) to obtain a valid sync source before giving up
     * and returning ErrorCodes::InitialSyncOplogSourceMissing.
     */
    void _chooseSyncSourceCallback(const executor::TaskExecutor::CallbackArgs& callbackArgs,
                                   std::uint32_t chooseSyncSourceAttempt,
                                   std::uint32_t chooseSyncSourceMaxAttempts,
                                   std::shared_ptr<OnCompletionGuard> onCompletionGuard) noexcept;

    /**
     * This function does the following:
     *      1.) Truncate oplog.
     *      2.) Drop user databases (replicated dbs).
     */
    Status _truncateOplogAndDropReplicatedDatabases();

    /**
     * Callback for rollback checker's first replSetGetRBID command before starting data cloning.
     */
    void _rollbackCheckerResetCallback(const RollbackChecker::Result& result,
                                       std::shared_ptr<OnCompletionGuard> onCompletionGuard);

    /**
     * Callback for the clean shutdown checker's baseline find, issued immediately after the base
     * rollback ID. Capturing the baseline this early is what makes the check sound: a clean
     * shutdown of the sync source between here and the start of cloning would otherwise be absorbed
     * into the baseline and never evaluated.
     */
    void _cleanShutdownCheckerResetCallback(const Status& status,
                                            std::shared_ptr<OnCompletionGuard> onCompletionGuard);

    /**
     * Schedules the fetcher that determines the default beginFetchingOpTime. Reached either
     * directly, when the clean shutdown check is off for this attempt, or by way of the baseline
     * capture when it is on.
     */
    void _scheduleDefaultBeginFetchingOpTimeFetcher(
        const std::lock_guard<std::mutex>& lk,
        std::shared_ptr<OnCompletionGuard> onCompletionGuard);

    /**
     * What the attempt goes on to do once a clean shutdown check passes. The two post-cloning
     * check sites differ only in this, so they share one callback and one retry path.
     */
    using CleanShutdownCheckContinuation =
        std::function<void(const std::lock_guard<std::mutex>&, std::shared_ptr<OnCompletionGuard>)>;

    /**
     * Schedules a check of the sync source's clean shutdowns against the baseline captured for this
     * attempt, storing the handle.
     */
    Status _scheduleCleanShutdownCheck(const std::lock_guard<std::mutex>& lk,
                                       std::shared_ptr<OnCompletionGuard> onCompletionGuard,
                                       CleanShutdownCheckContinuation continuation);

    /**
     * Callback for the post-cloning clean shutdown checks. Retries on the shared outage budget
     * rather than failing the attempt, since a sync source having restarted is the very thing being
     * checked for, and running 'continuation' only once the check has passed.
     */
    void _cleanShutdownCheckCallback(const Status& status,
                                     std::shared_ptr<OnCompletionGuard> onCompletionGuard,
                                     CleanShutdownCheckContinuation continuation);

    /**
     * Schedules the fetcher that determines the stop timestamp, which is what cloning hands off to
     * once the clean shutdown check above has passed.
     */
    void _scheduleStopTimestampFetcher(const std::lock_guard<std::mutex>& lk,
                                       std::shared_ptr<OnCompletionGuard> onCompletionGuard);

    /**
     * Callback for first '_lastOplogEntryFetcher' callback. A successful response lets us
     * determine the default starting point for tailing the oplog using the OplogFetcher if there
     * are no active transactions on the sync source. This will be used as the default for the
     * beginFetchingTimestamp.
     */
    void _lastOplogEntryFetcherCallbackForDefaultBeginFetchingOpTime(
        const StatusWith<Fetcher::QueryResponse>& result,
        std::shared_ptr<OnCompletionGuard> onCompletionGuard);

    /**
     * Schedules a remote command to issue a find command on sync source's transaction table, which
     * will get us the optime of the oldest active transaction on that node. It will be used as the
     * beginFetchingTimestamp.
     */
    Status _scheduleGetBeginFetchingOpTime(WithLock lk,
                                           std::shared_ptr<OnCompletionGuard> onCompletionGuard,
                                           const OpTime& defaultBeginFetchingOpTime);

    /**
     * Callback that gets the optime of the oldest active transaction in the sync source's
     * transaction table. It will be used as the beginFetchingTimestamp.
     */
    void _getBeginFetchingOpTimeCallback(const StatusWith<Fetcher::QueryResponse>& result,
                                         std::shared_ptr<OnCompletionGuard> onCompletionGuard,
                                         const OpTime& defaultBeginFetchingOpTime);

    /**
     * Schedules a find for the oldest entry in the sync source's oplog and routes the response to
     * _handleOldestOplogEntryForInitiatingSetResponse. Only used when
     * 'initialSyncFetchFromInitiatingSetEntry' is enabled.
     */
    void _scheduleGetOldestOplogEntryForInitiatingSet(
        WithLock lock,
        std::shared_ptr<OnCompletionGuard> onCompletionGuard,
        OpTime beginFetchingOpTime);

    /**
     * If the sync source's oldest oplog entry is the 'initiating set' entry, its oplog has never
     * been truncated, and 'beginFetchingOpTime' is rewound to that entry so that this node's oplog
     * begins with it too. Only the fetch start moves; the beginApplyingTimestamp is unaffected.
     * Then continues with _scheduleFastCountOrBeginApplyingTimestampFetcher().
     */
    void _handleOldestOplogEntryForInitiatingSetResponse(
        const StatusWith<Fetcher::QueryResponse>& result,
        std::shared_ptr<OnCompletionGuard> onCompletionGuard,
        OpTime beginFetchingOpTime);

    /**
     * Continues with the beginFetchingTimestamp determined so far, either by scanning for the
     * replicated fast count validAsOf (when enabled) or by scheduling the beginApplyingTimestamp
     * fetch directly.
     */
    void _scheduleFastCountOrBeginApplyingTimestampFetcher(
        WithLock lock,
        std::shared_ptr<OnCompletionGuard> onCompletionGuard,
        OpTime beginFetchingOpTime);

    /**
     * Callback for second '_lastOplogEntryFetcher' callback. A successful response lets us
     * determine the starting point for applying oplog entries during the oplog application phase
     * as well as setting a reference point for the state of the sync source's oplog when data
     * cloning completes.
     */
    void _lastOplogEntryFetcherCallbackForBeginApplyingTimestamp(
        const StatusWith<Fetcher::QueryResponse>& result,
        std::shared_ptr<OnCompletionGuard> onCompletionGuard,
        OpTime& beginFetchingOpTime);

    /**
     * Schedules the '_lastOplogEntryFetcher' that determines the beginApplyingTimestamp, routing
     * its response to _lastOplogEntryFetcherCallbackForBeginApplyingTimestamp with the provided
     * (possibly fast-count-clamped) 'beginFetchingOpTime'.
     */
    void _scheduleBeginApplyingTimestampFetcher(
        WithLock lock,
        std::shared_ptr<OnCompletionGuard> onCompletionGuard,
        OpTime beginFetchingOpTime);

    /**
     * Scans the sync source's oplog for the most recent write to the replicated fast count
     * timestamp store and routes the response to _handleFastCountTimestampStoreWriteResponse. Only
     * used when replicated fast count is enabled.
     */
    void _scheduleGetFastCountTimestampStoreWrite(
        WithLock lock,
        std::shared_ptr<OnCompletionGuard> onCompletionGuard,
        OpTime beginFetchingOpTime);

    /**
     * Handles the response to the fast count timestamp store oplog scan. Extracts the persisted
     * validAsOf from the returned entry (via getTimestampStoreValidAsOfFromOplogEntry) and, if it
     * is earlier than 'beginFetchingOpTime', clamps 'beginFetchingOpTime' down to it (using the
     * term from the store-write entry, which shares validAsOf's term). Then schedules the
     * beginApplying timestamp fetch. A missing write is treated as best-effort (no clamp).
     */
    void _handleFastCountTimestampStoreWriteResponse(
        const StatusWith<Fetcher::QueryResponse>& result,
        std::shared_ptr<OnCompletionGuard> onCompletionGuard,
        OpTime beginFetchingOpTime);

    /**
     * Schedules and handles a fallback scan for the oldest oplog entry when the retained oplog has
     * no replicated fast count timestamp store write with a validAsOf timestamp.
     */
    void _scheduleGetOldestOplogEntryForFastCount(
        WithLock lock,
        std::shared_ptr<OnCompletionGuard> onCompletionGuard,
        OpTime beginFetchingOpTime);

    void _handleOldestOplogEntryForFastCountResponse(
        const StatusWith<Fetcher::QueryResponse>& result,
        std::shared_ptr<OnCompletionGuard> onCompletionGuard,
        OpTime beginFetchingOpTime);

    /**
     * Callback for the '_fCVFetcher'. A successful response lets us check if the remote node
     * is in a currently acceptable fCV and if it has a 'targetVersion' set.
     */
    void _fcvFetcherCallback(const StatusWith<Fetcher::QueryResponse>& result,
                             std::shared_ptr<OnCompletionGuard> onCompletionGuard,
                             const OpTime& lastOpTime,
                             OpTime& beginFetchingOpTime);

    /**
     * What this attempt learned about joining the sync source's Replicated RecordIds group: the
     * source's membership, or the reason this attempt stays groupless.
     */
    using SourceRecordIdsGroup =
        std::variant<RecordIdsGroupMembership, RecordIdsGroupGrouplessReason>;

    /**
     * Reads the sync source's Replicated RecordIds group membership, once the sync source's FCV is
     * installed, and then starts cloning and fetching. Skips the read when
     * featureFlagRecordIdsReplicated is disabled at that FCV.
     */
    void _scheduleRecordIdsGroupRead(std::unique_lock<std::mutex>& lock,
                                     std::shared_ptr<OnCompletionGuard> onCompletionGuard,
                                     const OpTime& lastOpTime,
                                     OpTime beginFetchingOpTime);

    /**
     * Callback for the read. Starts cloning and fetching with the sync source's group, or groupless
     * if the sync source holds none or founded it after this attempt's beginFetchingTimestamp.
     */
    void _recordIdsGroupReadCallback(const StatusWith<Fetcher::QueryResponse>& result,
                                     std::shared_ptr<OnCompletionGuard> onCompletionGuard,
                                     const OpTime& lastOpTime,
                                     OpTime beginFetchingOpTime);

    /**
     * Schedules '_recordIdsGroupIdFetcher' to find the sync source's
     * 'local.replset.recordIdsGroupId' document and pass the response to 'callback'.
     */
    Status _scheduleRecordIdsGroupIdFetcher(WithLock lk,
                                            Fetcher::CallbackFn callback,
                                            std::unique_ptr<RetryStrategy> retryStrategy);

    /**
     * Once cloning is done, rereads the sync source's Replicated RecordIds group if this attempt is
     * joining one, and then fetches the stopTimestamp.
     *
     * Cloning copies the sync source's own recordIds, and a sync source that left the group, as
     * some restarts do without an oplog entry, may since have assigned recordIds of its own. A node
     * cannot get back a group it left without failing this attempt (a rollback or its own initial
     * sync), so this one read sees any departure during cloning. It comes before oplog
     * application, so application never runs with a group that the cloned data may not be in.
     */
    void _scheduleRecordIdsGroupRecheck(const std::lock_guard<std::mutex>& lock,
                                        std::shared_ptr<OnCompletionGuard> onCompletionGuard);

    /**
     * Callback for the recheck. Marks this attempt groupless if the sync source no longer holds the
     * group that the attempt is joining.
     */
    void _recordIdsGroupRecheckCallback(const StatusWith<Fetcher::QueryResponse>& result,
                                        std::shared_ptr<OnCompletionGuard> onCompletionGuard);

    /**
     * Creates this attempt's shared data, cloners, oplog applier and oplog fetcher, and starts
     * the oplog fetcher and the cloners.
     */
    void _startCloningAndFetching(std::unique_lock<std::mutex>& lock,
                                  std::shared_ptr<OnCompletionGuard> onCompletionGuard,
                                  const OpTime& lastOpTime,
                                  OpTime beginFetchingOpTime,
                                  const SourceRecordIdsGroup& sourceGroup);

    /**
     * Marks this attempt groupless if 'ops' holds a new-primary no-op that contradicts the
     * Replicated RecordIds group it is joining.
     */
    void _checkBatchAgainstRecordIdsGroup(WithLock lk, const std::vector<OplogEntry>& ops);

    /**
     * At the end of a successful initial sync, persists the Replicated RecordIds group this sync
     * joined, or logs why it joined none.
     */
    void _joinRecordIdsGroupOrLogWhyNot(WithLock lk,
                                        OperationContext* opCtx,
                                        Timestamp initialDataTimestamp);

    /**
     * Callback for oplog fetcher.
     */
    void _oplogFetcherCallback(const Status& status,
                               std::shared_ptr<OnCompletionGuard> onCompletionGuard);

    /**
     * Callback for DatabasesCloner.
     */
    void _allDatabaseClonerCallback(const Status& status,
                                    std::shared_ptr<OnCompletionGuard> onCompletionGuard);

    /**
     * Writes the persisted replicated fast count metadata harvested from listCollections during
     * cloning to the local ReplicatedFastCountManager stores. Must be called with `_mutex` held.
     */
    void _seedFastCountFromInitialSync(WithLock lock);

    /**
     * Callback for second '_lastOplogEntryFetcher' callback. This is scheduled to obtain the stop
     * timestamp after DatabasesCloner has completed and enables us to determine if the oplog on
     * the sync source has advanced since we started cloning the databases.
     */
    void _lastOplogEntryFetcherCallbackForStopTimestamp(
        const StatusWith<Fetcher::QueryResponse>& result,
        std::shared_ptr<OnCompletionGuard> onCompletionGuard);

    /**
     * Callback to obtain next batch of operations to apply.
     */
    void _getNextApplierBatchCallback(
        const executor::TaskExecutor::CallbackArgs& callbackArgs,
        std::shared_ptr<OnCompletionGuard> onCompletionGuard) noexcept;

    /**
     * Callback for MultiApplier completion.
     */
    void _multiApplierCallback(const Status& status,
                               OpTimeAndWallTime lastApplied,
                               std::uint32_t numOpsInBatch,
                               std::uint32_t numOpsToApply,
                               std::shared_ptr<OnCompletionGuard> onCompletionGuard);

    /**
     * Callback for rollback checker's last replSetGetRBID command after cloning data and applying
     * operations.
     */
    void _rollbackCheckerCheckForRollbackCallback(
        const RollbackChecker::Result& result,
        std::shared_ptr<OnCompletionGuard> onCompletionGuard);

    /**
     * Reports result of current initial sync attempt. May schedule another initial sync attempt
     * depending on shutdown state and whether we've exhausted all initial sync retries.
     */
    void _finishInitialSyncAttempt(const StatusWith<OpTimeAndWallTime>& lastApplied);

    /**
     * Invokes completion callback and transitions state to State::kComplete.
     */
    void _finishCallback(StatusWith<OpTimeAndWallTime> lastApplied);

    // Obtains a valid sync source from the sync source selector.
    // Returns error if a sync source cannot be found.
    StatusWith<HostAndPort> _chooseSyncSource(WithLock lk);

    /**
     * Pushes documents from oplog fetcher to blocking queue for
     * applier to consume.
     *
     * Returns a status even though it always returns OK, to conform the interface OplogFetcher
     * expects for the EnqueueDocumentsFn.
     */
    Status _enqueueDocuments(OplogFetcher::Documents::const_iterator begin,
                             OplogFetcher::Documents::const_iterator end,
                             const OplogFetcher::DocumentsInfo& info);

    void _appendInitialSyncProgressMinimal(WithLock lk, BSONObjBuilder* bob) const;
    BSONObj _getInitialSyncProgress(WithLock lk) const;

    StatusWith<OplogApplierBatch> _getNextApplierBatch(WithLock lk);

    /**
     * Schedules a fetcher to get the last oplog entry from the sync source.
     *
     * If 'retryStrategy' is 'kFetcherHandlesRetries', the fetcher will retry up to the server
     * parameter 'numInitialSyncOplogFindAttempts' times. Otherwise any failures must be handled by
     * the caller.
     */
    Status _scheduleLastOplogEntryFetcher(WithLock lk,
                                          Fetcher::CallbackFn callback,
                                          LastOplogEntryFetcherRetryStrategy retryStrategy);

    /**
     * Checks the current oplog application progress (begin and end timestamps).
     * If necessary, schedules a _getNextApplierBatchCallback() task.
     * If the stop and end timestamps are inconsistent or if there is an issue scheduling the task,
     * we set the error status in 'onCompletionGuard' and shut down the OplogFetcher.
     * Passes 'lock' through to completion guard.
     */
    void _checkApplierProgressAndScheduleGetNextApplierBatch(
        const std::lock_guard<std::mutex>& lock,
        std::shared_ptr<OnCompletionGuard> onCompletionGuard);

    /**
     * Runs the checks of the sync source that gate declaring this attempt a success: the clean
     * shutdown check, when it is enabled for this attempt, followed by the final rollback check.
     */
    void _scheduleFinalSourceChecks(const std::lock_guard<std::mutex>& lock,
                                    std::shared_ptr<OnCompletionGuard> onCompletionGuard);

    /**
     * Schedules a rollback checker to get the rollback ID after data cloning or applying. This
     * helps us check if a rollback occurred on the sync source.
     * If we fail to schedule the rollback checker, we set the error status in 'onCompletionGuard'
     * and shut down the OplogFetcher.
     * Passes 'lock' through to completion guard.
     */
    void _scheduleRollbackCheckerCheckForRollback(
        const std::lock_guard<std::mutex>& lock,
        std::shared_ptr<OnCompletionGuard> onCompletionGuard);

    /**
     * Check if a status is one which means there's a retriable error and we should retry the
     * current operation, and records whether an operation is currently being retried.  Note this
     * can only handle one operation at a time (i.e. it should not be used in both parts of the
     * "split" section of Initial Sync)
     */
    bool _shouldRetryError(WithLock lk, Status status);

    /**
     * Indicates we are no longer handling a retriable error.
     */
    void _clearRetriableError(WithLock lk);

    /**
     * Checks the given status (or embedded status inside the callback args) and current data
     * replicator shutdown state. If the given status is not OK or if we are shutting down, returns
     * a new error status that should be passed to _finishCallback. The reason in the new error
     * status will include 'message'.
     * Otherwise, returns Status::OK().
     */
    Status _checkForShutdownAndConvertStatus(
        WithLock lk,
        const executor::TaskExecutor::CallbackArgs& callbackArgs,
        const std::string& message);
    Status _checkForShutdownAndConvertStatus(WithLock lk,
                                             const Status& status,
                                             const std::string& message);

    /**
     * Schedules work to be run by the task executor.
     * Saves handle if work was successfully scheduled.
     * Returns scheduleWork status (without the handle).
     */
    Status _scheduleWorkAndSaveHandle(WithLock lk,
                                      executor::TaskExecutor::CallbackFn work,
                                      executor::TaskExecutor::CallbackHandle* handle,
                                      const std::string& name);
    Status _scheduleWorkAtAndSaveHandle(WithLock lk,
                                        Date_t when,
                                        executor::TaskExecutor::CallbackFn work,
                                        executor::TaskExecutor::CallbackHandle* handle,
                                        const std::string& name);

    /**
     * Cancels task executor callback handle if not null.
     */
    void _cancelHandle(WithLock lk, executor::TaskExecutor::CallbackHandle handle);

    /**
     * Starts up component and checks initial syncer's shutdown state at the same time.
     * If component's startup() fails, resets 'component' (which is assumed to be a unique_ptr
     * to the component type).
     */
    template <typename Component>
    Status _startupComponent(WithLock lk, Component& component);

    /**
     * Shuts down component if not null.
     */
    template <typename Component>
    void _shutdownComponent(WithLock lk, Component& component);

    // Counts how many documents have been refetched from the source in the current batch.
    Atomic<unsigned> _fetchCount;

    //
    // All member variables are labeled with one of the following codes indicating the
    // synchronization rules for accessing them.
    //
    // (R)  Read-only in concurrent operation; no synchronization required.
    // (S)  Self-synchronizing; access in any way from any context.
    // (M)  Reads and writes guarded by _mutex
    // (X)  Reads and writes must be performed in a callback in _exec
    // (MX) Must hold _mutex and be in a callback in _exec to write; must either hold
    //      _mutex or be in a callback in _exec to read.

    mutable std::mutex _mutex;                                                  // (S)
    const InitialSyncerInterface::Options _opts;                                // (R)
    std::unique_ptr<DataReplicatorExternalState> _dataReplicatorExternalState;  // (R)
    std::shared_ptr<executor::TaskExecutor> _exec;                              // (R)
    std::unique_ptr<executor::ScopedTaskExecutor> _attemptExec;                 // (X)
    // The executor that the Cloner thread runs on.  In production code this is the same as _exec,
    // but for unit testing, _exec is single-threaded and our NetworkInterfaceMock runs it in
    // lockstep with the unit test code.  If we pause the cloners using failpoints
    // NetworkInterfaceMock is unaware of this and this causes our unit tests to deadlock.
    std::shared_ptr<executor::TaskExecutor> _clonerExec;               // (R)
    std::unique_ptr<executor::ScopedTaskExecutor> _clonerAttemptExec;  // (X)
    ThreadPool* _workerPool;                                           // (R)
    StorageInterface* _storage;                                        // (R)
    ReplicationProcess* _replicationProcess;                           // (S)

    // This is invoked with the final status of the initial sync. If startup() fails, this callback
    // is never invoked. The caller gets the last applied optime when the initial sync completes
    // successfully or an error status.
    // '_onCompletion' is cleared on completion (in _finishCallback()) in order to release any
    // resources that might be held by the callback function object.
    OnCompletionFn _onCompletion;  // (M)

    // Handle to currently scheduled _startInitialSyncAttemptCallback() task.
    executor::TaskExecutor::CallbackHandle _startInitialSyncAttemptHandle;  // (M)

    // Handle to currently scheduled _chooseSyncSourceCallback() task.
    executor::TaskExecutor::CallbackHandle _chooseSyncSourceHandle;  // (M)

    // RollbackChecker to get rollback ID before and after each initial sync attempt.
    std::unique_ptr<RollbackChecker> _rollbackChecker;  // (M)

    // Handle returned from RollbackChecker::reset().
    RollbackChecker::CallbackHandle _getBaseRollbackIdHandle;  // (M)

    // Handle returned from RollbackChecker::checkForRollback().
    RollbackChecker::CallbackHandle _getLastRollbackIdHandle;  // (M)

    // Whether this attempt checks its sync source for clean shutdowns, read once from
    // enableInitialSyncCleanShutdownCheck when the attempt starts so that every site agrees.
    bool _cleanShutdownCheckEnabled = false;  // (M)

    // CleanShutdownChecker to get the sync source's clean shutdown baseline before, and to check it
    // after, each initial sync attempt. Recreated per attempt alongside _rollbackChecker, since a
    // baseline is only meaningful against the sync source it was taken from.
    std::unique_ptr<CleanShutdownChecker> _cleanShutdownChecker;  // (M)

    // Handle returned from whichever CleanShutdownChecker operation is outstanding. One member
    // covers both reset() and checkForCleanShutdown(): the baseline completes before the attempt
    // advances and the final check is only scheduled after oplog application, so the two are never
    // in flight at the same time.
    CleanShutdownChecker::CallbackHandle _cleanShutdownCheckHandle;  // (M)

    // Handle to currently scheduled _getNextApplierBatchCallback() task.
    executor::TaskExecutor::CallbackHandle _getNextApplierBatchHandle;  // (M)

    // The operation, if any, currently being retried because of a network error.
    InitialSyncSharedData::RetryableOperation _retryingOperation;  // (M)

    // Tracks oplog connection drops across the initial sync's oplog fetchers.
    OplogDroppedConnectionTracker _connectionTracker{globalSystemTickSource()};  // (S)

    std::unique_ptr<InitialSyncState> _initialSyncState;         // (M)
    std::unique_ptr<OplogFetcher> _oplogFetcher;                 // (S)
    std::unique_ptr<Fetcher> _beginFetchingOpTimeFetcher;        // (S)
    std::unique_ptr<Fetcher> _oldestOplogEntryFetcher;           // (S)
    std::unique_ptr<Fetcher> _lastOplogEntryFetcher;             // (S)
    std::unique_ptr<Fetcher> _fastCountTimestampStoreFetcher;    // (S)
    std::unique_ptr<Fetcher> _fastCountOldestOplogEntryFetcher;  // (S)
    std::unique_ptr<Fetcher> _fCVFetcher;                        // (S)
    std::unique_ptr<Fetcher> _recordIdsGroupIdFetcher;           // (S)
    std::unique_ptr<MultiApplier> _applier;                      // (M)
    HostAndPort _syncSource;                                     // (M)
    std::unique_ptr<DBClientConnection> _client;                 // (M)
    OpTime _lastFetched;                                         // (MX)
    OpTimeAndWallTime _lastApplied;                              // (MX)

    std::unique_ptr<OplogBuffer> _oplogBuffer;    // (M)
    std::unique_ptr<OplogApplier> _oplogApplier;  // (M)

    // Used to signal changes in _state.
    mutable stdx::condition_variable _stateCondition;

    // Current initial syncer state. See comments for State enum class for details.
    State _state = State::kPreStart;  // (M)

    // Used to create the DBClientConnection for the cloners
    CreateClientFn _createClientFn;

    // Used to create the OplogFetcher for the InitialSyncer.
    std::unique_ptr<OplogFetcherFactory> _createOplogFetcherFn;

    // Contains stats on the current initial sync request (includes all attempts).
    // To access these stats in a user-readable format, use getInitialSyncProgress().
    Stats _stats;  // (M)

    // Data shared by cloners and fetcher.  Follow InitialSyncSharedData synchronization rules.
    std::unique_ptr<InitialSyncSharedData> _sharedData;  // (S)

    // Amount of time an outage is allowed to continue before the initial sync attempt is marked
    // as failed.
    Milliseconds _allowedOutageDuration;  // (M)

    // The initial sync attempt has been canceled
    bool _attemptCanceled = false;  // (X)

    // Current phase of initial sync.
    Phase _currentPhase;  // (M)

    // Whether the current attempt rewound its beginFetchingTimestamp to the sync source's
    // 'initiating set' entry.
    bool _attemptRewoundToInitiatingSet = false;  // (M)

    // Set when an attempt that rewound fails while handling the extra entries it fetched, so that
    // the remaining attempts of this initial sync keep their original beginFetchingTimestamp.
    bool _skipInitiatingSetRewind = false;  // (M)

    // The current attempt's beginFetchingTimestamp as the sync source's active transactions
    // require it, before any rewind to the 'initiating set' entry or to the replicated fast count
    // validAsOf. Entries before it are fetched but neither applied nor used to reconstruct
    // transactions.
    Timestamp _transactionsBeginFetchingTimestamp;  // (M)

    // Records {phase, entryTime} for each phase in the current attempt. (M)
    std::vector<std::pair<Phase, Date_t>> _phaseTransitions;  // (M)

    // Sets _currentPhase and records the transition timestamp. Caller must hold _mutex.
    void _setPhase(WithLock, Phase phase);

    // Lock-free summary stats. Written under _mutex, read without any lock. (S)
    std::shared_ptr<InitialSyncSummaryStats> _summaryStats{
        std::make_shared<InitialSyncSummaryStats>()};
};

}  // namespace repl
}  // namespace mongo
