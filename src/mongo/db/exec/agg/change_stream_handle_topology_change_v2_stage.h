// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/exec/agg/change_stream_handle_topology_change_v2_metrics.h"
#include "mongo/db/exec/agg/stage.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/pipeline/change_stream.h"
#include "mongo/db/pipeline/change_stream_reader_builder.h"
#include "mongo/db/pipeline/change_stream_shard_targeter.h"
#include "mongo/db/pipeline/data_to_shards_allocation_query_service.h"
#include "mongo/db/pipeline/document_source.h"
#include "mongo/db/pipeline/expression_context.h"
#include "mongo/db/pipeline/resume_token.h"
#include "mongo/db/pipeline/variables.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/s/query/exec/merge_cursors_stage.h"
#include "mongo/stdx/unordered_set.h"
#include "mongo/util/modules.h"
#include "mongo/util/time_support.h"

#include <memory>
#include <string_view>

#include <boost/optional/optional.hpp>
#include <boost/smart_ptr/intrusive_ptr.hpp>

namespace mongo::exec::agg {

/**
 * An internal stage used as part of the V2 change streams infrastructure, to listen for events that
 * describe topology changes to the cluster. This stage is responsible for opening and closing
 * remote cursors on these shards as needed.
 */
class ChangeStreamHandleTopologyChangeV2Stage final : public Stage {
public:
    /**
     * Possible states of the internal state machine used inside doGetNext and its callees.
     */
    enum class State {
        // Start state. Will always transition to another state.
        kUninitialized,

        // Waiting state: waiting for future cluster time to arrive. Can be entered multiple times.
        kWaiting,

        // Fetching initialization. Will only be entered once during the lifetime of the stage and
        // will always transition to another state.
        kFetchingInitialization,

        // Get the individual change events. Can be entered repeatedly. Only reachable in strict
        // mode.
        kFetchingGettingChangeEvent,

        // Start a change stream segment. Can be entered repeatedly. Only reachable in
        // ignoreRemovedShards mode.
        kFetchingStartingChangeStreamSegment,

        // Get the individual change events in normal mode. Can be entered repeatedly. Only
        // reachable in ignoreRemovedShards mode.
        kFetchingNormalGettingChangeEvent,

        // Get the individual change events in degraded mode. Can be entered repeatedly. Only
        // reachable in ignoreRemovedShards mode.
        kFetchingDegradedGettingChangeEvent,

        // Downgrade change stream reader to v1. This is a terminal state.
        kDowngrading,

        // Some error has happened. This is a terminal state.
        kFinal,
    };

    /**
     * Generic interface for waiting until a certain deadline has been reached.
     */
    class DeadlineWaiter {
    public:
        virtual ~DeadlineWaiter() = default;

        /**
         * Wait until the specified deadline has been reached, the OperationContext's deadline has
         * expired, the OperationContext has been killed/interrupted or another error occurs.
         *
         * Behavior:
         * - if the deadline has been reached, but the OperationContext's own deadline has not been
         * exceeded, simply returns.
         * - if the OperationContext's deadline has been exceeded, throws a timelimit exceeded
         * exception whose error code can vary based on how the OperationContext is configured.
         * - in case the OperationContext as interrupted, marked as killed or the corresponding
         * client has disconnected, throws a DBException that can have several different error
         * codes, e.g. 'ClientMarkedKilled', 'InterruptedAtShutdown', the specific error code used
         * when the client disconnects.
         */
        virtual void waitUntil(OperationContext* opCtx, Date_t deadline) = 0;
    };

    /**
     * An interface used to open and close cursors.
     */
    class CursorManager {
    public:
        virtual ~CursorManager() = default;

        /**
         * Initializes the object before the first cursors are actually opened. The resumeToken data
         * should be used to set the high-water mark in the 'AsyncResultsMerger' here in normal
         * mode, as well as the 'AsyncResultsMerger' can be told to recognize control events.
         */
        virtual void initialize(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                ChangeStreamHandleTopologyChangeV2Stage* stage,
                                const ResumeTokenData& resumeTokenData) = 0;

