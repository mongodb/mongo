// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonobj.h"
#include "mongo/client/read_preference.h"
#include "mongo/db/api_parameters.h"
#include "mongo/db/auth/privilege.h"
#include "mongo/db/auth/user_name.h"
#include "mongo/db/basic_types.h"
#include "mongo/db/curop.h"
#include "mongo/db/memory_tracking/operation_memory_usage_tracker.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/canonical_query.h"
#include "mongo/db/query/client_cursor/cursor_id.h"
#include "mongo/db/query/client_cursor/generic_cursor_gen.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/query/plan_executor.h"
#include "mongo/db/query/query_lifespan.h"
#include "mongo/db/query/query_request_helper.h"
#include "mongo/db/query/query_settings/query_settings_gen.h"
#include "mongo/db/query/query_shape/query_shape.h"
#include "mongo/db/query/query_stats/supplemental_metrics_stats.h"
#include "mongo/db/query/tailable_mode_gen.h"
#include "mongo/db/record_id.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/read_concern_args.h"
#include "mongo/db/repl/read_concern_level.h"
#include "mongo/db/service_context.h"
#include "mongo/db/session/logical_session_id.h"
#include "mongo/db/session/logical_session_id_gen.h"
#include "mongo/db/storage/recovery_unit.h"
#include "mongo/db/write_concern_options.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/decorable.h"
#include "mongo/util/duration.h"
#include "mongo/util/modules.h"
#include "mongo/util/time_support.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>

namespace [[MONGO_MOD_PUBLIC]] mongo {

class CursorManager;
class RecoveryUnit;

/**
 * Parameters used for constructing a ClientCursor. Makes an owned copy of 'originatingCommandObj'
 * to be used across getMores.
 *
 * ClientCursors cannot be constructed in isolation, but rather must be constructed and managed
 * using a CursorManager. See cursor_manager.h for more details.
 */
struct ClientCursorParams {
    ClientCursorParams(std::unique_ptr<PlanExecutor, PlanExecutor::Deleter> planExecutor,
                       NamespaceString nss,
                       boost::optional<UserName> authenticatedUser,
                       APIParameters apiParameters,
                       WriteConcernOptions writeConcernOptions,
                       repl::ReadConcernArgs readConcernArgs,
                       ReadPreferenceSetting readPreferenceSetting,
                       BSONObj originatingCommandObj,
                       PrivilegeVector originatingPrivileges)
        : exec(std::move(planExecutor)),
          nss(std::move(nss)),
          authenticatedUser(std::move(authenticatedUser)),
          apiParameters(std::move(apiParameters)),
          writeConcernOptions(std::move(writeConcernOptions)),
          readConcernArgs(std::move(readConcernArgs)),
          readPreferenceSetting(std::move(readPreferenceSetting)),
          isNoTimeout(
              exec->getCanonicalQuery()
                  ? static_cast<bool>(
                        exec->getCanonicalQuery()->getFindCommandRequest().getNoCursorTimeout())
                  : false),
          tailableMode(exec->getCanonicalQuery()
                           ? query_request_helper::getTailableMode(
                                 exec->getCanonicalQuery()->getFindCommandRequest())
                           : TailableModeEnum::kNormal),
          originatingCommandObj(originatingCommandObj.getOwned()),
          originatingPrivileges(std::move(originatingPrivileges)) {}

    void setTailableMode(TailableModeEnum newMode) {
        tailableMode = newMode;
    }

    std::unique_ptr<PlanExecutor, PlanExecutor::Deleter> exec;
    const NamespaceString nss;
    boost::optional<UserName> authenticatedUser;
    const APIParameters apiParameters;
    const WriteConcernOptions writeConcernOptions;
    const repl::ReadConcernArgs readConcernArgs;
    const ReadPreferenceSetting readPreferenceSetting;
    const bool isNoTimeout;
    TailableModeEnum tailableMode;
    BSONObj originatingCommandObj;
    PrivilegeVector originatingPrivileges;

