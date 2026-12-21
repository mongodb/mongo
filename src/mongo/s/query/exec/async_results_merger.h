// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/baton.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/client_cursor/cursor_id.h"
#include "mongo/db/query/client_cursor/cursor_response.h"
#include "mongo/db/query/client_cursor/release_memory_gen.h"
#include "mongo/db/query/query_stats/data_bearing_node_metrics.h"
#include "mongo/db/query/tailable_mode_gen.h"
#include "mongo/db/server_options.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/executor/task_executor.h"
#include "mongo/s/query/exec/async_results_merger_params_gen.h"
#include "mongo/s/query/exec/cluster_query_result.h"
#include "mongo/s/query/exec/next_high_watermark_determining_strategy.h"
#include "mongo/s/query/exec/shard_tag.h"
#include "mongo/s/transaction_router.h"
#include "mongo/stdx/unordered_set.h"
#include "mongo/util/concurrency/with_lock.h"
#include "mongo/util/duration.h"
#include "mongo/util/functional.h"
#include "mongo/util/future.h"
#include "mongo/util/intrusive_counter.h"
#include "mongo/util/modules.h"
#include "mongo/util/net/hostandport.h"
#include "mongo/util/overloaded_visitor.h"

#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <queue>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <absl/container/btree_set.h>
#include <absl/container/inlined_vector.h>
#include <boost/intrusive_ptr.hpp>
#include <boost/move/utility_core.hpp>
#include <boost/optional.hpp>
#include <boost/optional/optional.hpp>

namespace mongo {
using namespace std::literals::string_view_literals;

class CursorResponse;

/**
 * Given a set of cursorIds across one or more shards, the AsyncResultsMerger calls getMore on the
 * cursors to present a single sorted or unsorted stream of documents.
 *
 * (A cursor-generating command (e.g. the find command) is one that establishes a ClientCursor and a
 * matching cursorId on the remote host. In order to retrieve all document results, getMores must be
 * issued against each of the remote cursors until they are exhausted).
 *
 * The ARM offers a non-blocking interface: if no results are immediately available on this host for
 * retrieval, calling nextEvent() schedules work on the remote hosts in order to generate further
 * results. The event is signaled when further results are available.
 *
 * Work on remote nodes is accomplished by scheduling remote work in TaskExecutor's event loop.
 *
 * Task-scheduling behavior differs depending on whether there is a sort. If the result documents
 * must be sorted, we pass the sort through to the remote nodes and then merge the sorted streams.
 * This requires waiting until we have a response from every remote before returning results.
 * Without a sort, we are ready to return results as soon as we have *any* response from a remote.
 *
 * On any error, the caller is responsible for shutting down the ARM using the kill() method.
 */
class AsyncResultsMerger : public std::enable_shared_from_this<AsyncResultsMerger> {
    AsyncResultsMerger(const AsyncResultsMerger&) = delete;
    AsyncResultsMerger& operator=(const AsyncResultsMerger&) = delete;

    friend class ResultsMergerTestFixture;

public:
    // When mongos has to do a merge in order to return results to the client in the correct sort
    // order, it requests a sortKey meta-projection using this field name.
    static constexpr std::string_view kSortKeyField = "$sortKey"sv;

    // The expected sort key pattern when 'compareWholeSortKey' is true.
    static const BSONObj kWholeSortKeySortPattern;

    /**
     * Helper type for storing the additional transaction participants extracted from a shard
     * response. We need to first buffer the metadata about additional transaction participants when
     * we receive an async response in the network thread. This is because the async callback that
     * runs in the network thread cannot access the OperationContext nor the transaction router in a
     * safe way. The buffered metadata will be processed whenever the 'AsyncResultsMerger' is
     * detached from the OperationContext or when the next ready event is consumed.
     */
    struct RemoteResponse {
        ShardId shardId;
        TransactionRouter::ParsedParticipantResponseMetadata parsedMetadata;
    };

    // The per-remote lifecycle state, held by 'RemoteCursorData::state'. Models the remote's
    // outstanding asynchronous work. These are public nested types so tests can name them.
    struct Idle {};

    struct GetMoreInFlight {
        executor::TaskExecutor::CallbackHandle cbHandle;
    };

    struct InBackoff {
        // Cancelling this runs the timer callback early with 'CallbackCanceled'. Both 'kill()'
        // and 'closeShardCursors()' cancel it through 'cancelAsyncWork()'. It always names the live
        // timer: a callback which re-arms itself under 'stallArmRetryBackoff' publishes
        // its new handle here through '_rearmBackoff()' rather than scheduling behind the ARM's
        // back.
        executor::TaskExecutor::CallbackHandle timerCallbackHandle;
    };

    using RemoteState = std::variant<Idle, GetMoreInFlight, InBackoff>;

    // Returns whether 'state' describes outstanding async work (a getMore or a backoff timer).
    static bool isInFlight(const RemoteState& state) {
        return std::visit(OverloadedVisitor{[](const Idle&) { return false; },
                                            [](const GetMoreInFlight&) { return true; },
                                            [](const InBackoff&) {
                                                return true;
                                            }},
                          state);
    }

    // Returns the name of the alternative held in 'state' ("Idle", "GetMoreInFlight", or
    // "InBackoff"), for logging and test diagnostics.
    static std::string_view stateName(const RemoteState& state);

    /**
     * Factory function to create an 'AsyncResultsMerger' instance. Calling this method is the only
     * allowed way to create an 'AsyncResultsMerger'.
     *
     * Takes ownership of the cursors from ClusterClientCursorParams by storing their cursorIds and
     * the hosts on which they exist in '_remotes'.
     *
     * Additionally copies each remote's first batch of results, if one exists, into that remote's
     * docBuffer. If a sort is specified in the ClusterClientCursorParams, places the remotes with
     * buffered results onto _mergeQueue.
     *
     * The TaskExecutor* must remain valid for the lifetime of the AsyncResultsMerger.
     *
     * Must only be called with a valid, non-nullptr 'opCtx'.
     * If 'opCtx' may be deleted before this AsyncResultsMerger finishes, the caller must call
     * detachFromOperationContext() before deleting 'opCtx', and call reattachToOperationContext()
     * with a new, valid OperationContext before the next use.
     */
    static std::shared_ptr<AsyncResultsMerger> create(
        OperationContext* opCtx,
        std::shared_ptr<executor::TaskExecutor> executor,
        AsyncResultsMergerParams params);

