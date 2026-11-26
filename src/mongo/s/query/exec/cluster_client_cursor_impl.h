// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/client/read_preference.h"
#include "mongo/db/api_parameters.h"
#include "mongo/db/auth/privilege.h"
#include "mongo/db/incremental_feature_rollout.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/query_settings/query_settings_gen.h"
#include "mongo/db/query/query_shape/query_shape.h"
#include "mongo/db/query/query_stats/data_bearing_node_metrics.h"
#include "mongo/db/query/query_stats/key.h"
#include "mongo/db/repl/read_concern_args.h"
#include "mongo/db/session/logical_session_id.h"
#include "mongo/db/session/logical_session_id_gen.h"
#include "mongo/executor/task_executor.h"
#include "mongo/s/query/exec/cluster_client_cursor.h"
#include "mongo/s/query/exec/cluster_client_cursor_guard.h"
#include "mongo/s/query/exec/cluster_client_cursor_params.h"
#include "mongo/s/query/exec/cluster_query_result.h"
#include "mongo/s/query/exec/router_exec_stage.h"
#include "mongo/util/duration.h"
#include "mongo/util/modules.h"
#include "mongo/util/net/hostandport.h"
#include "mongo/util/time_support.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <queue>

#include <boost/move/utility_core.hpp>
#include <boost/optional/optional.hpp>

namespace mongo {

class RouterStageMock;

/**
 * TODO SERVER-111290 Remove external dependencies on this class.
 */
class [[MONGO_MOD_NEEDS_REPLACEMENT]] ClusterClientCursorImpl final : public ClusterClientCursor {
    ClusterClientCursorImpl(const ClusterClientCursorImpl&) = delete;
    ClusterClientCursorImpl& operator=(const ClusterClientCursorImpl&) = delete;

public:
    /**
     * Constructs a cluster query plan and CCC from the given parameters whose safe cleanup is
     * ensured by an RAII object.
     */
    static ClusterClientCursorGuard make(OperationContext* opCtx,
                                         std::shared_ptr<executor::TaskExecutor> executor,
                                         ClusterClientCursorParams&& params);

    /**
     * Constructs a CCC from the given execution tree 'root'. The CCC's safe cleanup is ensured by
     * an RAII object.
     */
    static ClusterClientCursorGuard make(OperationContext* opCtx,
                                         std::unique_ptr<RouterExecStage> root,
                                         ClusterClientCursorParams&& params);

    StatusWith<ClusterQueryResult> next() final;

    Status releaseMemory() final;

    void kill(OperationContext* opCtx) final;

    void reattachToOperationContext(OperationContext* opCtx) final;

    void detachFromOperationContext() final;

    OperationContext* getCurrentOperationContext() const final;

    bool isTailable() const final;

    bool isTailableAndAwaitData() const final;

    BSONObj getOriginatingCommand() const final;

    BSONObj getOriginatingCommandForEndOfTransactionRebuild() const final;

    const PrivilegeVector& getOriginatingPrivileges() const& final;
    void getOriginatingPrivileges() && = delete;

    bool partialResultsReturned() const final;

    std::size_t getNumRemotes() const final;

    BSONObj getPostBatchResumeToken() const final;

    BSONObj getResumeTokenForEndOfTransactionRebuild() const final;

    void setResumeTokenForEndOfTransactionRebuild(BSONObj resumeToken) final;

    long long getNumReturnedSoFar() const final;

    void recordChangeStreamThroughputMetricsForBatch() final;

    void queueResult(ClusterQueryResult&& result) final;

    bool remotesExhausted() const final;

    bool isEOF() const final;

    bool hasBeenKilled() const final;

    Status setAwaitDataTimeout(Milliseconds awaitDataTimeout) final;

    boost::optional<Milliseconds> getAwaitDataTimeout_forTest() const final;

    boost::optional<LogicalSessionId> getLsid() const final;

    boost::optional<TxnNumber> getTxnNumber() const final;

    APIParameters getAPIParameters() const final;

    boost::optional<ReadPreferenceSetting> getReadPreference() const final;

    boost::optional<repl::ReadConcernArgs> getReadConcern() const final;

    bool getRawData() const final;