    // True if this cursor may hold execution state backed by the mongot task executor. Such idle
    // cursors must be disposed before shutting down the mongot task executor, otherwise their
    // shared_ptr references can keep the executor alive. Note this is inferred from the pipeline
    // structure (and from whether a mongot cursor was established), so it may over- or
    // under-approximate the executor's actual ownership.
    bool mayHoldMongotTaskExecutor = false;

    // True if the cursor runs an aggregation, whose getMores report the number of documents
    // returned by the data access plan.
    bool reportsCursorStageReturned = false;
};

/**
 * A ClientCursor is the server-side state associated with a particular cursor id. A cursor id is a
 * handle that we return to the client for queries which require results to be returned in multiple
 * batches. The client can manage the server-side cursor state by passing the cursor id back to the
 * server for certain supported operations.
 *
 * For instance, a client can retrieve the next batch of results from the cursor by issuing a
 * getMore on this cursor id. It can also request that server-side resources be freed by issuing a
 * killCursors on a particular cursor id. This is useful if the client wishes to abandon the cursor
 * without retrieving all results.
 *
 * ClientCursors cannot exist in isolation and must be created, accessed, and destroyed via a
 * CursorManager. See cursor_manager.h for more details. Unless the ClientCursor is marked by the
 * caller as "no timeout", it will be automatically destroyed by its cursor manager after a period
 * of inactivity.
 */
class ClientCursor : public Decorable<ClientCursor>, public TransactionResourcesStasher {
    ClientCursor(const ClientCursor&) = delete;
    ClientCursor& operator=(const ClientCursor&) = delete;

public:
    CursorId cursorid() const {
        return _cursorid;
    }

    const NamespaceString& nss() const {
        return _nss;
    }

    boost::optional<UserName> getAuthenticatedUser() const {
        return _authenticatedUser;
    }

    boost::optional<LogicalSessionId> getSessionId() const {
        return _lsid;
    }

    boost::optional<TxnNumber> getTxnNumber() const {
        return _txnNumber;
    }

    APIParameters getAPIParameters() const {
        return _apiParameters;
    }

    WriteConcernOptions getWriteConcernOptions() const {
        return _writeConcernOptions;
    }

    repl::ReadConcernArgs getReadConcernArgs() const {
        return _readConcernArgs;
    }

    ReadPreferenceSetting getReadPreferenceSetting() const {
        return _readPreferenceSetting;
    }

    bool getRawData() const {
        return _rawData;
    }

    bool isChangeStreamQuery() const {
        return _isChangeStreamQuery;
    }

    bool usesOptimizedUpdateLookup() const {
        return _usesOptimizedUpdateLookup;
    }

    bool requiresEndOfTransaction() const {
        return _requiresEndOfTransaction;
    }

    bool mayHoldMongotTaskExecutor() const {
        return _mayHoldMongotTaskExecutor;
    }

    void setMayHoldMongotTaskExecutor() {
        _mayHoldMongotTaskExecutor = true;
    }

    bool reportsCursorStageReturned() const {
        return _reportsCursorStageReturned;
    }

    std::unique_ptr<query_stats::Key> takeKey() {
        return std::move(_queryStatsKey);
    }

    /**
     * Attributes an error code to this cursor's query shape, to be recorded when the cursor is
     * disposed. Only call for an error that is returned to the client.
     */
    void setQueryStatsErrorCode(ErrorCodes::Error code) {
        _queryStatsErrorCode = code;
    }

    /**
     * Captures supplemental query stats metrics from the planning operation's OpDebug and stashes
     * them on the cursor. Later flushed by takeSupplementalMetrics() when the cursor is disposed
     * or when query stats are first written for change streams.
     */
    void captureSupplementalMetricsIfNeeded(const OpDebug& opDebug);

    /**
     * Returns the stashed supplemental metrics, leaving the stash empty. The optional stays engaged
     * (see _supplementalMetrics) so re-capture on getMores is still guarded. Used to attach the
     * metrics captured during planning to the final writeQueryStats() call for this cursor.
     */
    std::vector<std::unique_ptr<query_stats::SupplementalStatsEntry>> takeSupplementalMetrics();