    /**
     * In order to be destroyed, either the ARM must have been kill()'ed or all cursors must have
     * been exhausted. This is so that any unexhausted cursors are cleaned up by the ARM.
     */
    virtual ~AsyncResultsMerger();

    /**
     * Returns a const reference to the parameters.
     */
    const AsyncResultsMergerParams& params() const;

    /**
     * Returns true if all of the remote cursors are exhausted.
     */
    bool remotesExhausted() const;

    /**
     * Returns true if there are no more results to return: all remote cursors have cursor ID 0
     * and all per-remote document buffers are empty. This is a non-destructive check.
     */
    bool isEOF() const;

    /**
     * Sets the maxTimeMS value that the ARM should forward with any internally issued getMore
     * requests.
     * The effectively used value of maxTimeMS is capped to 1000ms for tailable, awaitData queries
     * in case there is more than one remote cursor.
     *
     * Returns a non-OK status if this cursor type does not support maxTimeMS on getMore (i.e. if
     * the cursor is not tailable + awaitData).
     */
    Status setAwaitDataTimeout(Milliseconds awaitDataTimeout);

    /**
     * Returns the user-specified maxTimeMS value that is sent along with requests to remote shards,
     * if set.
     */
    [[MONGO_MOD_PRIVATE]] boost::optional<Milliseconds> getAwaitDataTimeout_forTest() const;

    /**
     * Returns the effective maxTimeMS value that is sent along with requests to remote shards, if
     * set. This value can differ from the value the user specified, based on the number of remotes
     * that are managed by the ARM.
     */
    boost::optional<Milliseconds> getEffectiveAwaitDataTimeout_forTest() const;

    /**
     * Signals to the AsyncResultsMerger that the caller is finished using it in the current
     * context.
     */
    void detachFromOperationContext();

    /**
     * Provides a new OperationContext to be used by the AsyncResultsMerger - the caller must call
     * detachFromOperationContext() before 'opCtx' is deleted.
     */
    void reattachToOperationContext(OperationContext* opCtx);

    /**
     * Checks if the 'proposed' high water mark is greater or equal to 'current' high water mark,
     * w.r.t. to the 'sortKeyPattern'. Returns true if 'proposed' compares greater or equal to
     * 'current', false otherwise.
     */
    static bool checkHighWaterMarkIsMonotonicallyIncreasing(const BSONObj& current,
                                                            const BSONObj& proposed,
                                                            const BSONObj& sortKeyPattern);

    /**
     * Returns true if there is no need to schedule remote work in order to take the next action.
     * This means that either
     *   --there is a buffered result which we can return,
     *   --or all of the remote cursors have been closed and we are done,
     *   --or an error was received and the next call to nextReady() will return an error status,
     *   --or the ARM has been killed and is in the process of shutting down. In this case,
     *   nextReady() will report an error when called.
     *
     * A return value of true indicates that it is safe to call nextReady().
     */
    bool ready();

    /**
     * If there is a result available that has already been retrieved from a remote node and
     * buffered, then return it along with an ok status.
     *
     * If we have reached the end of the stream of results, returns boost::none along with an ok
     * status.
     *
     * If this AsyncResultsMerger is fetching results from a remote cursor tailing a capped
     * collection, may return an empty ClusterQueryResult before end-of-stream. (Tailable cursors
     * remain open even when there are no further results, and may subsequently return more results
     * when they become available.) The calling code is responsible for handling multiple empty,
     * ClusterQueryResult return values, keeping the cursor open in the tailable case.
     *
     * If there has been an error received from one of the shards, or there is an error in
     * processing results from a shard, then a non-ok status is returned.
     *
     * Invalid to call unless ready() has returned true (i.e., invalid to call if getting the next
     * result requires scheduling remote work).
     */
    StatusWith<ClusterQueryResult> nextReady();

    /**
     * Schedules remote work as required in order to make further results available. If there is an
     * error in scheduling this work, returns a non-ok status. On success, returns an event handle.
     * The caller can pass this event handle to 'executor' in order to be blocked until further
     * results are available.
     *
     * Invalid to call unless ready() has returned false (i.e. invalid to call if the next result is
     * available without scheduling remote work).
     *
     * Also invalid to call if there is an outstanding event, created by a previous call to this
     * function, that has not yet been signaled. If there is an outstanding unsignaled event,
     * returns an error.
     *
     * If there is a sort, the event is signaled when there are buffered results for all
     * non-exhausted remotes.
     * If there is no sort, the event is signaled when some remote has a buffered result.
     */
    StatusWith<executor::TaskExecutor::EventHandle> nextEvent();

    /**
     * Schedules a getMore on any remote hosts which:
     *  - Do not have an error status set already.
     *  - Don't already have a request outstanding.
     *  - We don't currently have any results buffered.
     *  - Are not exhausted (have a non-zero cursor id).
     * Returns an error if any of the remotes responded with an error, or if we encounter an error
     * while scheduling the getMore requests..
     *
     * In most cases users should call nextEvent() instead of this method, but this can be necessary
     * if the caller of nextEvent() calls detachFromOperationContext() before the event is signaled.
     * In such cases, the ARM cannot schedule getMores itself, and will need to be manually prompted
     * after calling reattachToOperationContext().
     *
     * It is illegal to call this method if the ARM is not attached to an OperationContext.
     */
    Status scheduleGetMores();

    Status releaseMemory();

    /**
     * Adds the specified shard cursors to the set of cursors to be merged.  The results from the
     * new cursors will be returned as normal through nextReady().
     */
    void addNewShardCursors(std::vector<RemoteCursor>&& newCursors,
                            const ShardTag& tag = ShardTag::kDefault);

    /**
     * Closes and removes all cursors belonging to any of the specified shardIds. All in-flight
     * requests to any of these remote cursors will be canceled and discarded.
     * All results from the to-be closed remotes that have already been received by this
     * 'AsyncResultsMerger' but have not been consumed will be kept. They can be consumed normally
     * via the 'nextReady()' method.
     * Closing remote cursors is only supported for tailable, awaitData cursors.
     */
    void closeShardCursors(const stdx::unordered_set<ShardId>& shardIds, const ShardTag& tag);

    /**
     * Returns true if the cursor was opened with 'allowPartialResults:true' and results are not
     * available from one or more shards.
     */
    bool partialResultsReturned() const;

