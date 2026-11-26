// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/client/read_preference.h"
#include "mongo/db/api_parameters.h"
#include "mongo/db/auth/user_name.h"
#include "mongo/db/feature_flag.h"
#include "mongo/db/incremental_feature_rollout.h"
#include "mongo/db/memory_tracking/operation_memory_usage_tracker.h"
#include "mongo/db/query/query_settings/query_settings_gen.h"
#include "mongo/db/query/query_shape/query_shape.h"
#include "mongo/db/session/logical_session_id.h"
#include "mongo/s/query/exec/cluster_client_cursor_params.h"
#include "mongo/s/query/exec/cluster_query_result.h"
#include "mongo/s/query/exec/router_exec_stage.h"
#include "mongo/util/decorable.h"
#include "mongo/util/modules.h"
#include "mongo/util/time_support.h"

#include <utility>

#include <boost/optional.hpp>

namespace mongo {

class OperationContext;
template <typename T>
class StatusWith;

/**
 * ClusterClientCursor is used to generate results from cursor-generating commands on one or
 * more remote hosts. A cursor-generating command (e.g. the find command) is one that
 * establishes a ClientCursor and a matching cursor id on the remote host. In order to retrieve
 * all command results, getMores must be issued against each of the remote cursors until they
 * are exhausted.
 *
 * Results are generated using a pipeline of mongoS query execution stages called RouterExecStage.
 *
 * Does not throw exceptions.
 */
class [[MONGO_MOD_PUBLIC]] ClusterClientCursor {
    ClusterClientCursor(const ClusterClientCursor&) = delete;
    ClusterClientCursor& operator=(const ClusterClientCursor&) = delete;

public:
    ClusterClientCursor() = default;
    virtual ~ClusterClientCursor() = default;

    /**
     * Returns the next available result document (along with an ok status). May block waiting
     * for results from remote nodes.
     *
     * If there are no further results, the end of the stream is indicated with an empty
     * QueryResult and an ok status.
     *
     * A non-ok status is returned in case of any error.
     */
    virtual StatusWith<ClusterQueryResult> next() = 0;

    virtual Status releaseMemory() = 0;

    /**
     * Must be called before destruction to abandon a not-yet-exhausted cursor. If next() has
     * already returned boost::none, then the cursor is exhausted and is safe to destroy.
     *
     * May block waiting for responses from remote hosts.
     */
    virtual void kill(OperationContext* opCtx) = 0;

    /**
     * Sets the operation context for the cursor.
     */
    virtual void reattachToOperationContext(OperationContext* opCtx) = 0;

    /**
     * Detaches the cursor from its current OperationContext. Must be called before the
     * OperationContext in use is deleted.
     */
    virtual void detachFromOperationContext() = 0;

    /**
     * Return the current context the cursor is attached to, if any.
     */
    virtual OperationContext* getCurrentOperationContext() const = 0;

    /**
     * Returns whether or not this cursor is tailable.
     */
    virtual bool isTailable() const = 0;

    /**
     * Returns whether or not this cursor is tailable and awaitData.
     */
    virtual bool isTailableAndAwaitData() const = 0;

    /**
     * Returns the original command object which created this cursor.
     *
     * May be redacted to omit diagnostics (e.g. an aggregate with 'encryptionInformation'); use
     * 'getOriginatingCommandForEndOfTransactionRebuild()' to re-run it rather than display it.
     */
    virtual BSONObj getOriginatingCommand() const = 0;

    /**
     * Returns the original command needed to rebuild this change stream after an
     * end-of-transaction backfill kickback. Unlike 'getOriginatingCommand()' it is never redacted:
     * the rebuild re-runs the full command, and redaction strips the pipeline, so an encrypted
     * collection's change stream would fail to rebuild. Defaults to the originating command.
     */
    virtual BSONObj getOriginatingCommandForEndOfTransactionRebuild() const {
        return getOriginatingCommand();
    }

    /**
     * Returns the privileges required to run a getMore against this cursor. This is the same as the
     * set of privileges which would have been required to create the cursor in the first place.
     */
    virtual const PrivilegeVector& getOriginatingPrivileges() const& = 0;
    void getOriginatingPrivileges() && = delete;

    /**
     * Returns true if the cursor was opened with 'allowPartialResults:true' and results are not
     * available from one or more shards.
     */
    virtual bool partialResultsReturned() const = 0;