    /**
     * Returns a pointer to the underlying query plan executor. All cursors manage a PlanExecutor,
     * so this method never returns a null pointer.
     */
    PlanExecutor* getExecutor() const {
        return _exec.get();
    }

    bool isTailable() const {
        switch (_tailableMode) {
            case TailableModeEnum::kNormal:
                return false;
            case TailableModeEnum::kTailable:
            case TailableModeEnum::kTailableAndAwaitData:
                return true;
        }

        MONGO_UNREACHABLE;
    }

    bool isAwaitData() const {
        return _tailableMode == TailableModeEnum::kTailableAndAwaitData;
    }

    /**
     * Returns the original command object which created this cursor, with sensitive information
     * redacted, if necessary.
     */
    const BSONObj& getOriginatingCommandObj() const {
        return _originatingCommand;
    }

    /**
     * Returns the privileges required to run a getMore against this cursor. This is the same as the
     * set of privileges which would have been required to create the cursor in the first place.
     */
    const PrivilegeVector& getOriginatingPrivileges() const& {
        return _originatingPrivileges;
    }
    void getOriginatingPrivileges() && = delete;

    /**
     * Increments the cursor's tracked number of query results returned so far by 'n'.
     */
    void incNReturnedSoFar(std::uint64_t n) {
        _metrics.incrementNreturned(n);
    }

    /**
     * Updates additive cursor metrics every time the cursor is unpinned.
     */
    void updateMetricsOnUnpin(const OpDebug::AdditiveMetrics& newMetrics) {
        _metrics.add(newMetrics);
        if (!_firstResponseExecutionTime) {
            _firstResponseExecutionTime = _metrics.executionTime;
        }
    }

    /**
     * Updates cursor metrics specific to change streams every time the cursor is unpinned.
     */
    void updateMetricsOnUnpin(const ChangeStreamCursorMetrics& csMetrics);

    /**
     * Updates all per-batch cursor metrics from 'opDebug' every time the cursor is unpinned.
     *
     * Note: Supplemental metrics are not included here because they are a one-time planning
     * capture. See captureSupplementalMetricsIfNeeded().
     */
    void updateMetricsOnUnpin(const OpDebug& opDebug) {
        updateMetricsOnUnpin(opDebug.getAdditiveMetrics());
        updateMetricsOnUnpin(opDebug.changeStreamMetrics);
    }

    /**
     * Updates the cursor metrics on cursor disposal. Only supposed to be called once per cursor.
     */
    void updateMetricsOnDispose(boost::optional<Date_t> now);

    /**
     * Returns the number of batches returned by this cursor so far.
     */
    std::uint64_t getNBatches() const {
        return _metrics.nBatches.value_or(0);
    }

    /**
     * Increments the number of batches returned so far by one.
     */
    void incNBatches() {
        _metrics.incrementNBatches();
    }

    Date_t getLastUseDate() const {
        return _lastUseDate;
    }

    Date_t getCreatedDate() const {
        return _createdDate;
    }

    void setPlanSummary(std::string ps) {
        _planSummary = std::move(ps);
    }

    std::string_view getPlanSummary() const {
        return std::string_view(_planSummary);
    }

    /**
     * Returns a generic cursor containing diagnostics about this cursor.
     * The caller must either have this cursor pinned or hold a mutex from the cursor manager.
     */
    GenericCursor toGenericCursor() const;

    /**
     * Returns the amount of time execution time available to this cursor. Only valid at the
     * beginning of a getMore request, and only really for use by the maxTime tracking code.
     *
     * Microseconds::max() == infinity, values less than 1 mean no time left.
     */
    Microseconds getLeftoverMaxTimeMicros() const {
        return _leftoverMaxTimeMicros;
    }

    /**
     * Sets the amount of execution time available to this cursor. This is only called when an
     * operation that uses a cursor is finishing, to update its remaining time.
     *
     * Microseconds::max() == infinity, values less than 1 mean no time left.
     */
    void setLeftoverMaxTimeMicros(Microseconds leftoverMaxTimeMicros) {
        _leftoverMaxTimeMicros = leftoverMaxTimeMicros;
    }