    /**
     * Returns the number of remotes involved in this operation.
     */
    std::size_t getNumRemotes() const;

    /**
     * Returns the number of buffered response documents.
     */
    std::size_t getNumBufferedResponses_forTest() const;

    /**
     * Returns true if we have a cursor established for the specified shard and shard tag, false
     * otherwise.
     */
    bool hasCursorForShard_forTest(const ShardId& shardId,
                                   const ShardTag& tag = ShardTag::kDefault) const;

    /**
     * Returns the total number of buffered remote responses.
     */
    std::size_t numberOfBufferedRemoteResponses_forTest() const;

    /**
     * For sorted tailable cursors, returns the most recent available sort key. This guarantees that
     * we will never return any future results which precede this key. If no results are ready to be
     * returned, the returned value may be advanced to the lowest promised sortkey received from the
     * shards, provided that doing so would not regress the current high water mark. Returns an
     * empty BSONObj if no such sort key is available.
     */
    BSONObj getHighWaterMark();

    /**
     * Returns the high water mark to be exposed to the client as the post-batch resume token. This
     * is a monotonically increasing value that is never rolled back, even if the internal high
     * water mark is (e.g. when degraded-mode overfetch is undone). It is advanced by returned
     * documents, by explicit 'setHighWaterMark()' calls, and, subject to an optional upper bound,
     * by the minimum promised sort key received from the shards. See
     * 'setPromisedSortKeyHighWaterMarkUpperBound()'.
     */
    BSONObj getHighWaterMarkForClient();

    /**
     * Sets the current high water mark of the 'AsyncResultsMerger'. Called from change
     * streams-specific code in the 'ChangeStreamsHandleTopologyChangeV2' stage, when the initial
     * cursors for V2 change streams are opened. Also called for v2 change streams in degraded mode
     * when reversing the high water mark to the resume token of an already returned event.
     *
     * This setter intentionally permits rollback when degraded-mode overfetch is undone.
     */
    void setHighWaterMark(const BSONObj& highWaterMark);

    /**
     * Sets an upper bound on the cluster time of promised sort keys that may advance the
     * client-visible high water mark. A promise is adopted only if its cluster time is strictly
     * less than the bound. This is used for change streams that ignore removed shards while they
     * are reading a bounded change stream segment: a promise may have been made by a shard that is
     * about to be removed, and the segment end may be earlier than that promise, so adopting it
     * could expose a resume token beyond the current segment and skip events from the next segment.
     * Promises before the segment end are safe to adopt and keep the post-batch resume token
     * advancing while shards are idle.
     *
     * 'boost::none' means unbounded, which is the default and allows all promises to be adopted.
     * The null Timestamp ('Timestamp()') blocks all adoption; it is used before the first segment
     * end is known. The internal high water mark continues to advance from all promised sort keys,
     * regardless of this bound, so that the V2 stage can detect segment boundaries and avoid
     * stalling.
     */
    void setPromisedSortKeyHighWaterMarkUpperBound(boost::optional<Timestamp> upperBound);

    /**
     * Sets the strategy to determine the next high water mark.
     * Assumes that the 'AsyncResultsMerger' is in tailable, awaitData mode.
     */
    void setNextHighWaterMarkDeterminingStrategy(
        NextHighWaterMarkDeterminingStrategyPtr nextHighWaterMarkDeterminingStrategy);

    /**
     * Enables an undo mode in which the effects of the last 'nextReady()' call can be partially
     * reverted. In this mode, the 'AsyncResultsMerger' keeps track of the last result that was
     * returned by a call to 'nextReady()'. The effects of fetching the last result via
     * 'nextReady()' can then be "undone" by calling 'undoNextReady()'. The mode is shared: each
     * call must be matched by a call to 'disableUndoNextReadyMode()', and the mode stays on until
     * every user has disabled it.
     */
    void enableUndoNextReadyMode();

    /**
     * Ends one use of the undo mode. The mode, and the buffered undo result, end with the last
     * user. A call without a matching 'enableUndoNextReadyMode()' has no effect.
     */
    void disableUndoNextReadyMode();

    /**
     * Partially "undoes" the effects of the last 'nextReady()' call, by putting the last result
     * returned by 'nextReady()' into the 'AsyncResultMerger's document buffer for the shard it was
     * originally pulled from. For sorted mergers, it will also put back the result back into the
     * merge queue.
     *
     * The exact behavior of this method is as follows:
     * - The document produced by the previous call to 'nextReady()' will be put back into the
     *   document buffer of the original shard it came from.
     * - If no previous call to 'nextReady()' was made, or if the previous call returned EOF, then
     *   this method will tassert.
     *
     * Calling this method will not restore the following properties of the 'AsyncResultsMerger' to
     * their state during the last call to 'nextReady()':
     * - the set of open remote cursors
     * - the list of transaction participants
     *
     * As the 'AsyncResultsMerger' only buffers the single last returned result in 'nextReady()', it
     * is forbidden to call 'undoNextReady()' repeatedly unless another call to 'nextReady()' has
     * been made. If this assumption is violated, this method will tassert.
     *
     * It is forbidden to call this method if the undo is performed for a result that was produced
     * by a remote cursor that has been closed since the last call to 'nextReady()'. If this
     * assumption is violated, this method will tassert.
     *
     * This method can only be called if the undo mode is enabled.
     */
    void undoNextReady();

    /**
     * Returns if this 'AsyncResultsMerger' compares the whole sort key, based on the initial setup
     * parameters.
     */
    bool getCompareWholeSortKey() const;

    /**
     * Starts shutting down this ARM by canceling all pending requests and scheduling killCursors
     * on all of the unexhausted remotes. Returns a 'future' that is signaled when this ARM is safe
     * to destroy.
     *
     * If there are no pending requests, schedules killCursors and signals the future immediately.
     * Otherwise, the last callback that runs after kill() is called signals the event.
     *
     * May be called multiple times (idempotent).
     *
     * Note that 'opCtx' may or may not be the same as the operation context to which this cursor is
     * currently attached. This is so that a killing thread may call this method with its own
     * operation context.
     */
    SharedSemiFuture<void> kill(OperationContext* opCtx);

    /**
     * Final drain of additional-participant metadata after kill() has completed: processes
     * responses buffered by callbacks that finished after kill()'s one-shot drain, which would
     * otherwise never be processed. Like kill()'s own drain, it no-ops unless the caller's opCtx
     * is in the cursor's transaction — the only context that can reach that transaction's router.
     */
    void drainAdditionalTransactionParticipantsAfterKill(OperationContext* opCtx) noexcept;