    /**
     * Returns the number of remote hosts involved in this operation.
     */
    virtual std::size_t getNumRemotes() const = 0;

    /**
     * Returns the current most-recent resume token for this cursor, or an empty object if this is
     * not a $changeStream cursor.
     */
    virtual BSONObj getPostBatchResumeToken() const = 0;

    /**
     * Returns the resume token last handed to the consumer, empty until a batch has been returned.
     * This is the suppression point used when the stream is rebuilt after an end-of-transaction
     * lookback.
     *
     * Unlike 'getPostBatchResumeToken()', it excludes events held back in the stash; using that
     * mark would silently drop a held-back event across the rebuild.
     */
    virtual BSONObj getResumeTokenForEndOfTransactionRebuild() const {
        return BSONObj();
    }

    /**
     * Records the post-batch resume token returned to the consumer for the batch just delivered.
     */
    virtual void setResumeTokenForEndOfTransactionRebuild(BSONObj resumeToken) {}

    /**
     * Returns the number of result documents returned so far by this cursor via the next() method.
     */
    virtual long long getNumReturnedSoFar() const = 0;

    /**
     * For a change stream cursor, records the documents, bytes, and the single batch returned to
     * the client since the previous call into the global change stream throughput counters
     * (changeStreams.cursor.{docsReturned,bytesReturned,batchesReturned}). Intended to be called
     * once per batch handed back to the client (the initial batch and each getMore). A no-op for
     * non-change-stream cursors.
     */
    virtual void recordChangeStreamThroughputMetricsForBatch() = 0;

    /**
     * Stash the ClusterQueryResult so that it gets returned from the CCC on a later call to
     * next().
     *
     * Queued documents are returned in FIFO order. The queued results are exhausted before
     * generating further results from the underlying mongos query stages.
     *
     * The BSONObj in the 'ClusterQueryResult' must be owned BSON.
     */
    virtual void queueResult(ClusterQueryResult&& result) = 0;

    /**
     * Returns whether or not all the remote cursors underlying this cursor have been exhausted.
     * Documents that are buffered in the cursor locally does not affect the return value of this
     * function.
     */
    virtual bool remotesExhausted() const = 0;

    /**
     * Returns true if the cursor has no more results to return. This is a non-destructive check
     * that does not block or consume results. It returns true when both the internal result stash
     * is empty and all remote cursors are exhausted.
     */
    virtual bool isEOF() const = 0;

    /**
     * Returns whether or not the cursor has been killed. Repeated calls to kill() can occur in
     * ~ClusterClientCursorGuard() if the cursor was killed while the cursor was checked out or in
     * use with the guard.
     */
    virtual bool hasBeenKilled() const = 0;

    /**
     * Sets the maxTimeMS value that the cursor should forward with any internally issued getMore
     * requests.
     *
     * Returns a non-OK status if this cursor type does not support maxTimeMS on getMore (i.e. if
     * the cursor is not tailable + awaitData).
     */
    virtual Status setAwaitDataTimeout(Milliseconds awaitDataTimeout) = 0;

    /**
     * Returns the await-data timeout propagated to this cursor's results merger, if any.
     */
    [[MONGO_MOD_PRIVATE]] virtual boost::optional<Milliseconds> getAwaitDataTimeout_forTest()
        const = 0;

    /**
     * Returns the logical session id for this cursor.
     */
    virtual boost::optional<LogicalSessionId> getLsid() const = 0;

    /**
     * Returns the transaction number for this cursor.
     */
    virtual boost::optional<TxnNumber> getTxnNumber() const = 0;

    /**
     * Returns the APIParameters for this cursor.
     */
    virtual APIParameters getAPIParameters() const = 0;

    /**
     * Returns the readPreference for this cursor.
     */
    virtual boost::optional<ReadPreferenceSetting> getReadPreference() const = 0;

    /**
     * Returns the readConcern for this cursor.
     */
    virtual boost::optional<repl::ReadConcernArgs> getReadConcern() const = 0;

    /**
     * Returns whether the originating command was a rawData operation.
     */
    virtual bool getRawData() const = 0;

    /**
     * Returns a fresh clone of the IFR context under which this cursor's **execution** plan was
     * built. Installed onto each getMore's OperationContext so remote dispatch uses the same
     * feature-flag values, including any flag disabled by an IFR kickback retry.
     *
     * A clone is returned rather than the cursor's own context so that callers cannot mutate the
     * pinned state, and because the cursor's context carries a memoized egress serialization from
     * the originating operation which a new OperationContext must not inherit.
     */
    virtual std::shared_ptr<IncrementalFeatureRolloutContext> cloneIfrContext() const = 0;