        /**
         * Marks that the first batch of cursor requests has succeeded. Strict mode calls this after
         * initialization; ignore-removed-shards mode calls it after the first successful segment
         * start. Config server cursors opened after this point must not inherit the
         * end-of-transaction backfill floor.
         */
        virtual void completeInitialCursorBatch() = 0;

        /**
         * Opens cursors on data-bearing shards using the given cluster time for the resume token.
         */
        virtual void openCursorsOnDataShards(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                             OperationContext* opCtx,
                                             Timestamp atClusterTime,
                                             const stdx::unordered_set<ShardId>& shardIds) = 0;

        /**
         * Opens a cursor on the config server using the given cluster time for the resume token.
         * 'opensDataShardsInSameBatch' is true when the same batch of cursor requests also opens
         * data shard cursors. The whole-cluster targeter opens both in one batch, so the config
         * server cursor alone does not mean the stream has no initial data shard set.
         */
        virtual void openCursorOnConfigServer(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                              OperationContext* opCtx,
                                              Timestamp atClusterTime,
                                              bool opensDataShardsInSameBatch) = 0;

        /**
         * Closes the cursors for the specified data shards.
         */
        virtual void closeCursorsOnDataShards(const stdx::unordered_set<ShardId>& shardIds) = 0;

        /**
         * Closes the cursor on the config server.
         */
        virtual void closeCursorOnConfigServer(OperationContext* opCtx) = 0;

        /**
         * Returns true if there is a cursor open on the config server.
         */
        virtual bool isCursorOnConfigServerOpen() const = 0;

        /**
         * Returns the shards ids of the currently targeted data shards.
         */
        virtual const stdx::unordered_set<ShardId>& getCurrentlyTargetedDataShards() const = 0;

        /**
         * Returns the change stream object.
         */
        virtual const ChangeStream& getChangeStream() const = 0;

        /**
         * Returns the timestamp for the current high-water mark.
         */
        virtual Timestamp getTimestampFromCurrentHighWaterMark() const = 0;

        /**
         * Returns the timestamp of the client-visible high water mark, or a null timestamp if the
         * results merger has not established one yet. Unlike the internal high water mark above,
         * this one is never rolled back and, while promise-based advancement is disabled (bounded
         * segments in ignore-removed-shards mode), advances only with events actually returned.
         */
        virtual Timestamp getTimestampFromClientHighWaterMark() const = 0;

        /**
         * Enables the undo-buffering in the underlying results merger of the mergeCursors stage.
         */
        virtual void enableUndoNextMode() = 0;

        /**
         * Disables the undo-buffering in the underlying results merger of the mergeCursors stage.
         */
        virtual void disableUndoNextMode() = 0;

        /**
         * Undoes the effects of the previous 'next()' call in the underlying results merger of the
         * mergeCursors stage.
         */
        virtual void undoGetNext() = 0;

        /**
         * Undoes the effects of the previous 'next()' call in the underlying results merger of the
         * mergeCursors stage and sets its high water mark to the value specified in
         * 'highWaterMark', using a high water mark token.
         */
        virtual void setHighWaterMark(Timestamp highWaterMark) = 0;

        /**
         * Sets an exclusive upper bound on the cluster time of shard promises that may advance the
         * client-visible high water mark. Used while reading a bounded change stream segment in
         * ignore-removed-shards mode, where a shard promise may point beyond the segment end and
         * therefore must not be exposed to the client. 'boost::none' allows all promises, and the
         * null Timestamp blocks all adoption.
         */
        virtual void setPromisedSortKeyHighWaterMarkUpperBound(
            boost::optional<Timestamp> upperBound) = 0;
    };

    /**
     * A struct containing the inputs for this stage as well as the concrete implementations of the
     * interfaces that are used by the stage.
     */
    struct Parameters {
        // The underlying change stream.
        ChangeStream changeStream;

        // The resumeToken when opening the change stream.
        ResumeTokenData resumeToken;

        // The minimum distance in time in seconds between two adjacent config server polls for the
        // historical shard placement information when the change stream is opened at a future time.
        int minAllocationToShardsPollPeriodSecs;

        // A concrete implementation for waiting until a deadline (used in state kWaiting).
        std::unique_ptr<DeadlineWaiter> deadlineWaiter;

        // A concrete implementation of the 'CursorManager'.
        std::shared_ptr<CursorManager> cursorManager;