    /**
     * Returns remote metrics aggregated in this ARM without reseting the local counts.
     */
    const query_stats::DataBearingNodeMetrics& peekMetrics_forTest() const {
        std::lock_guard<std::mutex> lk(_mutex);
        return _metrics;
    }

    /**
     * Returns remotes metrics aggregated in this ARM and resets the local counts so as to avoid
     * double counting.
     */
    query_stats::DataBearingNodeMetrics takeMetrics();

    /**
     * Returns the sort key out of the $sortKey metadata field in 'obj'. The sort key should be
     * formatted as an array with one value per field of the sort pattern:
     *  {..., $sortKey: [<firstSortKeyComponent>, <secondSortKeyComponent>, ...], ...}
     *
     * This function returns the sort key not as an array, but as the equivalent BSONObj:
     *   {"0": <firstSortKeyComponent>, "1": <secondSortKeyComponent>}
     *
     * The return value is allowed to omit the key names, so the caller should not rely on the key
     * names being present. That is, the return value could consist of an object such as
     *   {"": <firstSortKeyComponent>, "": <secondSortKeyComponent>}
     *
     * If 'compareWholeSortKey' is true, then the value inside the $sortKey is directly interpreted
     * as a single-element sort key. For example, given the document
     *   {..., $sortKey: <value>, ...}
     * and 'compareWholeSortKey'=true, this function will return
     *   {"": <value>}
     */
    static BSONObj extractSortKey(const BSONObj& obj, bool compareWholeSortKey);

private:
    /**
     * Constructor is private. All 'AsyncResultsMerger' objects are supposed to be created via the
     * static 'create()' factory function.
     */
    AsyncResultsMerger(OperationContext* opCtx,
                       std::shared_ptr<executor::TaskExecutor> executor,
                       AsyncResultsMergerParams params);

    /**
     * One 'RemoteCursorData' instance is instantiated per remote host. A 'RemoteCursorData'
     * contains the buffer of results that have been retrieved from the host but not yet returned,
     * as well as the cursor id, and any error reported by the remote.
     *
     * ### Per-remote lifecycle
     *
     * Each 'RemoteCursorData' owns a 'RemoteState' variant that models the remote's outstanding
     * asynchronous work:
     *
     *     +------+  getMore sent   +-----------------+
     *     | Idle | --------------> | GetMoreInFlight |
     *     +------+ <-------------- +-----------------+
     *      |    ^  response received
     *      |    |
     *      |    |  timer fired or cancelled  +-----------+
     *      |    +--------------------------- | InBackoff |
     *      +-------------------------------> +-----------+
     *        retryable error response          |       ^
     *                                          +-------+
     *                                    re-armed (stalled retry only)
     *
     * - 'Idle': no getMore is in flight and no backoff timer is pending. A remote whose cursor is
     *   exhausted (cursorId == 0) also sits in 'Idle'.
     * - 'GetMoreInFlight': a getMore is in flight. The state carries the request's callback
     *   handle, which is used to cancel it.
     * - 'InBackoff': the last getMore failed with a retryable error and a backoff timer is
     *   pending. The response handler first returns the remote to 'Idle', then enters 'InBackoff',
     *   hence the 'Idle' -> 'InBackoff' edge. The state carries the timer's callback handle, which
     *   is used to cancel it. While the test-only 'stallArmRetryBackoff' fail point is
     *   enabled the timer re-arms itself rather than firing, hence the 'InBackoff' self-edge.
     *
     * Every transition happens under '_mutex' through one of the named transition functions
     * ('_transitionToGetMoreInFlight()', '_completeGetMore()', '_enterBackoff()',
     * '_rearmBackoff()', '_completeBackoff()'), which tassert their from-state.
     *
     * Two properties are deliberately kept out of the state machine:
     * - Whether the remote cursor is done: 'cursorId == 0' ('exhausted()') is the only authority.
     * - Whether documents are buffered: 'docBuffer' is orthogonal to the state, so a remote can be
     *   'GetMoreInFlight' while a looked-ahead document sits in its buffer (see 'undoNextReady()').
     *
     * Retry: the backoff timer never dispatches the retry itself. When it fires it returns the
     * remote to 'Idle' and signals the current event; the next 'nextEvent()' dispatches the retry
     * through '_scheduleGetMores()' with whatever OperationContext is attached then. The timer
     * always runs on the executor, so detach/reattach never cuts a backoff short, and only a
     * backoff that fully elapses is recorded with the retry strategy.
     *
     *
     * Cancellation: 'RemoteCursorData::cancelAsyncWork()' cancels whatever work the state carries
     * (the getMore's or the backoff timer's callback handle). 'kill()' calls it for every remote
     * and 'closeShardCursors()' for each closed remote. Each cancelled continuation returns its
     * remote to 'Idle'; during a kill, the last one to do so completes the kill.
     *
     * 'kill()' always shuts down the sub-baton, so a getMore continuation still queued on it
     * fails over to the executor and kill completes without the baton being pumped.
     */
    struct RemoteCursorData : public RefCountable {
        /**
         * Type used for the internal ids of RemoteCursorData objects.
         */
        using IdType = long long;

        RemoteCursorData(IdType id,
                         HostAndPort hostAndPort,
                         NamespaceString cursorNss,
                         CursorId establishedCursorId,
                         ShardId shardId,
                         const ShardTag& tag,
                         bool partialResultsReturned,
                         unique_function<Shard::OwnerRetryStrategy()> retryStrategyFactory);

        /**
         * Returns the resolved host and port on which the remote cursor resides.
         */
        const HostAndPort& getTargetHost() const;

        /**
         * Returns whether there is another buffered result available for this remote node.
         */
        bool hasNext() const;

        /**
         * Returns whether the remote has given us all of its results (i.e. whether it has closed
         * its cursor).
         */
        bool exhausted() const;

        /**
         * Cleans up the RemoteCursor internals after receiving more data failed.
         */
        void cleanUpFailedBatch(Status status, bool allowPartialResults);

        /**
         * Cancels this remote's outstanding async work, if any: the in-flight getMore or the
         * pending backoff timer, whichever the remote's state carries, via its callback handle on
         * 'executor'. No-op for an 'Idle' remote. Does not change 'state': the cancelled callback
         * returns the remote to 'Idle' when it runs.
         */
        void cancelAsyncWork(WithLock, executor::TaskExecutor* executor);