    /**
     * Returns the commit point at the time the last batch was returned.
     */
    boost::optional<repl::OpTime> getLastKnownCommittedOpTime() const {
        return _lastKnownCommittedOpTime;
    }

    /**
     * Sets the commit point at the time the last batch was returned.
     */
    void setLastKnownCommittedOpTime(boost::optional<repl::OpTime> lastCommittedOpTime) {
        _lastKnownCommittedOpTime = std::move(lastCommittedOpTime);
    }

    friend std::size_t partitionOf(const ClientCursor* cursor) {
        return cursor->cursorid();
    }

    boost::optional<OperationKey> getOperationKey() const {
        return _opKey;
    }

    /**
     * Returns true if a client has requested that this cursor can be killed.
     */
    bool isKillPending() const {
        return _killPending;
    }

    /**
     * Sets 'killPending' flag of this client cursor. This indicates to the cursor that a client
     * has requested that it be killed while it was pinned, and it can proactively clean up its
     * resources upon unpinning.
     */
    void setKillPending(bool newValue) {
        _killPending = newValue;
    }

    /**
     * Returns true if operations with this cursor should be omitted from diagnostic sources such as
     * currentOp and the profiler.
     */
    bool shouldOmitDiagnosticInformation() const {
        return _shouldOmitDiagnosticInformation;
    }

    // Releases the stashed TransactionResources to the caller.
    StashedTransactionResources releaseStashedTransactionResources() override {
        return std::move(_transactionResources);
    }

    void stashTransactionResources(StashedTransactionResources resources) override {
        _transactionResources = std::move(resources);
    }

    /**
     * Binds this cursor's query lifespan onto 'opCtx', making the originating query's resolved
     * state (query settings, knob configuration) available while the returned guard is alive, and
     * restoring the opCtx's previous lifespan when it goes out of scope. Called when a getMore
     * adopts the cursor; hold the returned guard for the duration of the operation.
     */
    [[nodiscard]] QueryLifespan::AlternativeQueryRegion bindQueryLifespan(
        OperationContext* opCtx) const {
        tassert(13020603, "ClientCursor should always have a QueryLifespan", _queryLifespan);
        return QueryLifespan::AlternativeQueryRegion(opCtx, _queryLifespan);
    }

private:
    friend class CursorManager;
    friend class ClientCursorPin;

    /**
     * Since the client cursor destructor is private, this is needed for using client cursors with
     * smart pointers.
     */
    struct Deleter {
        void operator()(ClientCursor* cursor) {
            delete cursor;
        }
    };

    /**
     * Constructs a ClientCursor. Since cursors must come into being registered and pinned, this is
     * private. See cursor_manager.h for more details.
     */
    ClientCursor(ClientCursorParams params,
                 CursorId cursorId,
                 OperationContext* operationUsingCursor,
                 Date_t now);

    /**
     * Destroys a ClientCursor. This is private, since only the CursorManager or the ClientCursorPin
     * is allowed to destroy a cursor.
     *
     * Cursors must be unpinned and deregistered from the CursorManager before they can be
     * destroyed.
     */
    ~ClientCursor() override;

    /**
     * Disposes this ClientCursor's PlanExecutor. Must be called before deleting a ClientCursor to
     * ensure it has a chance to clean up any resources it is using. Can be called multiple times.
     * It is an error to call any other method after calling dispose(). If 'now' is specified,
     * will track cursor lifespan metrics.
     */
    void dispose(OperationContext* opCtx, boost::optional<Date_t> now);

    bool isNoTimeout() const {
        return _isNoTimeout;
    }

    // The ID of the ClientCursor. A value of 0 is used to mean that no cursor id has been assigned.
    const CursorId _cursorid = 0;

    // Threads may read from this field even if they don't have the cursor pinned, as long as they
    // have the correct partition of the CursorManager locked (just like _authenticatedUsers).
    const NamespaceString _nss;

    // The authenticated user when this cursor was created. Threads may read from this
    // field (using the getter) even if they don't have the cursor pinned as long as they hold the
    // correct partition's lock in the CursorManager. They must hold the lock to prevent the cursor
    // from being freed by another thread during the read.
    const boost::optional<UserName> _authenticatedUser;