    std::shared_ptr<IncrementalFeatureRolloutContext> cloneIfrContext() const final;

    Date_t getCreatedDate() const final;

    Date_t getLastUseDate() const final;

    bool isChangeStreamCursor() const final;

    bool usesChangeStreamV2ShardTargeting() const final;

    bool requiresEndOfTransaction() const final;

    int getEndOfTransactionRebuildCount() const final;

    void setEndOfTransactionRebuildCount(int count) final;

    void setLastUseDate(Date_t now) final;

    boost::optional<uint32_t> getPlanCacheShapeHash() const final;

    boost::optional<query_shape::QueryShapeHash> getQueryShapeHash() const final;

    const query_settings::QuerySettings& getQuerySettings() const final;

    boost::optional<std::size_t> getQueryStatsKeyHash() const final;

    bool shouldOmitDiagnosticInformation() const final;

    std::unique_ptr<query_stats::Key> takeKey() final;

    boost::optional<query_stats::DataBearingNodeMetrics> takeRemoteMetrics() final {
        auto metrics = _root->takeRemoteMetrics();
        if (_remoteMetricsFromReplacedCursor) {
            // An in-place rebuild moved the replaced cursor's uncollected remote metrics onto this
            // cursor; fold them in so the discarded batch's shard-side work is still reported.
            if (metrics) {
                _remoteMetricsFromReplacedCursor->add(*metrics);
            }
            metrics = _remoteMetricsFromReplacedCursor;
            _remoteMetricsFromReplacedCursor.reset();
        }
        return metrics;
    }

    void discardInProgressBatchMetrics() final;

    LifetimeMetrics takeLifetimeMetrics() final;

    void addLifetimeMetrics(const LifetimeMetrics& metrics) final;

public:
    /**
     * Constructs a CCC whose result set is generated by a mock execution stage.
     */
    ClusterClientCursorImpl(OperationContext* opCtx,
                            std::unique_ptr<RouterExecStage> root,
                            ClusterClientCursorParams&& params,
                            boost::optional<LogicalSessionId> lsid);

    /**
     * Constructs a cluster client cursor.
     */
    ClusterClientCursorImpl(OperationContext* opCtx,
                            std::shared_ptr<executor::TaskExecutor> executor,
                            ClusterClientCursorParams&& params,
                            boost::optional<LogicalSessionId> lsid);

    ~ClusterClientCursorImpl() final;

    /**
     * Records the process-wide change stream accounting in 'metrics' (a 'takeLifetimeMetrics()'
     * snapshot) when a cursor about to be replaced in place is torn down without a replacement,
     * so the logical stream's lifespan and read counters are still counted.
     */
    static void recordOrphanedLifetimeMetrics(OperationContext* opCtx,
                                              const LifetimeMetrics& metrics);

private:
    /**
     * Constructs the pipeline of MergerPlanStages which will be used to answer the query.
     */
    std::unique_ptr<RouterExecStage> buildMergerPlan(
        OperationContext* opCtx,
        std::shared_ptr<executor::TaskExecutor> executor,
        ClusterClientCursorParams* params);

    /**
     * Records the change stream cursor open metrics. A replacement cursor from an in-place
     * rebuild is not counted as a newly opened stream.
     */
    void recordChangeStreamCursorOpenMetrics(OperationContext* opCtx);

    ClusterClientCursorParams _params;

    // Number of documents already returned by next().
    long long _numReturnedSoFar = 0;

    // Cumulative count and size in bytes of the documents returned to the client. Only accumulated
    // for change stream cursors, and recorded to the
    // changeStreams.cursor.{docsReturned,bytesReturned} throughput counters incrementally as each
    // batch is returned to the client.
    long long _docsReturned = 0;
    long long _bytesReturned = 0;

    // Watermarks tracking how much of _docsReturned / _bytesReturned has already been reported to
    // the global change stream throughput counters, so each batch only records its own delta.
    long long _lastReportedDocsReturned = 0;
    long long _lastReportedBytesReturned = 0;

    // Watermarks tracking how much of the docsExamined / bytesRead totals aggregated from the
    // shards (in '_metrics') has already been reported to the global change stream throughput
    // counters, so each batch only records its own delta.
    long long _lastReportedDocsExamined = 0;
    long long _lastReportedBytesRead = 0;