        /**
         * Schedules a fire-and-forget killCursors on 'executor' for the remote cursor's own
         * namespace ('cursorNss') iff the remote cursor is still open (non-zero cursor id and not
         * already known dead). Does not wait for the remote cursor to actually be closed. The
         * request is sent with no timeout so it is still dispatched when 'opCtx' has exhausted its
         * maxTimeMS.
         */
        void scheduleKillCursors(WithLock,
                                 executor::TaskExecutor* executor,
                                 OperationContext* opCtx);

        /**
         * Internal id of the RemoteCursorData object. The id is guaranteed to be unique for
         * different 'RemoteCursorData' objects managed by the same 'AsyncResultsMerger', and can be
         * used for comparison purposes. The id is not necessarily unique across different
         * 'AsyncResultsMerger' instances.
         */
        const IdType id;

        // Used when merging tailable awaitData cursors in sorted order. In order to return any
        // result to the client we have to know that no shard will ever return anything that sorts
        // before it. This object represents a promise from the remote that it will never return a
        // result with a sort key lower than this.
        boost::optional<BSONObj> promisedMinSortKey;

        // The cursor id for the remote cursor. If a remote cursor is not yet exhausted, this member
        // will be set to a valid non-zero cursor id. If a remote cursor is now exhausted, this
        // member will be set to zero.
        CursorId cursorId;

        // The namespace this cursor belongs to - note this may be different than the namespace of
        // the operation if there is a view.
        const NamespaceString cursorNss;

        // The exact host in the shard on which the cursor resides. Can be empty if this merger has
        // 'allowPartialResults' set to true and initial cursor establishment failed on this shard.
        const HostAndPort shardHostAndPort;

        // The identity of the shard which the cursor belongs to.
        const ShardId shardId;

        // The shard tag associated with this cursor.
        const ShardTag tag;

        // True if this remote is eligible to provide a high water mark sort key; false otherwise.
        bool eligibleForHighWaterMark = false;

        // This flag is set if the connection to the remote shard was lost or never established in
        // the first place or the connection is interrupted due to MaxTimeMSExpired.
        // Only applicable if the 'allowPartialResults' option is enabled.
        bool partialResultsReturned = false;

        // If set to 'true', the cursor on this shard has been invalidated.
        bool invalidated = false;

        // Set to 'true' once the remote cursor was closed via a call to 'closeShardCursors()'.
        // Cannot flip back from 'true' to 'false'.
        bool closed = false;

        // The buffer of results that have been retrieved but not yet returned to the caller.
        std::deque<BSONObj> docBuffer;

        // The remote's outstanding asynchronous work, if any.
        RemoteState state = Idle{};

        // Returns whether this remote has a getMore in flight or a backoff timer pending.
        bool hasInFlightWork() const {
            return AsyncResultsMerger::isInFlight(state);
        }

        // Set to an error status if there is an error retrieving a response from this remote or if
        // the command result contained an error.
        Status status = Status::OK();

        // Factory to build the retry strategy so a new strategy can be used for each distinct
        // client getMore request.
        unique_function<Shard::OwnerRetryStrategy()> retryStrategyFactory;

        // Holds the retry strategy responsible for retrying failed requests.
        Shard::OwnerRetryStrategy retryStrategy;
    };

    using RemoteCursorPtr = boost::intrusive_ptr<RemoteCursorData>;

    /**
     * The type that is returned by the internal helper functions for 'nextReady()'.
     * In case the undo mode is disabled, only the 'ClusterQueryResult' part will be populated. In
     * case undo mode is enabled, the 'RemoteCursorPtr' part contains the remote from which the
     * result was fetched.
     */
    using NextReadyResult = std::pair<ClusterQueryResult, RemoteCursorPtr>;

    class MergingComparator {
    public:
        MergingComparator(const BSONObj& sort, bool compareWholeSortKey)
            : _sort(sort), _compareWholeSortKey(compareWholeSortKey) {}

        bool operator()(const RemoteCursorPtr& lhs, const RemoteCursorPtr& rhs) const;

    private:
        BSONObj _sort;

        // When '_compareWholeSortKey' is true, $sortKey is a scalar value, rather than an object.
        // We extract the sort key {$sortKey: <value>}. The sort key pattern '_sort' is verified to
        // be {$sortKey: 1}.
        bool _compareWholeSortKey;
    };

    using MinSortKeyRemotePair = std::pair<BSONObj, RemoteCursorPtr>;

    /**
     * Custom comparator type used by 'AsyncResultsMerger::_promisedMinSortKeys'.
     */
    class PromisedMinSortKeyComparator {
    public:
        PromisedMinSortKeyComparator(BSONObj sort) : _sort(std::move(sort)) {}

        // The copy constructor needs to be declared noexcept because 'absl::btree_set' requires the
        // set's comparator type to be nothrow-copy-constructible.
        PromisedMinSortKeyComparator(const PromisedMinSortKeyComparator&) noexcept = default;

        bool operator()(const MinSortKeyRemotePair& lhs, const MinSortKeyRemotePair& rhs) const;

    private:
        BSONObj _sort;
    };

    enum LifecycleState { kAlive, kKillStarted, kKillComplete };

    /**
     * Ensures that the high watermark token in 'proposed' compares equal or higher to the high
     * watermark token in 'proposed', compared to the internal sort key pattern. Tasserts if this
     * assumption is violated.
     */
    void _ensureHighWaterMarkIsMonotonicallyIncreasing(const BSONObj& current,
                                                       const BSONObj& proposed,
                                                       std::string_view context) const;

    /**
     * Parses the find or getMore command response object to a CursorResponse.
     *
     * Returns a non-OK response if the response fails to parse or if there is a cursor id mismatch.
     */
    static StatusWith<CursorResponse> _parseCursorResponse(const BSONObj& responseObj,
                                                           CursorId expectedCursorId);


    /**
     * Calculates the effective value for maxTimeMS to be used for getMore requests to the shards,
     * without clobbering the value set in '_awaitDataTimeout'.
     * The effective value is based on the value of '_awaitDataTimeout' and the number of shards.
     *
     * This method must only be called in tailable, awaitData mode.
     */
    boost::optional<Milliseconds> _calculateEffectiveAwaitDataTimeout(WithLock lk) const;