        // A concrete 'ChangeStreamReaderBuilder' implementation. Not owned by the 'Parameters'
        // object! The pointed-to object must remain valid until the lifetime of the 'Parameters'
        // object ends.
        ChangeStreamReaderBuilder* changeStreamReaderBuilder;

        // A concrete 'DataToShardsAllocationQueryService' implementation. Not owned by the
        // 'Parameters' object! The pointed-to object must remain valid until the lifetime of the
        // 'Parameters' object ends.
        DataToShardsAllocationQueryService* dataToShardsAllocationQueryService;
    };

    ChangeStreamHandleTopologyChangeV2Stage(const boost::intrusive_ptr<ExpressionContext>& expCtx,
                                            std::shared_ptr<Parameters> params,
                                            ChangeStreamTopologyChangeV2MetricsRecorder metrics =
                                                getChangeStreamTopologyChangeV2MetricsRecorder());

    /**
     * Decrements the degraded gauge if it is still counted, in case 'doDispose()' was never
     * called for this stage. Delegates to the same idempotent logic as 'doDispose()'.
     */
    ~ChangeStreamHandleTopologyChangeV2Stage() override;

    /**
     * Returns a string representation of the state name.
     */
    static std::string_view stateToString(State state);

    /**
     * Returns the predecessor stage in the pipeline, which is always a 'MergeCursorsStage'.
     */
    exec::agg::MergeCursorsStage* getSourceStage() const;

    /**
     * Advances the client-visible post-batch resume token tracked by the underlying results merger
     * to the resume token of 'event'. Used by the end-of-transaction synthesis stage, whose
     * synthesized events are user-visible but are derived from control events that the merger would
     * otherwise degrade to a high-water-mark token. Without this, a batch that ends with a
     * synthesized event could expose a post-batch resume token that precedes the event, so the
     * event could be replayed on resume.
     */
    void advancePostBatchResumeToken(const Document& event);

    /**
     * Returns the cluster time up to which this stream has finished reading, used as the clock for
     * evicting overdue end-of-transaction entries; a null timestamp means no progress is known yet.
     * It is derived from the client-visible high water mark rather than the internal one: eviction
     * is irreversible, and the internal mark can run past the end of a bounded segment on shard
     * promises and is explicitly rewound at segment boundaries, whereas the client mark is never
     * rolled back and does not advance on promises while a bounded segment is read. While a
     * bounded segment is active the result is additionally clamped below the segment end.
     */
    Timestamp getEvictionProgress() const;

    /**
     * Returns the data shards this stage currently reads from. Unlike the shard registry, the set
     * changes only when the stage handles a topology event, so it reflects cluster membership at
     * the stream's position: a shard leaves the set exactly when its cursor is closed, which
     * discards its buffered results coherently, and a registry refresh that is merely observed
     * earlier cannot remove a shard whose records are still being delivered.
     */
    const stdx::unordered_set<ShardId>& getTargetedDataShards() const;

    /**
     * Extracts the cluster timestamp from the input document, via the '_id' field.
     * Requires the document to contain an '_id' field with the proper contents.
     */
    static Timestamp extractTimestampFromDocument(const Document& input);

    // Test-only methods.
    // TODO SERVER-112709: Remove 'MONO_MOD_PRIVATE' macros once
    // 'document_source_change_stream_handle_topology_change_v2_test.cpp' is split into two tests.
    // ------------------

    /**
     * Returns the '_lastAllocationToShardsRequestTime' value for testing.
     */
    [[MONGO_MOD_PRIVATE]] Date_t getLastAllocationToShardsRequestTime_forTest() const {
        return _lastAllocationToShardsRequestTime;
    }

    /**
     * Sets the value of '_lastAllocationToShardsRequestTime' value for testing.
     */
    [[MONGO_MOD_PRIVATE]] void setLastAllocationToShardsRequestTime_forTest(
        Date_t lastRequestTime) {
        _lastAllocationToShardsRequestTime = lastRequestTime;
    }

    /**
     * Returns the '_segmentStartTimestamp' value for testing.
     */
    [[MONGO_MOD_PRIVATE]] const boost::optional<Timestamp>& getSegmentStartTimestamp_forTest()
        const {
        return _segmentStartTimestamp;
    }