    // A logical session id for this cursor, if it is running inside of a session.
    const boost::optional<LogicalSessionId> _lsid;

    // A transaction number for this cursor, if it was provided in the originating command.
    const boost::optional<TxnNumber> _txnNumber;

    const APIParameters _apiParameters;
    const WriteConcernOptions _writeConcernOptions;
    const repl::ReadConcernArgs _readConcernArgs;
    const ReadPreferenceSetting _readPreferenceSetting;

    // Whether the originating command was a rawData operation.
    const bool _rawData;

    // Tracks whether dispose() has been called, to make sure it happens before destruction. It is
    // an error to use a ClientCursor once it has been disposed.
    bool _disposed = false;

    // Holds an owned copy of the command specification received from the client.
    const BSONObj _originatingCommand;

    // The privileges required for the _originatingCommand.
    const PrivilegeVector _originatingPrivileges;

    const TailableModeEnum _tailableMode;

    const bool _isNoTimeout;

    // Unused maxTime budget for this cursor.
    Microseconds _leftoverMaxTimeMicros = Microseconds::max();

    // The transaction resources used throughout executions. This contains the yielded version of
    // all collection/view acquisitions so that in a getMore call we can restore the acquisitions.
    // Will only be set if the underlying plan executor uses shard role acquisitions.
    StashedTransactionResources _transactionResources;

    // The underlying query execution machinery. Must be non-null.
    std::unique_ptr<PlanExecutor, PlanExecutor::Deleter> _exec;

    // While a cursor is being used by a client, it is marked as "pinned" by setting
    // _operationUsingCursor to the current OperationContext.
    //
    // Cursors always come into existence in a pinned state ('_operationUsingCursor' must be
    // non-null at construction).
    //
    // To write to this field one of the following must be true:
    // 1) You have a lock on the appropriate partition in CursorManager and the cursor is unpinned
    // (the field is null).
    // 2) The cursor has already been deregistered from the CursorManager. In this case, nobody else
    // will try to pin the cursor.
    //
    // To read this field one of the following must be true:
    // 1) You have a lock on the appropriate partition in CursorManager.
    // 2) You know you have the cursor pinned.
    OperationContext* _operationUsingCursor;
    // The name of the command that is using the cursor.
    std::string _commandUsingCursor;

    Date_t _lastUseDate;
    Date_t _createdDate;

    // A string with the plan summary of the cursor's query.
    std::string _planSummary;

    // Commit point at the time the last batch was returned. This is only used by internal exhaust
    // oplog fetching.
    boost::optional<repl::OpTime> _lastKnownCommittedOpTime;

    // Passed along from the original query so that it can be logged if necessary in getMore
    // requests.
    boost::optional<uint32_t> _planCacheKey;
    boost::optional<uint32_t> _planCacheShapeHash;

    // The hash of query_shape::QueryShapeHash.
    boost::optional<query_shape::QueryShapeHash> _queryShapeHash;

    const query_settings::QuerySettings _querySettings;

    // If boost::none, query stats should not be collected for this cursor.
    boost::optional<std::size_t> _queryStatsKeyHash;

    // Metrics that are accumulated over the lifetime of the cursor, incremented with each getMore.
    // Useful for diagnostics like queryStats.
    OpDebug::AdditiveMetrics _metrics;

    // Metrics specific to change stream cursors, updated on each cursor unpin (e.g., in the getMore
    // command stack).
    boost::optional<ChangeStreamCursorMetrics> _changeStreamMetrics;

    // The Key used by query stats to generate the query stats store key.
    std::unique_ptr<query_stats::Key> _queryStatsKey;

    // The error an operation using this cursor failed with, or OK if none was surfaced.
    ErrorCodes::Error _queryStatsErrorCode = ErrorCodes::OK;

    // Supplemental query stats metrics captured during planning from OpDebug on the initial batch.
    // boost::none means "not yet captured". After being captured and moved out, the optional still
    // holds a non-none value so has_value() keeps guarding against re-capturing on getMores.
    boost::optional<std::vector<std::unique_ptr<query_stats::SupplementalStatsEntry>>>
        _supplementalMetrics;