    /**
     * Helper to create the getMore command asking the remote node for another batch of results.
     */
    BSONObj _makeRequest(WithLock lk,
                         const RemoteCursorData& remote,
                         const ServerGlobalParams::FCVSnapshot& fcvSnapshot) const;

    /**
     * Updates the internal high water mark with the passed value, using the configured next high
     * watermark determining strategy.
     */
    void _updateHighWaterMark(WithLock, const BSONObj& value);

    /**
     * Records the cluster time of a swallowed control event. Called for every document returned by
     * a tailable awaitData cursor, independently of whether its remote is eligible to contribute a
     * high water mark, so that a later shard promise that may refer to the control event is always
     * degraded to a high-water-mark token (see '_getHighWaterMark'). The recorded value is
     * monotonically increasing and intentionally never rolled back: a stale (older) value can only
     * cause an additional, safe degradation of a promise to a high-water-mark token.
     */
    void _recordSwallowedControlEvent(const BSONObj& value);

    /**
     * Checks whether or not the remote cursors are all exhausted.
     */
    bool _remotesExhausted(WithLock) const;

    /**
     * Advances '_highWaterMark' from the minimum promised sort key, if eligible. The caller must
     * already hold '_mutex'. Use this when only the side effect is wanted; use '_getHighWaterMark'
     * when the computed value is also needed.
     */
    void _refreshHighWaterMark(WithLock);

    /**
     * Computes and returns the current high water mark. The caller must already hold '_mutex'.
     * May advance '_highWaterMark' from the minimum promised sort key.
     */
    BSONObj _getHighWaterMark(WithLock);

    /**
     * Advances '_clientHighWaterMark' to '_highWaterMark' if that would move it forward. The client
     * high water mark is monotonic and is never rolled back, so it can safely be exposed to clients
     * as the post-batch resume token even when the internal high water mark moves backward.
     */
    void _advanceClientHighWaterMark(WithLock);

    /**
     * Returns whether the given sort key may advance the client-visible high water mark under the
     * current upper bound. The caller must already hold '_mutex'. 'sortKey' has the sort-key form
     * {"": <resume token>} and must contain a resume token with an extractable cluster time.
     */
    bool _mayAdvanceClientHighWaterMarkFrom(WithLock, const BSONObj& sortKey) const;

    //
    // Helpers for ready().
    //

    bool _ready(WithLock) const;
    bool _readySorted(WithLock) const;
    bool _readySortedTailable(WithLock) const;
    bool _readyUnsorted(WithLock) const;

    //
    // Helpers for nextReady().
    //

    NextReadyResult _nextReadySorted(WithLock lk);
    NextReadyResult _nextReadyUnsorted(WithLock);

    using CbData = executor::TaskExecutor::RemoteCommandCallbackArgs;
    using CbResponse = executor::TaskExecutor::ResponseStatus;

    /**
     * Builds a remote cursor object from the 'RemoteCursor' and 'ShardTag' objects.
     */
    RemoteCursorPtr _buildRemote(WithLock lk, const RemoteCursor& rc, const ShardTag& tag);

    /**
     * When nextEvent() schedules remote work, the callback uses this function to process
     * results.
     */
    void _handleBatchResponse(WithLock lk,
                              CbData const&,
                              StatusWith<CursorResponse>& response,
                              const RemoteCursorPtr& remote);

    /**
     * Cleans up if the remote cursor was killed while waiting for a response.
     * Must only be called if '_lifecycleState' == 'kKillStarted'. Tasserts otherwise.
     */
    void _cleanUpKilledBatch(WithLock);

    /**
     * Cleans up after remote query failure.
     */
    void _cleanUpFailedBatch(WithLock lk, Status status, RemoteCursorData& remote);

    /**
     * Processes results from a remote query.
     */
    void _processBatchResults(WithLock lk,
                              const CursorResponse& cursorResponse,
                              const RemoteCursorPtr& remote);

    /**
     * Arms a backoff timer for 'remote', to fire after 'timerDelay' ('scheduleWorkAt()'). When it
     * fires, '_onArmRetryTimerFired()' runs under '_mutex'. Cancelling the returned handle runs it
     * early with 'CallbackCanceled'. Returns the executor's error if it refuses to schedule the
     * timer, in which case the callback never runs and nothing is armed.
     *
     * 'backoffDelay' is the delay the retry strategy asked for, which is what a fully elapsed
     * backoff records. It differs from 'timerDelay' only when a stalled callback re-arms itself
     * with a short poll interval while standing in for the full backoff.
     */
    StatusWith<executor::TaskExecutor::CallbackHandle> _scheduleBackoffTimer(
        WithLock,
        const RemoteCursorPtr& remote,
        Milliseconds timerDelay,
        Milliseconds backoffDelay);

    /**
     * The body of a backoff timer callback. Normally returns the remote to 'Idle' and signals the
     * current event, so that the next 'nextEvent()' dispatches the retry through
     * '_scheduleGetMores()' with whatever OperationContext is attached then. While the test-only
     * 'stallArmRetryBackoff' fail point is enabled it re-arms the timer instead, which
     * is what holds the remote in 'InBackoff' for the duration of the stall.
     */
    void _onArmRetryTimerFired(WithLock,
                               const RemoteCursorPtr& remote,
                               Milliseconds backoffDelay,
                               const executor::TaskExecutor::CallbackArgs& args);

    /**
     * Adds the batch of results to the RemoteCursorData. Returns false if there was an error
     * parsing the batch.
     */
    bool _addBatchToBuffer(WithLock lk,
                           const RemoteCursorPtr& remote,
                           const CursorResponse& response);

    /**
     * If there is a valid unsignaled event that has been requested via nextEvent() and there
     * are buffered results that are ready to return, signals that event.
     *
     * Invalidates the current event, as we must signal the event exactly once and we only keep
     * a handle to a valid event if it is unsignaled.
     */
    void _signalCurrentEventIfReady(WithLock);

    /**
     * Returns true if this async cursor is waiting to receive another batch from a remote.
     */
    bool _haveOutstandingBatchRequests(WithLock);

    void _assertIsReadyToDispatch(WithLock) const;

    /**
     * Called internally when attempting to get a new event for the caller to wait on. Throws if
     * the shard cursor from which the next result is due has already been invalidated.
     */
    void _assertNotInvalidated(WithLock);