    // '_numReturnedSoFar' as of the most recent batch handed to the client. Used to drop the
    // accounting of an in-progress batch an in-place rebuild discards, so re-fetched events are
    // not counted twice.
    long long _lastReportedNumReturnedSoFar = 0;

    // The root stage of the pipeline used to return the result set, merged from the remote nodes.
    std::unique_ptr<RouterExecStage> _root;

    // Remote metrics carried from the cursor this one replaced during an in-place rebuild; merged
    // into the next 'takeRemoteMetrics()' call.
    boost::optional<query_stats::DataBearingNodeMetrics> _remoteMetricsFromReplacedCursor;

    // Stores documents queued by queueResult(). BSONObjs within the stashed results must be owned.
    std::queue<ClusterQueryResult> _stash;

    // Stores the logical session id for this cursor.
    boost::optional<LogicalSessionId> _lsid;

    // The OperationContext that we're executing within. This can be updated if necessary by using
    // detachFromOperationContext() and reattachToOperationContext().
    OperationContext* _opCtx = nullptr;

    // Whether the originating command was a rawData operation.
    bool _rawData = false;
    // The IFR context this cursor's plan was built under. Restored onto each getMore's
    // OperationContext so remote dispatch stamps the same flag values the plan was planned with.
    std::shared_ptr<IncrementalFeatureRolloutContext> _ifrContext;

    // The time the cursor was created.
    Date_t _createdDate;

    // Set when this cursor's change stream lifespan accounting is handed to a replacement during
    // an in-place rebuild. When true, kill() does not record the lifespan; the replacement records
    // it once for the whole logical stream.
    bool _changeStreamLifespanMoved = false;

    // The time when the cursor was last unpinned, i.e. the end of the last getMore.
    Date_t _lastUseDate;

    // The hash of the canonical query encoding CanonicalQuery::QueryShapeString. To be used for
    // slow query logging.
    boost::optional<uint32_t> _planCacheShapeHash;

    // The hash of the query_shape::QueryShape.
    boost::optional<query_shape::QueryShapeHash> _queryShapeHash;

    // Retains the originating settings for $currentOp on subsequent getMore requests.
    const query_settings::QuerySettings _querySettings;

    // Whether ClusterClientCursor::next() was interrupted due to MaxTimeMSExpired.
    bool _maxTimeMSExpired = false;

    // Whether to omit information about the getmore that uses this cursor from currentop and the
    // profiler.
    bool _shouldOmitDiagnosticInformation = false;

    // If boost::none, queryStats should not be collected for this cursor.
    boost::optional<std::size_t> _queryStatsKeyHash;

    // The Key used by query stats to generate the query stats store key.
    std::unique_ptr<query_stats::Key> _queryStatsKey;

    bool _isChangeStreamQuery = false;

    // True iff this change stream cursor was opened on the v2 precise shard-targeting path. Used by
    // the router getMore precondition to kill-and-resume the cursor if the IFR flag is turned off.
    bool _usesChangeStreamV2ShardTargeting = false;

    // True iff this change stream cursor was opened with 'showEndOfTransaction: required'. Used by
    // the router getMore precondition to fail the cursor if the feature is turned off.
    bool _requiresEndOfTransaction = false;

    // The unredacted originating command, retained only for change stream cursors so an
    // end-of-transaction rebuild can re-run the client's full command even when
    // '_params.originatingCommandObj' was redacted for diagnostics. Empty otherwise.
    BSONObj _originatingCommandForEndOfTransactionRebuild;

    // Number of end-of-transaction backfill rebuilds performed so far, preserved across a
    // transparent rebuild.
    int _endOfTransactionRebuildCount = 0;

    // The resume token returned to the consumer with the most recent batch. Unlike
    // 'getPostBatchResumeToken()', it excludes events pulled from the merger but held back in the
    // stash, so it is the correct suppression point when the stream is rebuilt after an
    // end-of-transaction lookback.
    BSONObj _resumeTokenForEndOfTransactionRebuild;

    // Tracks if kill() has been called on the cursor. Multiple calls to kill() is an error.
    bool _hasBeenKilled = false;
};

}  // namespace mongo