    // Flag if the current cursor is used for a change stream query.
    bool _isChangeStreamQuery{false};

    // True iff this cursor's updateLookup stage was wired on the optimized (Express/SBE) path. Used
    // by the getMore precondition to kill-and-resume the cursor if the optimization flag is later
    // turned off.
    bool _usesOptimizedUpdateLookup{false};

    // True iff this change stream cursor was opened with 'showEndOfTransaction: required'. Used by
    // the getMore precondition to fail the cursor if the feature flag or the
    // 'allowEndOfTransaction' server parameter is later turned off.
    bool _requiresEndOfTransaction{false};

    // Flag to decide if diagnostic information should be omitted.
    bool _shouldOmitDiagnosticInformation{false};

    // The client OperationKey associated with this cursor.
    boost::optional<OperationKey> _opKey;

    // Flag indicating that a client has requested to kill the cursor.
    bool _killPending = false;

    // True if this cursor may hold execution state backed by the mongot task executor.
    bool _mayHoldMongotTaskExecutor = false;

    // True if this cursor's getMores report the number of documents returned by the data access
    // plan.
    const bool _reportsCursorStageReturned;

    // The execution time collected from the initial operation prior to any getMore requests.
    boost::optional<Microseconds> _firstResponseExecutionTime;

    // Co-owning reference to the operation's memory tracker.
    std::shared_ptr<OperationMemoryUsageTracker> _memoryUsageTracker;

    QueryLifespan::Handle _queryLifespan;
};

/**
 * ClientCursorPin is an RAII class which must be used in order to access a cursor. On
 * construction, the ClientCursorPin marks its cursor as in use, which is called "pinning" the
 * cursor. On destruction, the ClientCursorPin marks its cursor as no longer in use, which is
 * called "unpinning" the cursor. Pinning is used to prevent multiple concurrent uses of the same
 * cursor--- pinned cursors cannot be deleted or timed out and cannot be used concurrently by other
 * operations such as getMore. They can however, be marked as interrupted and instructed to destroy
 * themselves through killCursors.
 *
 * A pin is obtained using the CursorManager. See cursor_manager.h for more details.
 *
 * A pin extends the lifetime of a ClientCursor object until the pin's release. Pinned ClientCursor
 * objects cannot not be killed due to inactivity, and cannot be immediately erased by user kill
 * requests (though they can be marked as interrupted).
 *
 * Example usage:
 * {
 *     StatusWith<ClientCursorPin> pin = cursorManager->pinCursor(opCtx, cursorid);
 *     if (!pin.isOK()) {
 *         // No cursor with id 'cursorid' exists, or it was killed while inactive. Handle the error
 *         here.
 *         return pin.getStatus();
 *     }
 *
 *     ClientCursor* cursor = pin.getValue().getCursor();
 *     // Use cursor. Pin automatically released on block exit.
 *
 *     // Use the PlanExecutor associated with the cursor.
 *     auto next = cursor->planExecutor()->getNext();
 *
 * }
 *
 * Callers need not hold any lock manager locks in order to obtain or release a client cursor pin.
 * However, in order to use the ClientCursor itself, locks may need to be acquired. Whether locks
 * are needed to use the ClientCursor can be determined by consulting the ClientCursor's lock
 * policy.
 */
class ClientCursorPin {
    ClientCursorPin(const ClientCursorPin&) = delete;
    ClientCursorPin& operator=(const ClientCursorPin&) = delete;

public:
    /**
     * Moves 'other' into 'this'. The 'other' pin must have a pinned cursor. Moving an empty pin
     * into 'this' is illegal.
     */
    ClientCursorPin(ClientCursorPin&& other);

    /**
     * Moves 'other' into 'this'. 'other' must have a pinned cursor and 'this' must have no pinned
     * cursor.
     */
    ClientCursorPin& operator=(ClientCursorPin&& other);

    /**
     * Calls release().
     */
    ~ClientCursorPin();

    /**
     * Releases the pin without deleting the underlying cursor. Turns into a no-op if release() or
     * deleteUnderlying() have already been called on this pin.
     */
    void release();