    /**
     * If a promisedMinSortKey has been received from all remotes, returns the lowest such key.
     * Otherwise, returns boost::none.
     */
    boost::optional<MinSortKeyRemotePair> _getMinPromisedSortKey(WithLock) const;

    /**
     * Schedules a getMore on any remote hosts which we need another batch from.
     */
    Status _scheduleGetMores(WithLock);

    /**
     * Schedules a getMore on all remote hosts passed in the 'remotes' vector.
     */
    Status _scheduleGetMoresForRemotes(WithLock lk,
                                       OperationContext* opCtx,
                                       const std::vector<RemoteCursorPtr>& remotes);

    Status _sendRequestWithRetries(WithLock,
                                   const executor::RemoteCommandRequest& request,
                                   const RemoteCursorPtr& remote);

    /**
     * Schedules a killCursors command to be run on all remote hosts that have open cursors.
     */
    void _scheduleKillCursors(WithLock, OperationContext* opCtx);

    /**
     * Updates the given remote's metadata (e.g. the cursor id) based on information in
     * 'response'.
     */
    void _updateRemoteMetadata(WithLock,
                               const RemoteCursorPtr& remote,
                               const CursorResponse& response);

    /**
     * Returns true if the given batch is eligible to provide a high water mark resume token for the
     * stream, false otherwise.
     */
    bool _checkHighWaterMarkEligibility(WithLock,
                                        BSONObj newMinSortKey,
                                        const RemoteCursorData& remote,
                                        const CursorResponse& response) const;

    /**
     * Sets the initial value of the high water mark sort key, if applicable.
     */
    void _determineInitialHighWaterMark();

    /**
     * Processes additional participants received in the responses if necessary. Drains every
     * queued response (enrolling siblings even after one raises) and returns the first failure;
     * never throws. The caller decides whether to re-throw (active path) or latch a deferred
     * abort (cleanup path).
     */
    Status _processAdditionalTransactionParticipants(OperationContext* opCtx, WithLock lk);

    /**
     * The cleanup drain: drains buffered additional-participant metadata for the owning
     * transaction and latches any failure as a deferred abort on the router (raised at the end of
     * the observing command, whose error path runs the implicit abort).
     */
    void _drainAndLatchAdditionalTransactionParticipants(OperationContext* opCtx,
                                                         WithLock lk) noexcept;

    /**
     * Returns true if 'opCtx' belongs to the same transaction as this ARM, so processing its
     * buffered additional-participant metadata is safe and correct.
     */
    bool _shouldProcessAdditionalParticipantsFor(OperationContext* opCtx, WithLock lk) const;

    /**
     * Buffers the parts of a successful getMore response pertaining to additional transaction
     * participants. They cannot be processed in the async callback because the transaction router
     * is not thread-safe; the owner thread drains '_remoteResponses' later.
     */
    void _keepRecordOfAdditionalTxnParticipants(WithLock,
                                                const CbData& cbData,
                                                const StatusWith<CursorResponse>& parsedResponse,
                                                const RemoteCursorPtr& remote);

    /**
     * Shared epilogue for an async-work continuation (getMore response or backoff timer) that has
     * decided not to process its result: wakes any 'nextEvent()' waiter and, if a kill is in
     * progress, completes it once this was the last outstanding work.
     */
    void _onAsyncWorkDropped(WithLock);

    /**
     * Removes a remote from the _promisedMinSortKeys set, if already present in there.
     */
    void _removeRemoteFromPromisedMinSortKeys(WithLock lk, const RemoteCursorPtr& remote);

    /**
     * Rebuilds the merge queue for the remaining remotes. This is supposed to be called internally
     * after closing cursors.
     */
    void _rebuildMergeQueueFromRemainingRemotes(WithLock lk);

    /**
     * The named transitions of the per-remote 'RemoteState' state machine. Each tasserts its
     * expected from-state, so a stale continuation cannot silently clobber newer work:
     *
     * - '_transitionToGetMoreInFlight()': 'Idle' -> 'GetMoreInFlight', when a getMore is sent.
     * - '_completeGetMore()': 'GetMoreInFlight' -> 'Idle', when its response is received.
     * - '_enterBackoff()': 'Idle' -> 'InBackoff', after a retryable getMore error.
     * - '_rearmBackoff()': 'InBackoff' -> 'InBackoff', when the backoff timer's callback re-arms
     *   itself instead of completing the backoff (stall fail point only).
     * - '_completeBackoff()': 'InBackoff' -> 'Idle', in the backoff timer's callback.
     */
    void _transitionToGetMoreInFlight(WithLock,
                                      RemoteCursorData& remote,
                                      executor::TaskExecutor::CallbackHandle cbHandle);
    void _completeGetMore(WithLock, RemoteCursorData& remote);
    void _enterBackoff(WithLock,
                       RemoteCursorData& remote,
                       executor::TaskExecutor::CallbackHandle timerCallbackHandle);
    void _rearmBackoff(WithLock,
                       RemoteCursorData& remote,
                       executor::TaskExecutor::CallbackHandle timerCallbackHandle);
    void _completeBackoff(WithLock, RemoteCursorData& remote);

    /**
     * The single assignment point for a remote's 'state'. Tasserts that in-flight work is never
     * overwritten by other in-flight work and logs the transition at log level 4.
     */
    void _setRemoteState(WithLock, RemoteCursorData& remote, RemoteState newState);

    /**
     * Clear internal document buffers in order to release memory as early as possible.
     */
    void _clearBuffers(WithLock);

    OperationContext* _opCtx;
    std::shared_ptr<executor::TaskExecutor> _executor;

    const AsyncResultsMergerParams _params;
    const TailableModeEnum _tailableMode;

    // Must be acquired before accessing any non-const data members.
    mutable std::mutex _mutex;

    // Metrics aggregated from remote cursors.
    query_stats::DataBearingNodeMetrics _metrics;

    /**
     * Id for the next created 'RemoteCursorData' object to be managed by this 'AsyncResultsMerger'
     * instance. Id values are guaranteed to be unique for all 'RemoteCursorData' instances managed
     * by the same 'AsyncResultsMerger'.
     *
     * Currently the generated ids are only used when there are multiple remote cursors which have a
     * next buffered document that compares equal. In this case we need another attribute to break
     * ties for a deterministic sort order, and we use the internal id for this. This is better
     * than comparing the pointers of the objects, as the pointer values are less predictable
     * for example in unit tests.
     */
    RemoteCursorData::IdType _nextId = 0;