    /**
     * Sets the value of '_segmentStartTimestamp' value for testing.
     */
    [[MONGO_MOD_PRIVATE]] void setSegmentStartTimestamp_forTest(Timestamp ts) {
        _segmentStartTimestamp = ts;
    }

    /**
     * Returns the '_segmentEndTimestamp' value for testing.
     */
    [[MONGO_MOD_PRIVATE]] const boost::optional<Timestamp>& getSegmentEndTimestamp_forTest() const {
        return _segmentEndTimestamp;
    }

    /**
     * Sets the value of '_segmentEndTimestamp' value for testing.
     */
    [[MONGO_MOD_PRIVATE]] void setSegmentEndTimestamp_forTest(Timestamp ts) {
        _segmentEndTimestamp = ts;
    }

    /**
     * Returns the current state.
     */
    [[MONGO_MOD_PRIVATE]] State getState_forTest() const {
        return _state;
    }

    /**
     * Injects the current start state for testing, and optionally validates the state transition.
     */
    [[MONGO_MOD_PRIVATE]] void setState_forTest(State state, bool validateStateTransition);

    /**
     * Records an entry into 'state' via '_metrics', bypassing '_setState()''s transition
     * validation so tests can exercise every state's counter directly.
     */
    [[MONGO_MOD_PRIVATE]] void recordStateEntry_forTest(State state) const {
        _recordStateEntry(state);
    }

    /**
     * Runs a single iteration of the internal state machine for testing.
     */
    [[MONGO_MOD_PRIVATE]] boost::optional<DocumentSource::GetNextResult>
    runGetNextStateMachine_forTest();

    // Maximum number of 'ShardNotFound' errors in a row that the stage will accept in the
    // 'FetchingStartingChangeStreamSegment' state before running into a tassert. This is a
    // safeguard to prevent infinite fail loops.
    static constexpr int kMaxShardNotFoundFailuresInARow = 20;

private:
    /**
     * Produces the next document. Will dispatch to the internal state machine until there is
     * something to return or an error occurred.
     */
    GetNextResult doGetNext() final;

    /**
     * Releases resources held by this stage. If the stage is torn down while in degraded mode, no
     * state-machine transition fires anymore, so the currently-degraded gauge is decremented here
     * to avoid leaking the count.
     */
    void doDispose() final;

    /**
     * Decrements the currently-degraded gauge if it is still counted. Idempotent via
     * '_degradedCounted', so it is safe to call from both 'doDispose()' and the destructor.
     */
    void _decrementDegradedIfCounted();

    /**
     * Runs a single iteration of the internal state machine.
     */
    boost::optional<DocumentSource::GetNextResult> _runGetNextStateMachine();

    /**
     * Sets the state to 'newState'.
     */
    void _setState(State newState);

    /**
     * Counts an entry into 'newState' via '_metrics'. Must only be called for transitions that
     * passed the validation in '_setState()': in particular 'kUninitialized' is unreachable
     * (transitions back to it are forbidden) and has no counter.
     */
    void _recordStateEntry(State newState) const;

    /**
     * Asserts that the current state is equal to 'expectedState' and the change stream's read mode
     * is equal to 'expectedMode' (if set). Will tassert otherwise.
     */
    void _assertState(State expectedState,
                      boost::optional<ChangeStreamReadMode> expectedMode,
                      std::string_view context) const;

    /**
     * Asserts that the change stream was opened in strict mode.
     */
    void _assertStrictMode(std::string_view context) const;

    /**
     * Returns true if 'controlEvent' is a topology control event. Accounting control events belong
     * to the downstream end-of-transaction synthesis stage and must be passed through unchanged.
     * Keys on the control-event metadata flag and its category, never on the operation type alone.
     */
    static bool _isTopologyControlEvent(const Document& controlEvent);

    /**
     * Ensures that the '_shardTargeter' instance variable is populated with a valid shard targeter
     * object.
     */
    void _ensureShardTargeter();

    /**
     * If 'input' is a resume-gap error event built by the server, refreshes the targeted shards as
     * of the earliest oplog timestamp after the gap, since the placement change control events
     * inside the gap may be lost. Called in the strict and normal fetching states. The caller
     * always returns 'input'. If the stream must be downgraded to v1, the state becomes
     * 'kDowngrading' and the next call to getNext() triggers the downgrade.
     */
    void _retargetIfResumeGap(const DocumentSource::GetNextResult& input);