    /**
     * Returns the creation date of the cursor.
     */
    virtual Date_t getCreatedDate() const = 0;

    /**
     * Returns the date the cursor was last used.
     */
    virtual Date_t getLastUseDate() const = 0;

    /**
     * Returns whether this is a change stream cursor.
     */
    virtual bool isChangeStreamCursor() const = 0;

    /**
     * Returns whether this change stream cursor was opened on the v2 precise shard-targeting path.
     */
    virtual bool usesChangeStreamV2ShardTargeting() const = 0;

    /**
     * Returns whether this change stream cursor was opened with 'showEndOfTransaction: required'.
     */
    virtual bool requiresEndOfTransaction() const = 0;

    /**
     * Returns the number of end-of-transaction backfill rebuilds this stream has performed,
     * bounded by 'changeStreamEndOfTransactionMaxRebuilds'.
     */
    virtual int getEndOfTransactionRebuildCount() const = 0;

    /**
     * Sets the end-of-transaction backfill rebuild count, carried to the replacement cursor
     * after a transparent rebuild.
     */
    virtual void setEndOfTransactionRebuildCount(int count) = 0;

    /**
     * Set the last use date to the provided time.
     */
    virtual void setLastUseDate(Date_t now) = 0;

    /**
     * Returns the 'planCacheShapeHash' of the query.
     */
    virtual boost::optional<uint32_t> getPlanCacheShapeHash() const = 0;

    virtual boost::optional<std::size_t> getQueryStatsKeyHash() const = 0;

    virtual boost::optional<query_shape::QueryShapeHash> getQueryShapeHash() const = 0;

    virtual const query_settings::QuerySettings& getQuerySettings() const = 0;

    /**
     * Returns the number of batches returned by this cursor.
     */
    std::uint64_t getNBatches() const {
        return _metrics.nBatches.value_or(0);
    }

    /**
     * Increment the number of batches returned so far by one.
     */
    void incNBatches() {
        _metrics.incrementNBatches();
    }

    void updateMetrics(const OpDebug::AdditiveMetrics& newMetrics) {
        _metrics.add(newMetrics);
        if (!_firstResponseExecutionTime) {
            _firstResponseExecutionTime = _metrics.executionTime;
        }
        // This is the per-batch consolidation point for cursor metrics (both the initial batch and
        // each getMore), so it is also where we emit change stream read throughput for the batch
        // just returned to the client. No-op for non-change-stream cursors.
        recordChangeStreamThroughputMetricsForBatch();
    }

    void updateMetrics(const ChangeStreamCursorMetrics& csMetrics) {
        if (!isChangeStreamCursor() || !csMetrics.getOptime()) {
            return;
        }
        if (!_changeStreamMetrics) {
            _changeStreamMetrics.emplace();
        }
        _changeStreamMetrics->setOptime(csMetrics.getOptime());
    }

    const boost::optional<ChangeStreamCursorMetrics>& getChangeStreamMetrics() const {
        return _changeStreamMetrics;
    }

    /**
     * Snapshot of the metrics accumulated over a cursor's lifetime, moved onto the transparent
     * replacement created when a change stream is rebuilt in place after an end-of-transaction
     * backfill kickback (see 'takeLifetimeMetrics()' / 'addLifetimeMetrics()').
     */
    struct LifetimeMetrics {
        // Accumulated execution metrics.
        OpDebug::AdditiveMetrics additiveMetrics;

        // The execution time of the initial operation, before any getMore.
        boost::optional<Microseconds> firstResponseExecutionTime;

        // Change stream specific metrics (currently the change stream optime).
        boost::optional<ChangeStreamCursorMetrics> changeStreamMetrics;

        // Remote (data-bearing node) metrics not yet handed to 'takeRemoteMetrics()'. Carried to
        // the replacement cursor so a discarded batch's shard-side work is still reported.
        boost::optional<query_stats::DataBearingNodeMetrics> remoteMetrics;

        // Creation time of the logical change stream, so the replacement measures its lifespan
        // from the original creation, not the rebuild.
        boost::optional<Date_t> createdDate;

        // Number of documents returned to the client through this cursor.
        long long numReturnedSoFar = 0;