    /**
     * Default inline allocation size for the '_remotes' vector. Should be enough for small-size
     * deployments to never allocate memory on the heap for storing the pointers of remotes.
     */
    static constexpr auto kDefaultRemotesContainerSize = 8;

    /**
     * The container tracking all currently active remotes. Additional remotes can be added to the
     * container via 'addNewShardCursors()', and remotes can be removed via 'closeShardCursors()'.
     */
    absl::InlinedVector<RemoteCursorPtr, kDefaultRemotesContainerSize> _remotes;

    /**
     * List of pending responses to be processed for additional participants. Remote responses are
     * buffered here until they are processed in 'nextReady()' or 'detachFromOperationContext()'.
     * Only the parsed parts of the response pertaining to additional transaction participants are
     * included here and not the full remote responses.
     */
    std::queue<RemoteResponse> _remoteResponses;

    /**
     * The top of this priority queue is the remote host that has the next document to return,
     * according to the sort order. Used only if there is a sort.
     *
     * Note that the priority queue can contain remotes which have already been removed via a call
     * to 'closeShardCursors()', if there are still buffered and unprocessed responses for that
     * remote.
     */
    std::priority_queue<RemoteCursorPtr,
                        absl::InlinedVector<RemoteCursorPtr, kDefaultRemotesContainerSize>,
                        MergingComparator>
        _mergeQueue;

    /**
     * The index into the '_remotes' vector for the remote from which we are currently retrieving
     * results. Used only if there is *not* a sort. This is used to implement a sort of round-robin
     * pulling from multiple remotes. The algorithm does not guarantee any strict order, and when
     * removing a remote, it may start from node 0 again. This is fine however if no particular sort
     * order was requested.
     */
    size_t _gettingFromRemote = 0;

    /**
     * Overall status of this 'AsyncResultsMerger'. Will be updated to a non-OK status if any of the
     * remotes returns a non-OK status, and will never transition back from non-OK to OK.
     */
    Status _status = Status::OK();

    executor::TaskExecutor::EventHandle _currentEvent;

    boost::optional<Milliseconds> _awaitDataTimeout;

    /**
     * An ordered set of (promisedMinSortKey, remote) pairs received from the shards. The first
     * element in the set will be the lowest sort key across all shards.
     * We use the lowest of these keys as a high watermark.
     */
    absl::btree_set<MinSortKeyRemotePair, PromisedMinSortKeyComparator> _promisedMinSortKeys;

    // For sorted tailable cursors, records the current high-water-mark sort key. Empty
    // otherwise. This value may be advanced from the minimum promised sort key and may be rolled
    // back by 'setHighWaterMark()' when degraded-mode overfetch is undone.
    BSONObj _highWaterMark;

    // The cluster time of the most recent control event returned by any shard. Control events are
    // swallowed internally by the change stream and are never returned to the client, so their
    // event resume tokens are not resumable. A shard promise (promised min sort key) at or before
    // this cluster time may be such a control event's resume token; it is degraded to a
    // high-water-mark token before being adopted into '_highWaterMark' so that it can never be
    // exposed to clients as a resume point.
    //
    // This value is monotonically increasing and is intentionally not rolled back (e.g. by
    // 'undoNextReady()'): an over-conservative value only degrades additional promises to
    // high-water-mark tokens, which is always safe, whereas a value that was too low would allow a
    // non-resumable control-event token to leak.
    boost::optional<Timestamp> _lastSwallowedControlEventClusterTime;

    // For sorted tailable cursors, records the high-water-mark sort key that has been exposed to
    // clients via 'getHighWaterMarkForClient()'. Unlike '_highWaterMark', this value is never
    // rolled back, ensuring that the client-visible post-batch resume token never regresses.
    BSONObj _clientHighWaterMark;

    // For sorted tailable cursors, an exclusive upper bound on the cluster time of promised sort
    // keys that may advance the client-visible high water mark. 'boost::none' (the default) means
    // unbounded. The null Timestamp blocks all adoption, and is used before the first bounded
    // segment end is known. The internal high water mark is not subject to this bound.
    boost::optional<Timestamp> _promisedSortKeyHighWaterMarkUpperBound;

    // Strategy for determining the next high watermark in tailable, awaitData mode. Not used in
    // other modes.
    NextHighWaterMarkDeterminingStrategyPtr _nextHighWaterMarkDeterminingStrategy;

    // For tailable cursors, set to true if the next result returned from nextReady() should be
    // boost::none. Can only ever be true for 'TailableModeEnum::kTailable' cursors, but not for
    // other cursor types.
    bool _eofNext = false;

    /**
     * The number of users which have enabled the undo mode and not yet disabled it. While it is
     * above zero, the results merger stores the last returned result of 'nextReady()' so it can be
     * undone later.
     */
    int _undoModeUsers = 0;

    // High-water-mark values saved before the most recent '_updateHighWaterMark()' when undo
    // mode is enabled. 'undoNextReady()' restores these values so that an undone event does not
    // leave the high water marks advanced beyond the last actually-returned event.
    BSONObj _highWaterMarkBeforeUndo;
    BSONObj _clientHighWaterMarkBeforeUndo;

    /**
     * State required to undo a previous invocation of the function 'nextReady()'. Will only be
     * populated if '_undoModeUsers' is above zero and a call to 'nextReady()' has been performed.
     */
    boost::optional<NextReadyResult> _stateForNextReadyCallUndo;

    //
    // Killing
    //

    LifecycleState _lifecycleState = kAlive;

    // Handles the promise/future mechanism used to cleanly shut down the ARM. This avoids race
    // conditions in cases where the underlying TaskExecutor is simultaneously being torn down.
    struct CompletePromiseFuture {
        // Multiple calls to the method that creates the promise (i.e., kill()) can be made and each
        // must return a future that will be notified when the ARM has been cleaned up.
        SharedSemiFuture<void> getFuture() {
            return _promise.getFuture();
        }

        // Called by the ARM when all outstanding requests have run. Notifies all threads
        // waiting on shared futures that the ARM has been cleaned up.
        void signalFutures() {
            _promise.emplaceValue();
        }

    private:
        SharedPromise<void> _promise;
    };

    boost::optional<CompletePromiseFuture> _killCompleteInfo;

    Baton::SubBatonHolder _subBaton;
};

}  // namespace mongo