    /**
     * Passes the placement change 'event' to the shard targeter in the strict or normal fetching
     * state, and opens and closes the cursors it requests. 'placementChangeTime' is the cluster
     * time of the change, read from the sort key of 'event' if not set; it is only needed when a
     * 'ShardNotFound' error moves the stream to a new or degraded segment. Returns EOF if the
     * stream must be downgraded to v1, and none otherwise.
     */
    boost::optional<DocumentSource::GetNextResult> _handlePlacementChange(
        const Document& event,
        boost::optional<Timestamp> placementChangeTime,
        std::string_view context);

    /**
     * Logs the decision result of a ShardTargeter invocation for a specific context.
     * There are 3 variants of this function supporting slightly different additional parameters to
     * be logged.
     */
    void _logShardTargeterDecision(std::string_view context,
                                   ShardTargeterDecision targeterResult) const;
    void _logShardTargeterDecision(std::string_view context,
                                   ShardTargeterDecision targeterResult,
                                   const Document& event) const;
    void _logShardTargeterDecision(std::string_view context,
                                   ShardTargeterDecision targeterResult,
                                   Timestamp segmentBegin,
                                   Timestamp segmentEnd) const;

    /**
     * Queries the data-to-shards allocation status for the specified cluster time. Updates
     * '_lastAllocationToShardsRequestTime' with the current date/time as a side-effect.
     */
    AllocationToShardsStatus _getAllocationToShardsStatus(Timestamp clusterTime);

    boost::optional<DocumentSource::GetNextResult> _handleStateUninitialized();
    boost::optional<DocumentSource::GetNextResult> _handleStateWaiting();
    boost::optional<DocumentSource::GetNextResult> _handleStateFetchingInitialization();
    boost::optional<DocumentSource::GetNextResult> _handleStateFetchingGettingChangeEvent();
    boost::optional<DocumentSource::GetNextResult>
    _handleStateFetchingStartingChangeStreamSegment();
    boost::optional<DocumentSource::GetNextResult> _handleStateFetchingNormalGettingChangeEvent();
    boost::optional<DocumentSource::GetNextResult> _handleStateFetchingDegradedGettingChangeEvent();
    [[noreturn]] void _handleStateDowngrading();

    // Input parameters and dependencies for the stage.
    const std::shared_ptr<Parameters> _params;

    // The current state that the state machine for 'doGetNext()' and its callees is in.
    State _state = State::kUninitialized;

    // Metrics recorder for this stage's state machine, injected at construction.
    ChangeStreamTopologyChangeV2MetricsRecorder _metrics;

    // Whether this stage is currently counted in the 'changeStreams.shardTargeting.degraded'
    // gauge. Tracked separately from '_state' so that the gauge adjustment is idempotent across
    // the exit transition in '_setState()' and the decrement in 'doDispose()'.
    bool _degradedCounted = false;

    // If an exception was caught during processing, the exception status will be recorded here, and
    // the same exception will be re-thrown for any further invocation of 'doGetNext()'.
    Status _lastError = Status::OK();

    // Contains the time of the last allocationToShards query that this stage has made.
    // This is used to throttle placement history requests on the config server.
    Date_t _lastAllocationToShardsRequestTime;

    // The number of "ShardNotFound' failures in a row that the stage has seen in the state
    // 'FetchingStartingChangeStreamSegment'. We are keeping track of this to be able to break out
    // of infinite fail loops.
    int _shardNotFoundFailuresInARow = 0;

    // Instance to determine the set of tracked shards and to manage (open/close) cursors to these
    // shards.
    std::unique_ptr<ChangeStreamShardTargeter> _shardTargeter;

    // Indicates the start time of the current change stream segment. Only used in
    // ignoreRemovedShards mode.
    boost::optional<Timestamp> _segmentStartTimestamp;

    // Indicates the end time of the current change stream segment. Only used in ignoreRemovedShards
    // mode.
    boost::optional<Timestamp> _segmentEndTimestamp;
};

}  // namespace mongo::exec::agg