        // 'numReturnedSoFar' as of the most recent batch handed to the client: the point an
        // in-progress batch rolls back to when a rebuild discards it, preserving the delivered
        // count across a second rebuild in the same getMore.
        long long lastReportedNumReturnedSoFar = 0;

        // Change stream read throughput counters and the watermarks of how much has been reported
        // globally; must move as a group so the replacement computes correct per-batch deltas.
        long long docsReturned = 0;
        long long bytesReturned = 0;
        long long lastReportedDocsReturned = 0;
        long long lastReportedBytesReturned = 0;
        long long lastReportedDocsExamined = 0;
        long long lastReportedBytesRead = 0;
    };

    /**
     * Discards the accounting of the batch a getMore is currently building, because it is about
     * to discard that batch and rebuild the stream in place. The replacement re-fetches the
     * events from the consumer's resume position, so carrying their accounting would double-count
     * them in the throughput counters and returned-document count.
     */
    virtual void discardInProgressBatchMetrics() {}

    /**
     * Extracts and clears the metrics accumulated over this cursor's lifetime.
     */
    virtual LifetimeMetrics takeLifetimeMetrics() = 0;

    /**
     * Adds a metrics snapshot previously taken from another cursor.
     */
    virtual void addLifetimeMetrics(const LifetimeMetrics& metrics) = 0;

    //
    // maxTimeMS support.
    //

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
     * Returns true if operations with this cursor should be omitted from diagnostic sources such as
     * currentOp and the profiler.
     */
    virtual bool shouldOmitDiagnosticInformation() const = 0;

    /**
     * Returns and releases ownership of the Key associated with the request this
     * cursor is handling.
     */
    virtual std::unique_ptr<query_stats::Key> takeKey() = 0;

    /**
     * Returns the aggregated metrics from any remote requests made by this cursor (if any).
     */
    virtual boost::optional<query_stats::DataBearingNodeMetrics> takeRemoteMetrics() = 0;

    std::shared_ptr<OperationMemoryUsageTracker> releaseMemoryUsageTracker() {
        return std::move(_memoryTracker);
    }

    OperationMemoryUsageTracker* getMemoryUsageTracker() const {
        return _memoryTracker.get();
    }

    void setMemoryUsageTracker(std::shared_ptr<OperationMemoryUsageTracker> memoryTracker) {
        _memoryTracker = std::move(memoryTracker);
    }

protected:
    // Extracts and clears the base-class lifetime metric fields. Called by subclass
    // 'takeLifetimeMetrics()' overrides.
    LifetimeMetrics takeBaseLifetimeMetrics() {
        LifetimeMetrics metrics;
        metrics.additiveMetrics = std::move(_metrics);
        _metrics = OpDebug::AdditiveMetrics();
        metrics.firstResponseExecutionTime = _firstResponseExecutionTime;
        _firstResponseExecutionTime.reset();
        metrics.changeStreamMetrics = _changeStreamMetrics;
        _changeStreamMetrics.reset();
        return metrics;
    }

    // Adds the base-class lifetime metric fields. Called by subclass 'addLifetimeMetrics()'
    // overrides.
    void addBaseLifetimeMetrics(const LifetimeMetrics& metrics) {
        _metrics.add(metrics.additiveMetrics);
        // The snapshot's first-response time is authoritative for the logical stream, so a
        // replacement must report it rather than the time recorded while rebuilding.
        if (metrics.firstResponseExecutionTime) {
            _firstResponseExecutionTime = metrics.firstResponseExecutionTime;
        }
        if (metrics.changeStreamMetrics) {
            _changeStreamMetrics = metrics.changeStreamMetrics;
        }
    }

    // Metrics that are accumulated over the lifetime of the cursor, incremented with each getMore.
    // Useful for diagnostics like queryStats.
    OpDebug::AdditiveMetrics _metrics;

    // The execution time collected from the initial operation prior to any getMore requests.
    boost::optional<Microseconds> _firstResponseExecutionTime;

    // Change stream cursor metrics, updated on each cursor unpin.
    boost::optional<ChangeStreamCursorMetrics> _changeStreamMetrics;

private:
    // Unused maxTime budget for this cursor.
    Microseconds _leftoverMaxTimeMicros = Microseconds::max();

    std::shared_ptr<OperationMemoryUsageTracker> _memoryTracker;
};

}  // namespace mongo