    /**
     * Deletes the underlying cursor.  Cannot be called if release() or deleteUnderlying() have
     * already been called on this pin.
     */
    void deleteUnderlying();

    /**
     * Returns a pointer to the pinned cursor.
     */
    ClientCursor* getCursor() const;

    ClientCursor* operator->() {
        return _cursor;
    }

private:
    friend class CursorManager;

    ClientCursorPin(OperationContext* opCtx, ClientCursor* cursor, CursorManager* cursorManager);

    OperationContext* _opCtx = nullptr;
    ClientCursor* _cursor = nullptr;
    CursorManager* _cursorManager = nullptr;

    // A pinned cursor takes ownership of storage resources (storage-level cursors owned by the
    // PlanExecutor) without lock-manager locks. Such an operation must ensure interruptibility when
    // later acquiring a lock in order to avoid deadlocking with replication rollback at the storage
    // engine level. Rollback signals interrupt to active readers, acquires a global X lock and then
    // waits for all storage cursors to be closed in order to proceed; while a pinned cursor
    // operation holds storage-level cursors and then may try to acquire a lock.
    //
    // An operation holding a pinned cursor must never have an UninterruptibleLockGuard on the stack
    // that causes lock acquisition to hang without checking for interrupt. This
    // InterruptibleLockGuard ensures that operations holding a ClientCursorPin will eventually
    // observe and obey interrupt signals in the locking layer.
    std::unique_ptr<InterruptibleLockGuard> _interruptibleLockGuard;
};

void startClientCursorMonitor();

class CursorStats {
public:
    CursorStats() = default;
    /** Doesn't move, copy or die. */
    ~CursorStats() = delete;
    CursorStats(const CursorStats&) = delete;
    CursorStats& operator=(const CursorStats&) = delete;
    CursorStats(CursorStats&&) = delete;
    CursorStats& operator=(CursorStats&&) = delete;

    /** Resets all data members that are commented as "resettable". */
    void reset() {
        auto zero = [](auto& m) {
            m.decrement(m.get());
        };
        zero(open);
        zero(openPinned);
        zero(multiTarget);
        zero(singleTarget);
        zero(queuedData);
        zero(timedOut);
        zero(shedForMemory);
    }

    Counter64& open{_makeStat("open.total")};         // resettable
    Counter64& openPinned{_makeStat("open.pinned")};  // resettable
    Counter64& openNoTimeout{_makeStat("open.noTimeout")};
    Counter64& timedOut{_makeStat("timedOut")};            // resettable
    Counter64& shedForMemory{_makeStat("shedForMemory")};  // resettable
    Counter64& totalOpened{_makeStat("totalOpened")};
    Counter64& moreThanOneBatch{_makeStat("moreThanOneBatch")};

    Counter64& multiTarget{_makeStat("open.multiTarget")};    // resettable
    Counter64& singleTarget{_makeStat("open.singleTarget")};  // resettable
    Counter64& queuedData{_makeStat("open.queuedData")};      // resettable

    Counter64& lifespanLessThan1Second{_makeStat("lifespan.lessThan1Second")};
    Counter64& lifespanLessThan5Seconds{_makeStat("lifespan.lessThan5Seconds")};
    Counter64& lifespanLessThan15Seconds{_makeStat("lifespan.lessThan15Seconds")};
    Counter64& lifespanLessThan30Seconds{_makeStat("lifespan.lessThan30Seconds")};
    Counter64& lifespanLessThan1Minute{_makeStat("lifespan.lessThan1Minute")};
    Counter64& lifespanLessThan10Minutes{_makeStat("lifespan.lessThan10Minutes")};
    Counter64& lifespanGreaterThanOrEqual10Minutes{
        _makeStat("lifespan.greaterThanOrEqual10Minutes")};

private:
    static Counter64& _makeStat(std::string_view name);
};

/*
 * Updates the cursor lifespan histogram metric given the birth and death dates
 * of the cursor.
 */
void incrementCursorLifespanMetric(Date_t birth, Date_t death);
CursorStats& cursorStats();

}  // namespace mongo
