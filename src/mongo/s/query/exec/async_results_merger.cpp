// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/s/query/exec/async_results_merger.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/bson/simple_bsonobj_comparator.h"
#include "mongo/db/exec/document_value/document.h"
#include "mongo/db/pipeline/change_stream_constants.h"
#include "mongo/db/pipeline/change_stream_invalidation_info.h"
#include "mongo/db/pipeline/resume_token.h"
#include "mongo/db/query/client_cursor/cursor_response.h"
#include "mongo/db/query/client_cursor/kill_cursors_gen.h"
#include "mongo/db/query/client_cursor/release_memory_gen.h"
#include "mongo/db/query/getmore_command_gen.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/db/service_context.h"
#include "mongo/db/session/logical_session_id_gen.h"
#include "mongo/db/topology/sharding_state.h"
#include "mongo/executor/remote_command_request.h"
#include "mongo/logv2/log.h"
#include "mongo/logv2/redaction.h"
#include "mongo/rpc/metadata.h"
#include "mongo/s/multi_statement_transaction_requests_sender.h"
#include "mongo/s/query/exec/next_high_watermark_determining_strategy.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/clock_source.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/overloaded_visitor.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/str.h"
#include "mongo/util/time_support.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <string_view>
#include <utility>

#include <boost/iterator/filter_iterator.hpp>
#include <boost/optional/optional.hpp>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo {

// Test-only. When enabled, holds a remote in 'InBackoff': each time its backoff timer fires, the
// callback re-arms the timer instead of completing the backoff, so the remote never returns to
// 'Idle' and the deferred retry is never dispatched. This lets a test keep a backoff pending while
// it drives 'kill()'/'closeShardCursors()'/detach against it, or line up a *later* getMore's
// OperationContext before the retry is finally dispatched. Note that the backoff timer never
// dispatches the retry itself (see '_onArmRetryTimerFired()'); holding the backoff is what
// holds the retry.
//
// Re-arming goes through '_scheduleBackoffTimer()' under '_mutex', exactly like the initial arming,
// so 'InBackoff' always carries the handle of the live timer and 'cancelAsyncWork()' stays the only
// way a backoff is cancelled.
//
// This deliberately does *not* use 'FailPoint::pauseWhileSet()'. Sharding task executors are backed
// by a 'NetworkInterfaceThreadPool', which runs scheduled work inline on the network interface's
// (single) reactor thread. Blocking there would stall every egress operation on the process, so
// instead of holding the thread we re-arm the timer and return. Note that this means 'timesEntered'
// grows once per poll rather than once per stalled backoff; tests should only rely on it becoming
// non-zero.
MONGO_FAIL_POINT_DEFINE(stallArmRetryBackoff);

// Test-only and observation-only. Entered at the end of '_scheduleBackoffTimer', after the backoff
// timer ('scheduleWorkAt') has been armed with a fixed deadline. Tests enable this fail point and
// call 'waitForTimesEntered()' to deterministically learn that the backoff timer has been
// registered, so they can advance the mock clock *after* the deadline is fixed. This replaces fixed
// 'sleepmillis' waits that could not prove the alarm was armed and were vulnerable to a
// deadline-shift race.
MONGO_FAIL_POINT_DEFINE(armRetryBackoffScheduledForTesting);

// Test-only. Overrides the batchSize field used for getMore requests that the AsyncResultsMerger
// sends to shards. The batch size normally comes from the originating command's parameters, which
// are not populated for change stream merge pipelines. This failpoint lets tests force a bounded
// batch size (e.g. 1) on the to-shard requests. It is a no-op unless explicitly enabled and its
// data contains a 'batchSize' field.
MONGO_FAIL_POINT_DEFINE(overrideBatchSizeForShardGetMore);

namespace {

// How often a remote held in backoff re-arms its timer while 'stallArmRetryBackoff' is enabled.
constexpr auto kArmRetryBackoffStallPollInterval = Milliseconds(10);

}  // namespace

std::string_view AsyncResultsMerger::stateName(const RemoteState& state) {
    return std::visit(OverloadedVisitor{[](const Idle&) -> std::string_view { return "Idle"; },
                                        [](const GetMoreInFlight&) -> std::string_view {
                                            return "GetMoreInFlight";
                                        },
                                        [](const InBackoff&) -> std::string_view {
                                            return "InBackoff";
                                        }},
                      state);
}

const BSONObj AsyncResultsMerger::kWholeSortKeySortPattern =
    BSON(AsyncResultsMerger::kSortKeyField << 1);

namespace {

/**
 * Error codes that are safe for retrying in 'releaseMemory()'.
 */
static constexpr std::array<ErrorCodes::Error, 3> kSafeErrorCodesForRetrying{
    ErrorCodes::QueryExceededMemoryLimitNoDiskUseAllowed,
    ErrorCodes::CursorInUse,
    ErrorCodes::CursorNotFound};

/**
 * Error codes for which no kill command needs to be sent to the remote.
 */
static constexpr std::array<ErrorCodes::Error, 3> kCursorAlreadyDeadCodes = {
    ErrorCodes::QueryPlanKilled, ErrorCodes::CursorKilled, ErrorCodes::CursorNotFound};

bool isAlreadyDead(ErrorCodes::Error code) {
    return std::find(kCursorAlreadyDeadCodes.begin(), kCursorAlreadyDeadCodes.end(), code) !=
        kCursorAlreadyDeadCodes.end();
}

/**
 * Returns an int less than 0 if 'leftSortKey' < 'rightSortKey', 0 if the two are equal, and an int
 * > 0 if 'leftSortKey' > 'rightSortKey' according to the pattern 'sortKeyPattern'.
 */
int compareSortKeys(const BSONObj& leftSortKey,
                    const BSONObj& rightSortKey,
                    const BSONObj& sortKeyPattern) {
    // This does not need to sort with a collator, since mongod has already mapped strings to their
    // ICU comparison keys as part of the $sortKey meta projection.
    constexpr BSONObj::ComparisonRulesSet rules = 0;  // 'considerFieldNames' flag is not set.
    return leftSortKey.woCompare(rightSortKey, sortKeyPattern, rules);
}

void processAdditionalTransactionParticipantFromResponse(
    OperationContext* opCtx,
    const AsyncResultsMerger::RemoteResponse& response,
    const ServerGlobalParams::FCVSnapshot& fcvSnapshot) {
    if (gFeatureFlagAllowAdditionalParticipants.isEnabled(fcvSnapshot)) {
        transaction_request_sender_details::processReplyMetadataForAsyncGetMore(
            opCtx, response.shardId, response.parsedMetadata);
    }
}

/**
 * Parses the transaction metadata out of a getMore reply, returning a failure status instead of
 * throwing. A shard is not expected to return malformed metadata, but the parse must not throw out
 * of the network callback: doing so would skip the wake-up/cleanup paths and stall the cursor. The
 * caller turns a failure into the merger's status so the query fails instead.
 */
StatusWith<TransactionRouter::ParsedParticipantResponseMetadata>
parseParticipantResponseMetadataOrFailure(const ShardId& shardId, const BSONObj& responseObj) {
    const auto failure = [&](Status status) {
        LOGV2_DEBUG(13412905,
                    2,
                    "Failed to parse transaction participant response metadata",
                    "shardId"_attr = shardId,
                    "error"_attr = redact(status));
        return status;
    };
    try {
        return TransactionRouter::Router::parseParticipantResponseMetadata(responseObj);
    } catch (const DBException& e) {
        return failure(e.toStatus());
    } catch (const std::exception& e) {
        return failure(Status(ErrorCodes::InternalError, e.what()));
    }
}

Status getStatusFromReleaseMemoryCommandResponse(const AsyncRequestsSender::Response& response) {
    auto status = AsyncRequestsSender::Response::getEffectiveStatus(response);
    if (!status.isOK()) {
        return status;
    }

    auto generateReason = [&](CursorId cursorId) -> std::string {
        return str::stream() << "Failed to release memory from cursor " << cursorId << " on "
                             << response.shardId;
    };

    auto reply = ReleaseMemoryCommandReply::parse(response.swResponse.getValue().data,
                                                  IDLParserContext("ReleaseMemoryCommandReply"));

    tassert(10247600,
            str::stream() << "Release memory command reply from shard contains more than 1 cursor: "
                          << reply.toBSON(),
            (reply.getCursorsReleased().size() + reply.getCursorsCurrentlyPinned().size() +
             reply.getCursorsNotFound().size() + reply.getCursorsWithErrors().size()) == 1);
    if (!reply.getCursorsCurrentlyPinned().empty()) {
        return Status{ErrorCodes::CursorInUse,
                      generateReason(reply.getCursorsCurrentlyPinned().front())};
    }
    if (!reply.getCursorsNotFound().empty()) {
        return Status{ErrorCodes::CursorNotFound,
                      generateReason(reply.getCursorsNotFound().front())};
    }
    if (!reply.getCursorsWithErrors().empty()) {
        const auto& error = reply.getCursorsWithErrors().front();
        return error.getStatus()->withContext(generateReason(error.getCursorId()));
    }
    return Status::OK();
}

unique_function<Shard::OwnerRetryStrategy()> buildRetryStrategyFactory(OperationContext* opCtx,
                                                                       const ShardId& shardId) {
    auto connType = std::invoke([&]() -> ConnectionString::ConnectionType {
        auto shState = ShardingState::get(opCtx);
        if (shState->enabled() && shState->shardId() == shardId) {
            return ConnectionString::ConnectionType::kLocal;
        }
        return ConnectionString::ConnectionType::kReplicaSet;
    });

    BSONObj cmdObj = CurOp::get(opCtx)->originatingCommand();
    Shard::RetryStrategy::RequestStartTransactionState isStartTransaction =
        cmdObj.getField("startTransaction").booleanSafe()
        ? Shard::RetryStrategy::RequestStartTransactionState::kStartingTransaction
        : Shard::RetryStrategy::RequestStartTransactionState::kNotStartingTransaction;

    auto shardState = ShardSharedStateCache::get(opCtx).getShardState(shardId);

    return [connType, shardState = std::move(shardState), isStartTransaction]() {
        return Shard::OwnerRetryStrategy(
            connType, shardState, Shard::RetryPolicy::kStrictlyNotIdempotent, isStartTransaction);
    };
}

}  // namespace

AsyncResultsMerger::AsyncResultsMerger(OperationContext* opCtx,
                                       std::shared_ptr<executor::TaskExecutor> executor,
                                       AsyncResultsMergerParams params)
    : _opCtx(opCtx),
      _executor(std::move(executor)),
      _params(std::move(params)),
      // This strange initialization is to work around the fact that the IDL does not currently
      // support a default value for an enum. The default tailable mode should be 'kNormal', but
      // since that is not supported we treat boost::none (unspecified) to mean 'kNormal'.
      _tailableMode(_params.getTailableMode().value_or(TailableModeEnum::kNormal)),
      _mergeQueue(MergingComparator(_params.getSort().value_or(BSONObj()),
                                    _params.getCompareWholeSortKey())),
      _promisedMinSortKeys(PromisedMinSortKeyComparator(_params.getSort().value_or(BSONObj()))),
      _subBaton(opCtx->getBaton()->makeSubBaton()) {

    if (_tailableMode == TailableModeEnum::kTailableAndAwaitData) {
        // Build a default handler for determining the next high water mark. This can be replaced
        // later via a call to `setNextHighWaterMarkDeterminingStrategy()'.
        _nextHighWaterMarkDeterminingStrategy =
            NextHighWaterMarkDeterminingStrategyFactory::createForChangeStream(
                _params.getCompareWholeSortKey(), /*recognizeControlEvents=*/false);
    } else {
        // In all other modes than tailable, awaitData, we should never call the function to
        // determine the next high water mark. The following strategy object will ensure that.
        _nextHighWaterMarkDeterminingStrategy = NextHighWaterMarkDeterminingStrategyFactory::
            createInvalidHighWaterMarkDeterminingStrategy();
    }

    tassert(10359105,
            "Expecting _nextHighWaterMarkDeterminingStrategy object to be set",
            _nextHighWaterMarkDeterminingStrategy);

    if (_params.getTxnNumber()) {
        tassert(11052300, "Expected session id", _params.getSessionId());
    }

    // Build a list of remote cursors from the parameters we got, and store them in '_remotes'.
    for (const auto& remoteCursor : _params.getRemotes()) {
        // We assume the default 'ShardTag' here, because in non-change stream queries there is no
        // need to distinguish between the different roles of shards. The same is true for cursors
        // used by V1 change stream readers. And V2 change stream readers will not open any cursors
        // in the constructor of the 'AsyncResultsMerger'.
        auto remote = _buildRemote(WithLock::withoutLock(), remoteCursor, ShardTag::kDefault);

        // A remote cannot be flagged as 'partialResultsReturned' if 'allowPartialResults' is false.
        tassert(
            11052301,
            fmt::format(
                "A remote cannot be flagged as 'partialResultsReturned' if 'allowPartialResults' "
                "is false (partialResultsReturned: {}, allowPartialResults: {})",
                remote->partialResultsReturned,
                _params.getAllowPartialResults()),
            !(remote->partialResultsReturned && !_params.getAllowPartialResults()));

        // For the first batch, cursor should never be invalidated.
        tassert(5493704, "Found invalidated cursor on the first batch", !remote->invalidated);

        _remotes.push_back(std::move(remote));
    }

    // If this is a change stream, then we expect to have already received PBRTs from every shard.
    tassert(
        11052302,
        fmt::format(
            "Expected _promisedMinSortKeys to be either empty or have the same size as the number "
            "of remote shards (_promisedMinSortKeys size {}, remotes size {})",
            _promisedMinSortKeys.size(),
            _remotes.size()),
        _promisedMinSortKeys.empty() || _promisedMinSortKeys.size() == _remotes.size());
    _determineInitialHighWaterMark();
}

AsyncResultsMerger::~AsyncResultsMerger() = default;

std::shared_ptr<AsyncResultsMerger> AsyncResultsMerger::create(
    OperationContext* opCtx,
    std::shared_ptr<executor::TaskExecutor> executor,
    AsyncResultsMergerParams params) {
    tassert(10373300, "Attempted to create an AsyncResultsMerger without an opCtx", opCtx);

    // We cannot use 'std::make_shared<T>' if T's constructor is private. This is a workaround so
    // that we can still call 'make_shared()' on an object that is derived from the
    // 'AsyncResultsMerger'.
    struct SharedFromThisEnabler final : public AsyncResultsMerger {
        SharedFromThisEnabler(OperationContext* opCtx,
                              std::shared_ptr<executor::TaskExecutor> executor,
                              AsyncResultsMergerParams params)
            : AsyncResultsMerger(opCtx, std::move(executor), std::move(params)) {}
    };

    return std::make_shared<SharedFromThisEnabler>(opCtx, std::move(executor), std::move(params));
}

const AsyncResultsMergerParams& AsyncResultsMerger::params() const {
    return _params;
}

bool AsyncResultsMerger::remotesExhausted() const {
    std::lock_guard<std::mutex> lk(_mutex);
    return _remotesExhausted(lk);
}

bool AsyncResultsMerger::_remotesExhausted(WithLock) const {
    return std::all_of(_remotes.begin(), _remotes.end(), [](const auto& remote) {
        // If any remote has been invalidated, we must force the batch-building code to make another
        // attempt to retrieve more results. This will (correctly) throw via _assertNotInvalidated.
        return remote->exhausted() && !remote->invalidated;
    });
}

bool AsyncResultsMerger::isEOF() const {
    std::lock_guard<std::mutex> lk(_mutex);
    return std::all_of(_remotes.begin(), _remotes.end(), [](const auto& remote) {
        return remote->exhausted() && !remote->hasNext() && !remote->invalidated;
    });
}

Status AsyncResultsMerger::setAwaitDataTimeout(Milliseconds awaitDataTimeout) {
    if (_tailableMode != TailableModeEnum::kTailableAndAwaitData) {
        return Status(ErrorCodes::BadValue,
                      "maxTimeMS can only be used with getMore for tailable, awaitData cursors");
    }

    std::lock_guard<std::mutex> lk(_mutex);
    _awaitDataTimeout = awaitDataTimeout;

    return Status::OK();
}

boost::optional<Milliseconds> AsyncResultsMerger::getAwaitDataTimeout_forTest() const {
    std::lock_guard<std::mutex> lk(_mutex);
    return _awaitDataTimeout;
}

boost::optional<Milliseconds> AsyncResultsMerger::getEffectiveAwaitDataTimeout_forTest() const {
    std::lock_guard<std::mutex> lk(_mutex);
    return _calculateEffectiveAwaitDataTimeout(lk);
}

bool AsyncResultsMerger::ready() {
    std::lock_guard<std::mutex> lk(_mutex);
    return _ready(lk);
}

void AsyncResultsMerger::detachFromOperationContext() {
    std::lock_guard<std::mutex> lk(_mutex);

    if (_opCtx == nullptr) {
        // This early exit allows 'AsyncResultMerger' to be 'detached' twice without consequences
        // during SPM-4106.
        return;
    }

    // Before we're done detaching we do a last attempt to process any additional responses
    // received. This ensures that the only possible state for ARM to have unprocessed responses is
    // when it's been stashed between cursor checkouts or after it's been marked as killed.
    _drainAndLatchAdditionalTransactionParticipants(_opCtx, lk);

    _subBaton.shutdown();

    _opCtx = nullptr;

    // If we were about ready to return a boost::none because a tailable cursor reached the end of
    // the batch, that should no longer apply to the next use - when we are reattached to a
    // different OperationContext, it signals that the caller is ready for a new batch, and wants us
    // to request a new batch from the tailable cursor.
    _eofNext = false;
}

void AsyncResultsMerger::reattachToOperationContext(OperationContext* opCtx) {
    std::lock_guard<std::mutex> lk(_mutex);

    if (_opCtx == opCtx) {
        // This early exit allows 'AsyncResultMerger' to be 're-attached' to the same 'opCtx' twice
        // without consequences.
        // TODO SERVER-107976: Try to remove this early exit once all 'ExpressionContext' class is
        // split into QO and QE components.
        return;
    }
    invariant(!_opCtx);
    _opCtx = opCtx;
    _subBaton = _opCtx->getBaton()->makeSubBaton();
}

bool AsyncResultsMerger::checkHighWaterMarkIsMonotonicallyIncreasing(
    const BSONObj& current, const BSONObj& proposed, const BSONObj& sortKeyPattern) {
    return compareSortKeys(current, proposed, sortKeyPattern) <= 0;
}

void AsyncResultsMerger::addNewShardCursors(std::vector<RemoteCursor>&& newCursors,
                                            const ShardTag& tag) {
    std::lock_guard<std::mutex> lk(_mutex);

    // Create a new remote cursor entry in the '_remotes' list for each new shard, and add the first
    // cursor batch to its buffer. This ensures the shard's initial high water mark is respected, if
    // it exists. Every created remote cursor entry is associated with the specified shard tag.
    for (auto&& remoteCursor : newCursors) {
        auto remote = _buildRemote(lk, remoteCursor, tag);

        LOGV2_DEBUG(11003801,
                    2,
                    "Adding cursor for shard",
                    "remoteHost"_attr = remote->getTargetHost(),
                    "shardId"_attr = remote->shardId.toString(),
                    "tag"_attr = remote->tag);
        _remotes.push_back(std::move(remote));
    }
}

void AsyncResultsMerger::closeShardCursors(const stdx::unordered_set<ShardId>& shardIds,
                                           const ShardTag& tag) {
    // Closing remote cursors is not supported in tailable mode.
    tassert(8456101,
            "closeShardCursors() cannot be used for tailable cursors.",
            _tailableMode != TailableModeEnum::kTailable);

    std::lock_guard<std::mutex> lk(_mutex);

    ON_BLOCK_EXIT([this]() {
        // '_gettingRemote' contains an index into the '_remotes' vector. If the '_remotes' vector
        // gets resized because we remove remotes, then '_gettingFromRemote' may contain an index
        // outside the vector. In this case we can simply reset it to 0. This does not really
        // matter here as we can return results in any order.
        if (_gettingFromRemote >= _remotes.size()) {
            _gettingFromRemote = 0;
        }
    });

    // Erase-remove all remotes from the '_remotes' vector for any of the passed shardIds if the
    // shard tags also match. We cannot use 'std::erase_if(container, predicate)' here because it is
    // not defined for the 'absl::InlinedVector' type.
    _remotes.erase(std::remove_if(_remotes.begin(),
                                  _remotes.end(),
                                  [&](const RemoteCursorPtr& remote) {
                                      if (!shardIds.contains(remote->shardId) ||
                                          remote->tag != tag) {
                                          // This is a remote for a different shardId or different
                                          // 'ShardTag' than what we are looking for.
                                          return false;
                                      }

                                      LOGV2_DEBUG(8456103,
                                                  2,
                                                  "closing cursor for shard",
                                                  "remoteHost"_attr = remote->getTargetHost(),
                                                  "shardId"_attr = remote->shardId.toString(),
                                                  "tag"_attr = remote->tag);

                                      // Found a remote with one of the shardIds and the specified
                                      // shard tag that we are looking for. Now perform the
                                      // following cleanup steps:
                                      // - Cancel any potential in-flight callbacks for the remote.
                                      // - Close the remote cursor if available.
                                      // - Remove the remote from the vector of promised minimum
                                      // sort keys.
                                      // - Set the remote's 'closed' flag to true. This prevents any
                                      // potential in-flight responses to be added to the merge
                                      // queue when they arrive later.
                                      // - Remove the remote from the '_remotes' vector.
                                      // - Reposition our loop iterator.
                                      remote->cancelAsyncWork(lk, _executor.get());
                                      remote->scheduleKillCursors(lk, _executor.get(), _opCtx);
                                      _removeRemoteFromPromisedMinSortKeys(lk, remote);
                                      remote->closed = true;

                                      return true;
                                  }),
                   _remotes.end());

    if (_params.getSort()) {
        _rebuildMergeQueueFromRemainingRemotes(lk);
    }
}

void AsyncResultsMerger::setNextHighWaterMarkDeterminingStrategy(
    NextHighWaterMarkDeterminingStrategyPtr nextHighWaterMarkDeterminingStrategy) {
    tassert(10359108,
            "expecting AsyncResultsMerger to be in tailable, awaitData mode",
            _tailableMode == TailableModeEnum::kTailableAndAwaitData);

    std::lock_guard<std::mutex> lk(_mutex);
    _nextHighWaterMarkDeterminingStrategy = std::move(nextHighWaterMarkDeterminingStrategy);
}

void AsyncResultsMerger::enableUndoNextReadyMode() {
    std::lock_guard<std::mutex> lk(_mutex);
    ++_undoModeUsers;
}

void AsyncResultsMerger::disableUndoNextReadyMode() {
    std::lock_guard<std::mutex> lk(_mutex);
    if (_undoModeUsers > 0) {
        --_undoModeUsers;
    }
    if (_undoModeUsers > 0) {
        return;
    }
    _stateForNextReadyCallUndo.reset();
    _highWaterMarkBeforeUndo = BSONObj();
    _clientHighWaterMarkBeforeUndo = BSONObj();
}

void AsyncResultsMerger::undoNextReady() {
    std::lock_guard<std::mutex> lk(_mutex);
    tassert(11057500,
            "expecting undo mode to be enabled when calling 'undoNextReady()'",
            _undoModeUsers > 0);

    tassert(11937600,
            "nextReady() was not invoked or returned EOF",
            _stateForNextReadyCallUndo.has_value());

    ClusterQueryResult& result = std::get<ClusterQueryResult>(*_stateForNextReadyCallUndo);
    RemoteCursorPtr& remote = std::get<RemoteCursorPtr>(*_stateForNextReadyCallUndo);

    tassert(11057502,
            "expecting remote cursor for undone result to be still open",
            std::find(_remotes.begin(), _remotes.end(), remote) != _remotes.end());

    // Push document back to the beginning of the remote's document queue, so it will be popped
    // off next.
    remote->docBuffer.push_front(*result.getResult());

    if (_params.getSort()) {
        // Rebuild merge queue from the remaining remotes. A full rebuild is necessary here
        // because the remote may have a different document in the merge queue already.
        _rebuildMergeQueueFromRemainingRemotes(lk);
    }

    // Restore the high water marks to their state before the undone 'nextReady()' call.
    _highWaterMark = std::move(_highWaterMarkBeforeUndo);
    _clientHighWaterMark = std::move(_clientHighWaterMarkBeforeUndo);
    _highWaterMarkBeforeUndo = BSONObj();
    _clientHighWaterMarkBeforeUndo = BSONObj();

    _stateForNextReadyCallUndo.reset();
    _eofNext = false;
}

bool AsyncResultsMerger::getCompareWholeSortKey() const {
    return _params.getCompareWholeSortKey();
}

bool AsyncResultsMerger::partialResultsReturned() const {
    std::lock_guard<std::mutex> lk(_mutex);
    return std::any_of(_remotes.begin(), _remotes.end(), [](const auto& remote) {
        return remote->partialResultsReturned;
    });
}

std::size_t AsyncResultsMerger::getNumRemotes() const {
    // Take the lock to guard against shard additions or disconnections.
    std::lock_guard<std::mutex> lk(_mutex);

    // If 'allowPartialResults' is false, the number of participating remotes is constant.
    if (!_params.getAllowPartialResults()) {
        return _remotes.size();
    }

    // Otherwise, discount remotes which failed to connect or disconnected prematurely.
    return std::count_if(_remotes.begin(), _remotes.end(), [](const auto& remote) {
        return !remote->partialResultsReturned;
    });
}

std::size_t AsyncResultsMerger::getNumBufferedResponses_forTest() const {
    std::lock_guard<std::mutex> lk(_mutex);
    return std::accumulate(
        _remotes.begin(), _remotes.end(), 0, [](std::size_t current, const auto& remote) {
            return current + remote->docBuffer.size();
        });
}

bool AsyncResultsMerger::hasCursorForShard_forTest(const ShardId& shardId,
                                                   const ShardTag& tag) const {
    // Take the lock to guard against shard additions or disconnections.
    std::lock_guard<std::mutex> lk(_mutex);
    return std::any_of(_remotes.begin(), _remotes.end(), [&](const auto& remote) {
        return shardId == remote->shardId && tag == remote->tag;
    });
}

std::size_t AsyncResultsMerger::numberOfBufferedRemoteResponses_forTest() const {
    std::lock_guard<std::mutex> lk(_mutex);
    return _remoteResponses.size();
}

void AsyncResultsMerger::_refreshHighWaterMark(WithLock lk) {
    // At this point, the high water mark may be the resume token of the last document we returned.
    // If no further results are eligible for return, we advance to the minimum promised sort key,
    // but only if doing so would not cause the high water mark to regress. A remote whose minimum
    // promised sort key has not yet caught up to the current high water mark (e.g. a config-server
    // cursor opened at the resume cluster time) must not be allowed to pull the high water mark
    // backward.
    if (auto minPromisedSortKey = _getMinPromisedSortKey(lk); minPromisedSortKey && !_ready(lk)) {
        const auto& minRemote = minPromisedSortKey->second;
        if (minRemote->eligibleForHighWaterMark) {
            BSONObj candidate = minPromisedSortKey->first;

            // A shard promise at or before the most recent swallowed control event may be that
            // control event's resume token. Control events are swallowed internally and are never
            // returned to the client, so such a token is not resumable. Degrade it to a
            // high-water-mark token at the same cluster time before adopting it into the high water
            // mark.
            if (_lastSwallowedControlEventClusterTime) {
                const auto candidateClusterTime =
                    ResumeToken::extractClusterTime(candidate.firstElement().Obj());
                if (candidateClusterTime <= *_lastSwallowedControlEventClusterTime) {
                    candidate =
                        BSON("" << ResumeToken::makeHighWaterMarkToken(
                                       candidateClusterTime, ResumeTokenData::kDefaultTokenVersion)
                                       .toDocument()
                                       .toBson());
                }
            }

            if (_highWaterMark.isEmpty() ||
                compareSortKeys(_highWaterMark, candidate, *_params.getSort()) < 0) {
                _highWaterMark = std::move(candidate);
                LOGV2_DEBUG(12163603,
                            5,
                            "Updated high water mark from min remote's min promised sort key",
                            "highWaterMark"_attr = _highWaterMark,
                            "remote"_attr = minRemote->shardId);

                // Advance the client-visible high water mark from the promised sort key only when
                // the promise is below the configured upper bound (e.g. the end of a bounded change
                // stream segment in ignore-removed-shards mode). The internal high water mark is
                // always advanced above so that the V2 stage can detect segment boundaries.
                if (_mayAdvanceClientHighWaterMarkFrom(lk, _highWaterMark)) {
                    _advanceClientHighWaterMark(lk);
                }
            }
        }
    }
}

BSONObj AsyncResultsMerger::_getHighWaterMark(WithLock lk) {
    _refreshHighWaterMark(lk);

    // The high water mark is stored in sort-key format: {"": <high watermark>}. We only return
    // the <high watermark> part of the sort key, which looks like {_data: ..., _typeBits: ...}.
    tassert(11052303,
            str::stream() << "Expected _highWaterMark to be either empty or of object type, got "
                          << _highWaterMark,
            _highWaterMark.isEmpty() || _highWaterMark.firstElement().type() == BSONType::object);
    if (_highWaterMark.isEmpty()) {
        return BSONObj();
    }

    // Return the <high watermark> part of the sort key without deep-copying it. The sub-object view
    // returned by 'Obj()' is unowned, so share the (immutable, ref-counted) buffer of
    // '_highWaterMark' with it instead of calling 'getOwned()', which would malloc and memcpy on
    // every call. This is called once per returned event on mongos.
    BSONObj result = _highWaterMark.firstElement().Obj();
    result.shareOwnershipWith(_highWaterMark);
    return result;
}

void AsyncResultsMerger::_advanceClientHighWaterMark(WithLock) {
    if (_highWaterMark.isEmpty()) {
        return;
    }
    if (_clientHighWaterMark.isEmpty() ||
        compareSortKeys(_highWaterMark, _clientHighWaterMark, *_params.getSort()) > 0) {
        _clientHighWaterMark = _highWaterMark;
    }
}

BSONObj AsyncResultsMerger::getHighWaterMark() {
    std::lock_guard<std::mutex> lk(_mutex);
    return _getHighWaterMark(lk);
}

BSONObj AsyncResultsMerger::getHighWaterMarkForClient() {
    std::lock_guard<std::mutex> lk(_mutex);

    // Let the internal high water mark advance from the (sanitized) minimum promised sort key of
    // the shards. Depending on whether promised-sort-key advancement is currently enabled, this may
    // also advance the client high water mark. The client high water mark is monotonic and is never
    // rolled back, so it is always safe to expose to clients, even if the internal high water mark
    // moves backward (e.g. when degraded-mode overfetch is undone).
    _refreshHighWaterMark(lk);

    // Make sure the client high water mark reflects the (sanitized) internal high water mark when
    // it is within the allowed bound. This also lets it catch up after the bound is raised or
    // removed following a bounded change stream segment.
    if (_mayAdvanceClientHighWaterMarkFrom(lk, _highWaterMark)) {
        _advanceClientHighWaterMark(lk);
    }

    tassert(13479500,
            "Expected the client high water mark to be set when the internal high water mark is",
            _highWaterMark.isEmpty() || !_clientHighWaterMark.isEmpty());

    if (_clientHighWaterMark.isEmpty()) {
        return BSONObj();
    }

    // Return the <high watermark> part of the sort key without deep-copying it, sharing the
    // (immutable, ref-counted) buffer of '_clientHighWaterMark' with the unowned sub-object view
    // returned by 'Obj()' instead of calling 'getOwned()'. This is called once per returned event
    // on mongos.
    BSONObj result = _clientHighWaterMark.firstElement().Obj();
    result.shareOwnershipWith(_clientHighWaterMark);
    return result;
}

void AsyncResultsMerger::setHighWaterMark(const BSONObj& highWaterMark) {
    // Extra wrapping necessary here because the high water mark is stored in sort-key format: {"":
    // <high watermark>}.
    auto newHighWaterMark = BSON("" << highWaterMark);
    LOGV2_DEBUG(12163600, 5, "Setting high water mark", "highWaterMark"_attr = newHighWaterMark);

    // This setter permits rollback of the internal high water mark when degraded-mode overfetch is
    // undone, but it must never roll back below the most recent event that has actually been
    // returned to the client. Doing so would allow the merge queue to re-deliver already-returned
    // events. The client-visible high water mark itself is never rolled back.
    std::lock_guard<std::mutex> lk(_mutex);
    _highWaterMark = std::move(newHighWaterMark);

    if (!_clientHighWaterMark.isEmpty() &&
        compareSortKeys(_highWaterMark, _clientHighWaterMark, *_params.getSort()) < 0) {
        _highWaterMark = _clientHighWaterMark;
    }

    _advanceClientHighWaterMark(lk);
}

void AsyncResultsMerger::setPromisedSortKeyHighWaterMarkUpperBound(
    boost::optional<Timestamp> upperBound) {
    std::lock_guard<std::mutex> lk(_mutex);
    _promisedSortKeyHighWaterMarkUpperBound = std::move(upperBound);
}

bool AsyncResultsMerger::_mayAdvanceClientHighWaterMarkFrom(WithLock,
                                                            const BSONObj& sortKey) const {
    if (!_promisedSortKeyHighWaterMarkUpperBound) {
        return true;
    }

    // An empty internal high water mark means there is nothing to advance from. The caller's
    // '_advanceClientHighWaterMark()' is a no-op in that case, so allow it through without trying
    // to parse a cluster time.
    if (sortKey.isEmpty()) {
        return true;
    }

    tassert(14224600,
            str::stream() << "Expected a resume token sort key, got " << sortKey,
            sortKey.firstElement().type() == BSONType::object);
    return ResumeToken::extractClusterTime(sortKey.firstElement().Obj()) <
        *_promisedSortKeyHighWaterMarkUpperBound;
}

boost::optional<AsyncResultsMerger::MinSortKeyRemotePair>
AsyncResultsMerger::_getMinPromisedSortKey(WithLock) const {
    const bool allRemotesReturnedMinSortKeys = _promisedMinSortKeys.size() == _remotes.size();
    return (_remotes.empty() || !allRemotesReturnedMinSortKeys)
        ? boost::optional<MinSortKeyRemotePair>{}
        : *_promisedMinSortKeys.begin();
}

AsyncResultsMerger::RemoteCursorPtr AsyncResultsMerger::_buildRemote(WithLock lk,
                                                                     const RemoteCursor& rc,
                                                                     const ShardTag& tag) {
    RemoteCursorData::IdType id = ++_nextId;
    ShardId shardId{std::string{rc.getShardId()}};

    auto remote =
        make_intrusive<RemoteCursorData>(id,
                                         rc.getHostAndPort(),
                                         rc.getCursorResponse().getNSS(),
                                         rc.getCursorResponse().getCursorId(),
                                         shardId,
                                         tag,
                                         rc.getCursorResponse().getPartialResultsReturned(),
                                         buildRetryStrategyFactory(_opCtx, shardId));

    // We don't check the return value of _addBatchToBuffer here; if there was an error, it will be
    // stored in the remote and the first call to ready() will return true.
    _addBatchToBuffer(lk, remote, rc.getCursorResponse());
    return remote;
}

void AsyncResultsMerger::_transitionToGetMoreInFlight(
    WithLock lk, RemoteCursorData& remote, executor::TaskExecutor::CallbackHandle cbHandle) {
    tassert(13753604,
            str::stream() << "Cannot dispatch a getMore for remote " << remote.shardId
                          << ": expected state Idle, found " << stateName(remote.state),
            std::holds_alternative<Idle>(remote.state));
    _setRemoteState(lk, remote, GetMoreInFlight{std::move(cbHandle)});
}

void AsyncResultsMerger::_completeGetMore(WithLock lk, RemoteCursorData& remote) {
    tassert(13753605,
            str::stream() << "Cannot complete a getMore for remote " << remote.shardId
                          << ": expected state GetMoreInFlight, found " << stateName(remote.state),
            std::holds_alternative<GetMoreInFlight>(remote.state));
    _setRemoteState(lk, remote, Idle{});
}

void AsyncResultsMerger::_enterBackoff(WithLock lk,
                                       RemoteCursorData& remote,
                                       executor::TaskExecutor::CallbackHandle timerCallbackHandle) {
    tassert(13753607,
            str::stream() << "Cannot enter backoff for remote " << remote.shardId
                          << ": expected state Idle, found " << stateName(remote.state),
            std::holds_alternative<Idle>(remote.state));
    _setRemoteState(lk, remote, InBackoff{std::move(timerCallbackHandle)});
}

void AsyncResultsMerger::_completeBackoff(WithLock lk, RemoteCursorData& remote) {
    tassert(13753606,
            str::stream() << "Cannot complete a backoff for remote " << remote.shardId
                          << ": expected state InBackoff, found " << stateName(remote.state),
            std::holds_alternative<InBackoff>(remote.state));
    _setRemoteState(lk, remote, Idle{});
}

void AsyncResultsMerger::_rearmBackoff(WithLock,
                                       RemoteCursorData& remote,
                                       executor::TaskExecutor::CallbackHandle timerCallbackHandle) {
    tassert(13753800,
            str::stream() << "Cannot re-arm a backoff for remote " << remote.shardId
                          << ": expected state InBackoff, found " << stateName(remote.state),
            std::holds_alternative<InBackoff>(remote.state));

    // The only transition which replaces in-flight work with in-flight work, and so the only one
    // which does not go through '_setRemoteState()'. It is safe here because the handle being
    // replaced belongs to the callback which is running right now - it is that callback which is
    // re-arming the timer - so nothing is stranded behind the dropped handle.
    remote.state = InBackoff{std::move(timerCallbackHandle)};
}

void AsyncResultsMerger::_setRemoteState(WithLock, RemoteCursorData& remote, RemoteState newState) {
    // A 'GetMoreInFlight' state carries the only handle that can cancel its getMore. Overwriting
    // one in-flight state with another would drop that handle and strand the old work, so every
    // path must first return the remote to 'Idle'.
    tassert(13753602,
            str::stream() << "Illegal per-remote state transition: would overwrite in-flight work "
                          << stateName(remote.state) << " with in-flight work "
                          << stateName(newState) << " for shard " << remote.shardId,
            !(isInFlight(remote.state) && isInFlight(newState)));

    LOGV2_DEBUG(13753603,
                4,
                "AsyncResultsMerger remote state transition",
                "shardId"_attr = remote.shardId.toString(),
                "cursorId"_attr = remote.cursorId,
                "oldState"_attr = stateName(remote.state),
                "newState"_attr = stateName(newState));

    remote.state = std::move(newState);
}

void AsyncResultsMerger::_assertIsReadyToDispatch(WithLock) const {
    // TODO SERVER-134806: replace the '_opCtx != nullptr' proxy with an explicit
    // opCtx-restoration readiness signal. Having an opCtx is a minimum for scheduling remote work,
    // but it might not be sufficient - as in SERVER-133148.
    tassert(13753601, "Cannot schedule a getMore without an OperationContext", _opCtx != nullptr);
}

void AsyncResultsMerger::_removeRemoteFromPromisedMinSortKeys(WithLock,
                                                              const RemoteCursorPtr& remote) {
    if (remote->promisedMinSortKey) {
        std::size_t erased = _promisedMinSortKeys.erase({*remote->promisedMinSortKey, remote});
        tassert(8456114,
                str::stream() << "Expected to find the promised min sort key in the set for remote "
                              << remote->shardId,
                erased == 1);
    }
}

void AsyncResultsMerger::_ensureHighWaterMarkIsMonotonicallyIncreasing(
    const BSONObj& current, const BSONObj& proposed, std::string_view context) const {
    tassert(10359104,
            str::stream() << "Cannot make high watermark go backwards (in " << context
                          << "()). Current: " << current << ", proposed: " << proposed,
            checkHighWaterMarkIsMonotonicallyIncreasing(current, proposed, *_params.getSort()));
}

void AsyncResultsMerger::_rebuildMergeQueueFromRemainingRemotes(WithLock) {
    // Predicate that determines which remotes to keep in the merge queue.
    struct KeepRemote {
        bool operator()(const RemoteCursorPtr& remote) const {
            return !remote->docBuffer.empty();
        }
    };

    // Construct a new merge queue using the 'KeepRemote' predicate, keeping only those remotes for
    // which we currently have documents buffered.
    auto filteredRemotesBegin =
        boost::make_filter_iterator<KeepRemote>(_remotes.begin(), _remotes.end());
    auto filteredRemotesEnd =
        boost::make_filter_iterator<KeepRemote>(_remotes.end(), _remotes.end());

    decltype(_mergeQueue) newMergeQueue(
        filteredRemotesBegin,
        filteredRemotesEnd,
        MergingComparator(_params.getSort().value_or(BSONObj()), _params.getCompareWholeSortKey()));

    // 'std::priority_queue<T>' doesn't have a clear nor assign method, so we need to swap the
    // cleaned merge queue instead.
    std::swap(_mergeQueue, newMergeQueue);
}

void AsyncResultsMerger::_determineInitialHighWaterMark() {
    // If we do not have any minimum promised sort keys, this is not a change stream. Return early.
    if (_promisedMinSortKeys.empty()) {
        return;
    }

    // Find the minimum promised sort key whose remote is eligible to contribute a high water mark.
    for (auto&& [minSortKey, remote] : _promisedMinSortKeys) {
        if (remote->eligibleForHighWaterMark) {
            _highWaterMark = minSortKey;
            _clientHighWaterMark = minSortKey;
            LOGV2_DEBUG(12163601,
                        5,
                        "Determined initial high water mark",
                        "highWaterMark"_attr = _highWaterMark,
                        "remote"_attr = remote->shardId);
            break;
        }
    }

    // We should always be guaranteed to find an eligible remote, if this is a change stream.
    tassert(8456104,
            "There should always be an eligible remote with a valid high watermark.",
            !_highWaterMark.isEmpty());
}

bool AsyncResultsMerger::_ready(WithLock lk) const {
    if (_lifecycleState != kAlive) {
        return true;
    }

    if (_eofNext) {
        // Mark this operation as ready to return boost::none due to reaching the end of a batch of
        // results from a tailable cursor.
        return true;
    }

    if (!_status.isOK()) {
        return true;
    }

    return _params.getSort() ? _readySorted(lk) : _readyUnsorted(lk);
}

bool AsyncResultsMerger::_readySorted(WithLock lk) const {
    if (_tailableMode == TailableModeEnum::kTailableAndAwaitData) {
        return _readySortedTailable(lk);
    }

    // Tailable non-awaitData cursors cannot have a sort.
    tassert(8456108,
            "_readySorted() should only be called for tailable cursors.",
            _tailableMode == TailableModeEnum::kNormal);

    return std::all_of(_remotes.begin(), _remotes.end(), [](const auto& remote) {
        return remote->hasNext() || remote->exhausted();
    });
}

bool AsyncResultsMerger::_readySortedTailable(WithLock lk) const {
    if (_mergeQueue.empty()) {
        return false;
    }

    // Read the top element from the merge queue.
    const auto& smallestRemote = _mergeQueue.top();
    const BSONObj& smallestResult = smallestRemote->docBuffer.front();
    auto keyWeWantToReturn = extractSortKey(smallestResult, _params.getCompareWholeSortKey());

    // We should always have a minPromisedSortKey for every remote in the sorted tailable case.
    auto minPromisedSortKey = _getMinPromisedSortKey(lk);
    tassert(11052304, "minPromisedSortKey does not exist", minPromisedSortKey);
    return compareSortKeys(keyWeWantToReturn, minPromisedSortKey->first, *_params.getSort()) <= 0;
}

bool AsyncResultsMerger::_readyUnsorted(WithLock) const {
    bool allExhausted = true;
    for (const auto& remote : _remotes) {
        if (!remote->exhausted()) {
            allExhausted = false;
        }

        if (remote->hasNext()) {
            return true;
        }
    }

    return allExhausted;
}

StatusWith<ClusterQueryResult> AsyncResultsMerger::nextReady() {
    std::lock_guard<std::mutex> lk(_mutex);

    // Calling 'nextReady()' when the 'AsyncResultsMerger' is not ready is a contract violation, so
    // we check the readiness in debug mode to catch errors during testing. We do not do a readiness
    // check in non-debug (production) builds to avoid the potential overhead of calling '_ready()'
    // every time. The worst case complexity of '_ready()' is O(N), where N is the number of shards.
    dassert(_ready(lk));

    if (_lifecycleState != kAlive) {
        return Status(ErrorCodes::IllegalOperation, "AsyncResultsMerger killed");
    }

    // We process additional transaction participants that have been put in the queue for
    // processing. This can happen at any time since receiving a response is asynchronous in nature.
    // The active-fetch path re-raises the first metadata failure so the command boundary implicitly
    // aborts the transaction and the client learns it is dead.
    uassertStatusOK(_processAdditionalTransactionParticipants(_opCtx, lk));

    if (!_status.isOK()) {
        return _status;
    }

    // Determine next result to return.
    NextReadyResult result = [&]() {
        if (_eofNext) {
            // Return an empty result.
            _eofNext = false;
            return NextReadyResult{};
        }

        return _params.getSort() ? _nextReadySorted(lk) : _nextReadyUnsorted(lk);
    }();

    // If undo-buffering is enabled, buffer the result for later usage if it's not empty.
    if (_undoModeUsers > 0) {
        if (std::get<ClusterQueryResult>(result).isEOF()) {
            // No result was returned. Clear undo state.
            _stateForNextReadyCallUndo.reset();
        } else {
            // A result was returned. Buffer it for a later undo call.
            _stateForNextReadyCallUndo.emplace(result);
        }
    }
    return std::get<ClusterQueryResult>(std::move(result));
}

Status AsyncResultsMerger::_processAdditionalTransactionParticipants(OperationContext* opCtx,
                                                                     WithLock) {
    auto firstError = Status::OK();
    const auto fcvSnapshot = serverGlobalParams.featureCompatibility.acquireFCVSnapshot();
    while (!_remoteResponses.empty()) {
        // Dequeue before processing so a response that raises during validation cannot be
        // reprocessed by a later drain (a re-raise from a cleanup drain during exception unwind
        // would terminate mongos). Continue after a failure so sibling responses still enroll
        // their participants; the first error wins.
        RemoteResponse response = std::move(_remoteResponses.front());
        _remoteResponses.pop();
        try {
            processAdditionalTransactionParticipantFromResponse(opCtx, response, fcvSnapshot);
        } catch (const DBException& ex) {
            if (firstError.isOK()) {
                firstError = ex.toStatus();
                LOGV2_DEBUG(13412900,
                            2,
                            "Failed to process additional transaction participant metadata",
                            "error"_attr = redact(firstError));
            }
        }
    }
    return firstError;
}

bool AsyncResultsMerger::_shouldProcessAdditionalParticipantsFor(OperationContext* opCtx,
                                                                 WithLock) const {
    return opCtx->inMultiDocumentTransaction() &&
        opCtx->getLogicalSessionId() == _params.getSessionId().map([&](const auto& lsid) {
            return makeLogicalSessionId(lsid, opCtx);
        }) &&
        opCtx->getTxnNumber() == _params.getTxnNumber();
}

void AsyncResultsMerger::_drainAndLatchAdditionalTransactionParticipants(OperationContext* opCtx,
                                                                         WithLock lk) noexcept {
    // Reachable from the implicitly-noexcept ~PinnedCursor: nothing may escape. The gate's
    // makeLogicalSessionId can uassert; the drain itself reports failures as Status.
    try {
        if (!_shouldProcessAdditionalParticipantsFor(opCtx, lk)) {
            return;
        }
        if (auto status = _processAdditionalTransactionParticipants(opCtx, lk); !status.isOK()) {
            if (auto txnRouter = TransactionRouter::get(opCtx)) {
                txnRouter.recordDeferredAbort(status);
            }
        }
    } catch (const DBException& ex) {
        LOGV2_DEBUG(13412901,
                    2,
                    "Failed to drain transaction participant metadata during cursor cleanup",
                    "error"_attr = redact(ex.toStatus()));
    }
}

void AsyncResultsMerger::drainAdditionalTransactionParticipantsAfterKill(
    OperationContext* opCtx) noexcept {
    std::lock_guard<std::mutex> lk(_mutex);
    _drainAndLatchAdditionalTransactionParticipants(opCtx, lk);
}

AsyncResultsMerger::NextReadyResult AsyncResultsMerger::_nextReadySorted(WithLock lk) {
    // Tailable non-awaitData cursors cannot have a sort.
    tassert(11052305,
            "Tailable non-awaitData cursors must not have a sort",
            _tailableMode != TailableModeEnum::kTailable);

    if (_mergeQueue.empty()) {
        return NextReadyResult{};
    }

    // Take the remote with the smallest result from the merge queue.
    RemoteCursorPtr smallestRemote = std::move(_mergeQueue.top());
    _mergeQueue.pop();

    tassert(8456109,
            "Expected to see a valid pointer for the remote with the smallest merge key.",
            smallestRemote);
    tassert(8456110,
            "Expected to still have buffered documents for the remote with the smallest merge key.",
            !smallestRemote->docBuffer.empty());
    tassert(8456111,
            "Expected to have an OK status for the remote with the smallest merge key.",
            smallestRemote->status.isOK());

    // Take the next document returned by the remote from the queue.
    BSONObj front = std::move(smallestRemote->docBuffer.front());
    smallestRemote->docBuffer.pop_front();

    // Re-populate the merging queue with the next result from 'smallestRemote', if it has a next
    // result.
    if (!smallestRemote->docBuffer.empty()) {
        _mergeQueue.push(smallestRemote);
    }

    NextReadyResult result{ClusterQueryResult{std::move(front), smallestRemote->shardId},
                           smallestRemote};

    // For sorted tailable awaitData cursors, update the high water mark to the document's sort key.
    if (_tailableMode == TailableModeEnum::kTailableAndAwaitData) {
        // Record swallowed control events regardless of whether the remote is eligible to
        // contribute a high water mark. This keeps '_lastSwallowedControlEventClusterTime' in sync
        // with every control event that is returned, so a promise that may refer to one of them can
        // never be adopted as a client-visible resume token.
        _recordSwallowedControlEvent(*std::get<ClusterQueryResult>(result).getResult());

        if (smallestRemote->eligibleForHighWaterMark) {
            // If the caller may undo this 'nextReady()' call, save the current high water marks so
            // that 'undoNextReady()' can restore them. This prevents an undone overfetched event
            // from advancing the client-visible high water mark.
            if (_undoModeUsers > 0) {
                _highWaterMarkBeforeUndo = _highWaterMark;
                _clientHighWaterMarkBeforeUndo = _clientHighWaterMark;
            }
            _updateHighWaterMark(lk, *std::get<ClusterQueryResult>(result).getResult());
        }
    }

    return result;
}

AsyncResultsMerger::NextReadyResult AsyncResultsMerger::_nextReadyUnsorted(WithLock) {
    size_t remotesAttempted = 0;
    while (remotesAttempted < _remotes.size()) {
        auto& remote = _remotes[_gettingFromRemote];
        // It is illegal to call this method if there is an error received from any shard.
        tassert(8456112, "Expected to have an OK status for every remote.", remote->status.isOK());

        if (remote->hasNext()) {
            BSONObj front = std::move(remote->docBuffer.front());
            remote->docBuffer.pop_front();

            if (_tailableMode == TailableModeEnum::kTailable && !remote->hasNext()) {
                // The cursor is tailable and we're about to return the last buffered result.
                // This means that the next value returned should be boost::none to indicate the
                // end of the batch.
                _eofNext = true;
            }

            // There is no high water mark for unsorted results merging, so the BSONObj high water
            // mark part is always empty here.
            return NextReadyResult{ClusterQueryResult{std::move(front), remote->shardId}, remote};
        }

        // Nothing from the current remote so move on to the next one.
        ++remotesAttempted;
        if (++_gettingFromRemote == _remotes.size()) {
            _gettingFromRemote = 0;
        }
    }

    // Nothing to return.
    return NextReadyResult{};
}

void AsyncResultsMerger::_recordSwallowedControlEvent(const BSONObj& value) {
    if (!value.hasField(Document::metaFieldChangeStreamControlEvent)) {
        return;
    }

    const auto sortKey = extractSortKey(value, _params.getCompareWholeSortKey());
    const auto controlEventClusterTime =
        ResumeToken::extractClusterTime(sortKey.firstElement().Obj());
    if (!_lastSwallowedControlEventClusterTime ||
        controlEventClusterTime > *_lastSwallowedControlEventClusterTime) {
        _lastSwallowedControlEventClusterTime = controlEventClusterTime;
    }
}

void AsyncResultsMerger::_updateHighWaterMark(WithLock lk, const BSONObj& value) {
    BSONObj nextHighWaterMark = (*_nextHighWaterMarkDeterminingStrategy)(value, _highWaterMark);

    LOGV2_DEBUG(10657528,
                5,
                "Checking monotonicity of high water mark tokens",
                "current"_attr = _highWaterMark,
                "next"_attr = nextHighWaterMark,
                "sort"_attr = *_params.getSort());

    // The following check is potentially very costly on large resume tokens, so we only execute it
    // in debug mode.
    dassert(checkHighWaterMarkIsMonotonicallyIncreasing(
        _highWaterMark, nextHighWaterMark, *_params.getSort()));
    _highWaterMark = std::move(nextHighWaterMark);
    LOGV2_DEBUG(12163602, 5, "Updated high water mark", "highWaterMark"_attr = _highWaterMark);

    // Advance the client-visible high water mark to match, but never roll it back.
    _advanceClientHighWaterMark(lk);
}

boost::optional<Milliseconds> AsyncResultsMerger::_calculateEffectiveAwaitDataTimeout(
    WithLock lk) const {
    // For sorted tailable awaitData cursors on multiple shards, cap the getMore timeout at
    // 1000ms. This is to ensure that we get a continuous stream of updates from each shard
    // with their most recent optimes, which allows us to return sorted $changeStream
    // results even if some shards are yet to provide a batch of data. If the timeout
    // specified by the client is greater than 1000ms, then it will be enforced elsewhere.
    return (_awaitDataTimeout && _params.getSort() && _remotes.size() > 1u
                ? std::min(*_awaitDataTimeout, Milliseconds{1000})
                : _awaitDataTimeout);
}

BSONObj AsyncResultsMerger::_makeRequest(WithLock lk,
                                         const RemoteCursorData& remote,
                                         const ServerGlobalParams::FCVSnapshot& fcvSnapshot) const {
    tassert(11052306,
            str::stream() << "Expected no in-flight async work for remote " << remote.shardId,
            !remote.hasInFlightWork());

    GetMoreCommandRequest getMoreRequest(remote.cursorId, std::string{remote.cursorNss.coll()});
    getMoreRequest.setBatchSize(_params.getBatchSize());

    // Test-only override, only reachable while the failpoint is enabled.
    if (auto scoped = overrideBatchSizeForShardGetMore.scoped();
        MONGO_unlikely(scoped.isActive())) {
        getMoreRequest.setBatchSize(scoped.getData().getIntField("batchSize"));
    }

    if (auto effectiveAwaitDataTimeout = _calculateEffectiveAwaitDataTimeout(lk)) {
        getMoreRequest.setMaxTimeMS(
            static_cast<std::int64_t>(durationCount<Milliseconds>(*effectiveAwaitDataTimeout)));
    }

    auto& remoteMetricsToInclude = _params.getRequestRemoteMetrics();
    // Check requestQueryStatsFromRemotes as a fallback for older cluster nodes that set only the
    // legacy bool field when sending AsyncResultsMergerParams over the wire.
    setRemoteMetricsToInclude(getMoreRequest,
                              (remoteMetricsToInclude && remoteMetricsToInclude->getQueryStats()) ||
                                  _params.getRequestQueryStatsFromRemotes(),
                              _opCtx);
    BSONObjBuilder bob;
    getMoreRequest.serialize(&bob);
    if (_params.getSessionId()) {
        BSONObjBuilder lsidBob{
            bob.subobjStart(OperationSessionInfoFromClient::kSessionIdFieldName)};
        _params.getSessionId()->serialize(&lsidBob);
        lsidBob.doneFast();

        // When the feature flag is enabled the command gets processed with
        // transaction_request_sender_details::attachTxnDetails. Using that method would add
        // startOrContinue which is unrecognized by versions earlier than 8.0 as it is part of the
        // feature flag.
        if (!gFeatureFlagAllowAdditionalParticipants.isEnabled(fcvSnapshot)) {
            if (_params.getTxnNumber()) {
                bob.append(OperationSessionInfoFromClient::kTxnNumberFieldName,
                           *_params.getTxnNumber());
            }

            if (_params.getAutocommit()) {
                bob.append(OperationSessionInfoFromClient::kAutocommitFieldName,
                           *_params.getAutocommit());
            }
        }
    }
    return bob.obj();
}

Status AsyncResultsMerger::scheduleGetMores() {
    std::lock_guard<std::mutex> lk(_mutex);
    return _scheduleGetMores(lk);
}


Status AsyncResultsMerger::releaseMemory() {
    boost::optional<AsyncRequestsSender> sender;

    {
        AsyncRequestsSender::ShardHostMap shardHostMap;
        std::vector<AsyncRequestsSender::Request> requests;

        std::lock_guard<std::mutex> lk(_mutex);

        requests.reserve(_remotes.size());
        for (const auto& remote : _remotes) {
            if (!remote->status.isOK()) {
                return remote->status;
            }
            if (remote->exhausted()) {
                continue;
            }
            const std::vector<mongo::CursorId> params{remote->cursorId};
            ReleaseMemoryCommandRequest releaseMemoryCmd(params);
            releaseMemoryCmd.setDbName(remote->cursorNss.dbName());
            BSONObjBuilder commandObj;
            releaseMemoryCmd.serialize(&commandObj);

            shardHostMap.emplace(remote->shardId, remote->shardHostAndPort);
            requests.emplace_back(remote->shardId, commandObj.obj());
        }

        sender.emplace(_opCtx,
                       _executor,
                       _params.getNss().dbName(),
                       requests,
                       ReadPreferenceSetting::get(_opCtx),
                       Shard::RetryPolicy::kStrictlyNotIdempotent,
                       /*resourceYielder=*/nullptr,
                       shardHostMap);
    }

    Status resStatus = Status::OK();
    BSONObjBuilder finalMessageBuilder;

    while (!sender->done()) {
        auto status = getStatusFromReleaseMemoryCommandResponse(sender->next());
        if (status.isOK()) {
            continue;
        }

        // Wait for responses from the other shards if the error is any of the errors in
        // 'safeErrorCodes' since for those errors we can guarantee that the data has not been
        // corrupted and it is safe to continue the execution. We must wait for the other shards
        // to be sure that none returned a fatal error.
        if (std::find(kSafeErrorCodesForRetrying.begin(),
                      kSafeErrorCodesForRetrying.end(),
                      status.code()) == kSafeErrorCodesForRetrying.end()) {
            // The shard returned a fatal error. Return immediately since the cursor will be killed
            // anyway.
            sender->stopRetrying();
            return status;
        }

        finalMessageBuilder.append(status.codeString(), status.reason());

        resStatus = status;
    }

    if (!resStatus.isOK()) {
        return Status{ErrorCodes::ReleaseMemoryShardError, finalMessageBuilder.obj().toString()};
    }

    return resStatus;
}

Status AsyncResultsMerger::_scheduleGetMores(WithLock lk) {
    // Before scheduling more work, check whether the cursor has been invalidated.
    _assertNotInvalidated(lk);

    // Reveal opCtx errors (such as MaxTimeMSExpired) and reflect them in the remote status.
    _assertIsReadyToDispatch(lk);
    if (auto interruptStatus = _opCtx->checkForInterruptNoAssert(); !interruptStatus.isOK()) {
        for (auto&& remote : _remotes) {
            if (!remote->exhausted()) {
                _cleanUpFailedBatch(lk, interruptStatus, *remote);
            }
        }
        return interruptStatus;
    }

    CurOp::get(_opCtx)->maybeLogSlowQueryStalled();

    // Schedule remote work on hosts for which we need more results.
    std::vector<RemoteCursorPtr> remotes;
    for (auto& remote : _remotes) {
        if (!remote->status.isOK()) {
            return remote->status;
        }

        if (!remote->hasNext() && !remote->exhausted() && !remote->hasInFlightWork()) {
            // If this remote is not exhausted and it has no in-flight async work, schedule
            // work to retrieve the next batch.
            remotes.push_back(remote);
        }
    }

    return _scheduleGetMoresForRemotes(lk, _opCtx, remotes);
}

Status AsyncResultsMerger::_sendRequestWithRetries(WithLock lk,
                                                   const executor::RemoteCommandRequest& request,
                                                   const RemoteCursorPtr& remote) {
    auto callbackStatus = _executor->scheduleRemoteCommand(
        request,
        [self = shared_from_this(), remote /* intrusive_ptr copy! */](auto const& cbData) {
            // Parse response outside of the mutex.
            auto parsedResponse = [&](const auto& cbData) -> StatusWith<CursorResponse> {
                if (!cbData.response.isOK()) {
                    return cbData.response.status;
                }
                auto cursorResponseStatus =
                    _parseCursorResponse(cbData.response.data, remote->cursorId);
                if (!cursorResponseStatus.isOK()) {
                    return cursorResponseStatus.getStatus().withContext(
                        "Error on remote shard " + remote->shardHostAndPort.toString());
                }
                return std::move(cursorResponseStatus.getValue());
            }(cbData);

            // Handle the response and update the remote's status under the mutex.
            std::lock_guard<std::mutex> lk(self->_mutex);
            self->_handleBatchResponse(lk, cbData, parsedResponse, remote);
        },
        *_subBaton);

    if (!callbackStatus.isOK()) {
        return callbackStatus.getStatus();
    }

    _transitionToGetMoreInFlight(lk, *remote, callbackStatus.getValue());
    return Status::OK();
}

Status AsyncResultsMerger::_scheduleGetMoresForRemotes(
    WithLock lk, OperationContext* opCtx, const std::vector<RemoteCursorPtr>& remotes) {
    tassert(8456105, "An OperationContext is required for scheduling getMores.", opCtx);

    if (remotes.empty()) {
        return Status::OK();
    }

    const auto fcvSnapshot = serverGlobalParams.featureCompatibility.acquireFCVSnapshot();

    std::vector<AsyncRequestsSender::Request> asyncRequests;
    asyncRequests.reserve(remotes.size());
    for (const auto& remote : remotes) {
        asyncRequests.emplace_back(remote->shardId, _makeRequest(lk, *remote, fcvSnapshot));
    }

    // Build the batch of requests to send if inside a transaction.
    auto txnRequests = [&] {
        if (gFeatureFlagAllowAdditionalParticipants.isEnabled(fcvSnapshot)) {
            return transaction_request_sender_details::attachTxnDetails(opCtx,
                                                                        std::move(asyncRequests));
        }
        return std::move(asyncRequests);
    }();
    std::vector<executor::RemoteCommandRequest> executorRequests;
    executorRequests.reserve(txnRequests.size());
    for (size_t i = 0; i < txnRequests.size(); i++) {
        const auto& remote = remotes[i];
        executorRequests.emplace_back(remote->getTargetHost(),
                                      remote->cursorNss.dbName(),
                                      std::move(txnRequests[i].cmdObj),
                                      opCtx);
    }

    for (size_t i = 0; i < executorRequests.size(); i++) {
        auto status = _sendRequestWithRetries(lk, executorRequests[i], remotes[i]);

        if (!status.isOK()) {
            return status;
        }
    }

    return Status::OK();
}

/*
 * Note: When nextEvent() is called to do retries, only the remotes with retriable errors will be
 * rescheduled because:
 *
 * 1. Other pending remotes still have callback assigned to them.
 * 2. Remotes that already has some result will have a non-empty buffer.
 * 3. Remotes that reached maximum retries will be in 'exhausted' state.
 */
StatusWith<executor::TaskExecutor::EventHandle> AsyncResultsMerger::nextEvent() {
    std::lock_guard<std::mutex> lk(_mutex);

    if (_lifecycleState != kAlive) {
        // Can't schedule further network operations if the ARM is being killed.
        return Status(ErrorCodes::IllegalOperation,
                      "nextEvent() called on a killed AsyncResultsMerger");
    }

    if (_currentEvent.isValid()) {
        // We can't make a new event if there's still an unsignaled one, as every event must
        // eventually be signaled.
        return Status(ErrorCodes::IllegalOperation,
                      "nextEvent() called before an outstanding event was signaled");
    }

    if (auto getMoresStatus = _scheduleGetMores(lk); !getMoresStatus.isOK()) {
        return getMoresStatus;
    }

    auto eventStatus = _executor->makeEvent();
    if (!eventStatus.isOK()) {
        return eventStatus;
    }
    auto eventToReturn = eventStatus.getValue();
    _currentEvent = eventToReturn;

    // It's possible that after we told the caller we had no ready results but before we replaced
    // _currentEvent with a new event, new results became available. In this case we have to signal
    // the new event right away to propagate the fact that the previous event had been signaled to
    // the new event.
    _signalCurrentEventIfReady(lk);
    return eventToReturn;
}

void AsyncResultsMerger::_assertNotInvalidated(WithLock lk) {
    if (auto minPromisedSortKey = _getMinPromisedSortKey(lk)) {
        const auto& minRemote = minPromisedSortKey->second;
        uassert(ChangeStreamInvalidationInfo{minPromisedSortKey->first.firstElement().Obj()},
                "Change stream invalidated",
                !(minRemote->invalidated && !_ready(lk)));
    }
}

StatusWith<CursorResponse> AsyncResultsMerger::_parseCursorResponse(const BSONObj& responseObj,
                                                                    CursorId expectedCursorId) {
    auto getMoreParseStatus = CursorResponse::parseFromBSON(responseObj);
    if (!getMoreParseStatus.isOK()) {
        return getMoreParseStatus.getStatus();
    }

    auto cursorResponse = std::move(getMoreParseStatus.getValue());

    // If we get a non-zero cursor id that is not equal to the established cursor id, we will fail
    // the operation.
    if (cursorResponse.getCursorId() != 0 && expectedCursorId != cursorResponse.getCursorId()) {
        return Status(ErrorCodes::BadValue,
                      str::stream() << "Expected cursorid " << expectedCursorId << " but received "
                                    << cursorResponse.getCursorId());
    }

    return std::move(cursorResponse);
}

void AsyncResultsMerger::_updateRemoteMetadata(WithLock lk,
                                               const RemoteCursorPtr& remote,
                                               const CursorResponse& response) {
    // Update the cursorId; it is sent as '0' when the cursor has been exhausted on the shard.
    remote->cursorId = response.getCursorId();

    // If the response indicates that the cursor has been invalidated, mark the corresponding remote
    // as invalidated. This also signifies that the shard cursor has been closed.
    remote->invalidated = response.getInvalidated();
    tassert(5493705,
            "Unexpectedly encountered invalidated cursor with non-zero ID",
            !(remote->invalidated && remote->cursorId > 0));

    if (auto postBatchResumeToken = response.getPostBatchResumeToken()) {
        // We only expect to see this for change streams.
        tassert(11052307, "Expected sort specification for change streams", _params.getSort());
        tassert(11052308,
                str::stream() << "Unexpected sort specification " << *_params.getSort(),
                SimpleBSONObjComparator::kInstance.evaluate(*_params.getSort() ==
                                                            change_stream_constants::kSortSpec));

        // The postBatchResumeToken should never be empty.
        tassert(
            11052309, "postBatchResumeToken must not be empty", !postBatchResumeToken->isEmpty());

        // Note that the PBRT is an object of format {_data: ..., _typeBits: ...} that we must wrap
        // in a sort key so that it can compare correctly with sort keys from other streams.
        auto newMinSortKey = BSON("" << *postBatchResumeToken);

        // Determine whether the new batch is eligible to provide a high water mark resume token.
        remote->eligibleForHighWaterMark =
            _checkHighWaterMarkEligibility(lk, newMinSortKey, *remote, response);

        // The most recent minimum sort key should never be smaller than the previous promised
        // minimum sort key for this remote, if a previous promised minimum sort key exists.
        if (auto& oldMinSortKey = remote->promisedMinSortKey) {
            _ensureHighWaterMarkIsMonotonicallyIncreasing(
                *oldMinSortKey, newMinSortKey, "_updateRemoteMetadata");
            tassert(11052310,
                    fmt::format("Expected size of promised min sort key set {} to not be greater "
                                "than the size of remotes {}",
                                _promisedMinSortKeys.size(),
                                _remotes.size()),
                    _promisedMinSortKeys.size() <= _remotes.size());
            std::size_t erased = _promisedMinSortKeys.erase({*oldMinSortKey, remote});
            tassert(8456106, "Expected to find the promised min sort key in the set.", erased == 1);
        }
        _promisedMinSortKeys.insert({newMinSortKey, remote});
        remote->promisedMinSortKey = std::move(newMinSortKey);
    }
}

bool AsyncResultsMerger::_checkHighWaterMarkEligibility(WithLock,
                                                        BSONObj newMinSortKey,
                                                        const RemoteCursorData& remote,
                                                        const CursorResponse& response) const {
    // If the cursor is not on the "config.shards" namespace, then it is a normal shard cursor.
    // These cursors are always eligible to provide a high water mark resume token.
    if (remote.cursorNss != NamespaceString::kConfigsvrShardsNamespace) {
        return true;
    }

    // If we are here, the cursor is on the "config.shards" namespace. This is an internal cursor
    // which monitors for the addition of new shards. There are two special cases which we must
    // handle for this cursor:
    //
    //   - The user specified a 'startAtOperationTime' in the future. This is a problem because the
    //     config cursor must always be opened at the current clusterTime, to ensure that it
    //     detects all shards that are added after the change stream is dispatched. We must make
    //     sure that the high water mark ignores the config cursor's minimum promised sort keys,
    //     otherwise we will end up returning a token that is earlier than the start time
    //     requested by the user.
    //
    //   - The cursor returns a "shard added" event. All events produced by the config cursor are
    //     handled and swallowed internally by the stream. We therefore do not want to allow
    //     their resume tokens to be exposed to the user via the postBatchResumeToken mechanism,
    //     since these token are not actually resumable. See SERVER-47810 for further details.

    // If the current high water mark is ahead of the config cursor, it implies that the client has
    // opened a stream with a startAtOperationTime in the future. We should hold the high water mark
    // at the user-specified start time until the config server catches up to it. The config cursor
    // is therefore not eligible to provide a new high water mark.
    if (compareSortKeys(newMinSortKey, _highWaterMark, *_params.getSort()) < 0) {
        return false;
    }

    // If the config server returns an event which indicates a change in the cluster topology, it
    // will be swallowed by the stream. It will not be returned to the user, and it should not be
    // eligible to become the high water mark either.
    if (!response.getBatch().empty()) {
        return false;
    }

    // If we are here, then the only remaining reason not to mark this batch as eligible is if the
    // current batch's sort key is the same as the last batch's, and the last batch was ineligible.
    // Therefore, if the previous batch was eligible, this batch is as well.
    if (remote.eligibleForHighWaterMark) {
        return true;
    }

    // If we are here, then either the last batch we received was ineligible for one of the reasons
    // outlined above, or this is the first batch we have ever received for this cursor. If this is
    // the first batch, then we always mark the config cursor as ineligible so that the initial high
    // water mark will be taken from one of the shards instead. If we received an ineligible batch
    // last time, then the current batch is only eligible if its sort key is greater than the last.
    return remote.promisedMinSortKey &&
        compareSortKeys(newMinSortKey, *remote.promisedMinSortKey, *_params.getSort()) > 0;
}

StatusWith<executor::TaskExecutor::CallbackHandle> AsyncResultsMerger::_scheduleBackoffTimer(
    WithLock, const RemoteCursorPtr& remote, Milliseconds timerDelay, Milliseconds backoffDelay) {
    // The backoff wait always runs on the executor ('scheduleWorkAt'), regardless of whether the
    // ARM is attached: the callback runs on an executor thread either way, so detach/reattach is
    // orthogonal to a pending backoff and the timer survives detach at full length. The callback
    // captures the ARM by weak_ptr, so a pending backoff does not keep the ARM alive.
    //
    // 'timerDelay' is the deadline of this particular arming, while 'backoffDelay' is the delay the
    // retry strategy asked for. The two differ only when a stalled callback re-arms itself: the
    // re-armed timer is short ('kArmRetryBackoffStallPollInterval') but the backoff it stands in
    // for is still the full one, which is what a fully elapsed backoff must record.
    auto swHandle = _executor->scheduleWorkAt(
        _executor->now() + timerDelay,
        [weak = weak_from_this(), remote /* intrusive_ptr copy! */, backoffDelay](
            const executor::TaskExecutor::CallbackArgs& args) {
            auto self = weak.lock();
            if (!self) {
                // Do not continue here if the last shared_ptr pointing to this
                // 'AsyncResultsMerger' instance has already gone out of scope. In this case
                // there is no need to schedule further retries.
                return;
            }

            std::lock_guard<std::mutex> lk(self->_mutex);
            self->_onArmRetryTimerFired(lk, remote, backoffDelay, args);
        });
    if (!swHandle.isOK()) {
        return swHandle;
    }

    // The backoff timer is now armed with a deadline fixed relative to the current mock-clock
    // reading. Enter the observation-only fail point so tests can synchronize on this point via
    // 'waitForTimesEntered()' before advancing the mock clock. Behavior is unchanged.
    if (MONGO_unlikely(armRetryBackoffScheduledForTesting.shouldFail())) {
        // Intentionally empty: only the entry count is observed.
    }
    return swHandle;
}

void AsyncResultsMerger::_onArmRetryTimerFired(WithLock lk,
                                               const RemoteCursorPtr& remote,
                                               Milliseconds backoffDelay,
                                               const executor::TaskExecutor::CallbackArgs& args) {
    // Test-only: instead of completing the backoff, keep it armed so a test can drive
    // 'kill()'/'closeShardCursors()'/detach against a pending backoff. Re-arming goes through
    // '_scheduleBackoffTimer()' like any other arming, so 'InBackoff' always names the live timer
    // and 'cancelAsyncWork()' remains the only way a backoff is cancelled.
    //
    // The liveness check is what makes the re-arm safe. It and 'cancelAsyncWork()' both run under
    // '_mutex', so a cancellation either lands before this point - and is observed here, so we stop
    // polling instead of publishing a handle nobody will cancel - or after we release '_mutex', by
    // which time 'InBackoff' names the timer we just armed and can cancel it.
    if (args.status.isOK() && MONGO_unlikely(stallArmRetryBackoff.shouldFail()) &&
        _lifecycleState == kAlive && _status.isOK() && !remote->closed) {
        if (auto swHandle =
                _scheduleBackoffTimer(lk, remote, kArmRetryBackoffStallPollInterval, backoffDelay);
            swHandle.isOK()) {
            _rearmBackoff(lk, *remote, std::move(swHandle.getValue()));
            return;
        }
        // The executor refused the re-arm (e.g. it is shutting down): fall through and run the
        // retry with the original, still-OK status.
    }

    _completeBackoff(lk, *remote);
    // Unlike the getMore response, a backoff timer is not dropped for a closed remote, but is
    // dropped once the ARM has recorded a fatal error: there is nothing left to retry.
    if (_lifecycleState != kAlive || !_status.isOK()) {
        _onAsyncWorkDropped(lk);
        return;
    }

    // Record only a backoff that fully elapsed. A non-OK status means the timer was cancelled
    // ('closeShardCursors()', 'kill()', or executor shutdown), so it contributes no backoff time.
    if (args.status.isOK()) {
        remote->retryStrategy.recordBackoff(backoffDelay);
    }
    _signalCurrentEventIfReady(lk);
}

void AsyncResultsMerger::_keepRecordOfAdditionalTxnParticipants(
    WithLock,
    const CbData& cbData,
    const StatusWith<CursorResponse>& parsedResponse,
    const RemoteCursorPtr& remote) {
    if (!parsedResponse.isOK()) {
        return;
    }
    if (const auto fcvSnapshot = serverGlobalParams.featureCompatibility.acquireFCVSnapshot();
        !gFeatureFlagAllowAdditionalParticipants.isEnabled(fcvSnapshot)) {
        return;
    }
    // A shard is not expected to return malformed transaction metadata. If it does, fail the query
    // rather than stall the cursor: a non-OK '_status' makes '_ready()' true, so the failure
    // surfaces at the next 'nextReady()' (and wakes any waiter).
    auto parsedMetadata =
        parseParticipantResponseMetadataOrFailure(remote->shardId, cbData.response.data);
    if (!parsedMetadata.isOK()) {
        _status = parsedMetadata.getStatus();
        return;
    }
    // Here we buffer the parsed parts of the response pertaining to additional transaction
    // participants. Additional transaction participants processing cannot occur here
    // directly since access to the underlying transaction router is not thread-safe.
    _remoteResponses.push(
        {.shardId = remote->shardId, .parsedMetadata = std::move(parsedMetadata.getValue())});
    // To avoid data race issues we delay processing until the actual owner thread of the
    // ARM drains the queue.
    // Only log when additional participants were actually added.
    if (const auto& additionalParticipants =
            _remoteResponses.back().parsedMetadata.txnResponseMetadata.getAdditionalParticipants();
        additionalParticipants && !additionalParticipants->empty()) {
        LOGV2_DEBUG(13412904,
                    2,
                    "Buffered response for additional transaction participant processing",
                    "shardId"_attr = remote->shardId);
    }
}

void AsyncResultsMerger::_onAsyncWorkDropped(WithLock lk) {
    // Wake any 'nextEvent()' waiter first; if a kill is in progress and this was the last
    // outstanding async work, complete the kill.
    _signalCurrentEventIfReady(lk);
    if (_lifecycleState == kKillStarted) {
        _cleanUpKilledBatch(lk);
    }
}

void AsyncResultsMerger::_handleBatchResponse(WithLock lk,
                                              CbData const& cbData,
                                              StatusWith<CursorResponse>& parsedResponse,
                                              const RemoteCursorPtr& remote) {
    // Got a response from remote, so indicate we are no longer waiting for one.
    _completeGetMore(lk, *remote);

    _keepRecordOfAdditionalTxnParticipants(lk, cbData, parsedResponse, remote);

    // On shutdown, or if the remote has been closed via 'closeShardCursors()', there is no need to
    // process the response. This deliberately does not consult '_status': a successful getMore
    // response that arrives after a fatal error was recorded still has to update the remote's
    // cursor id (so a closed cursor is not sent a redundant killCursors) and the aggregated
    // metrics.
    if (_lifecycleState != kAlive || remote->closed) {
        _onAsyncWorkDropped(lk);
        return;
    }

    try {
        auto& retryStrategy = remote->retryStrategy;

        if (parsedResponse.isOK()) {
            retryStrategy.recordSuccess(remote->shardHostAndPort);
            _processBatchResults(lk, parsedResponse.getValue(), remote);
            if (!remote->exhausted()) {
                // Reset the retryStrategy so it doesn't leak state across getMores. Note this must
                // come after recordSuccess() above to fulfill the RetryStrategy usage contract.
                remote->retryStrategy = remote->retryStrategyFactory();
            }
        } else if (retryStrategy.recordFailureAndEvaluateShouldRetry(
                       parsedResponse.getStatus(),
                       remote->shardHostAndPort,
                       cbData.response.getErrorLabels(),
                       cbData.response.getBaseBackoffMS())) {
            // The getMore failed with a retryable error. We want to apply the backoff policy to
            // schedule the next retry after the proscribed delay.
            //
            // Note: the code block here does not actually schedule any remote command retry. The
            // new network request to the shard won't be scheduled until the next call to
            // 'nextEvent()'. That calling thread will be blocked on '_currentEvent' until this
            // callback signals it, and then it will re-enter '_scheduleGetMores()' to schedule a
            // new getMore with a fresh OperationContext.
            //
            // This complexity is because there have been historical problems with attempting to
            // schedule the retry immediately, since the callback from the executor is not
            // guaranteed to be on the same thread as the original getMore, and the original
            // getMore's OperationContext may have been detached from the ARM by the time this
            // callback runs. Doing a prompt/speedy retry is not the priority here - correctness is
            // more important. So, we simply record the backoff delay and signal '_currentEvent' so
            // that the next call to 'nextEvent()' will schedule a new getMore with a fresh
            // OperationContext.
            const auto delay = retryStrategy.getNextRetryDelay();
            // The returned handle cancels the backoff timer; the timer itself never dispatches the
            // retry (see '_onArmRetryTimerFired()'). The timer is armed here with 'delay' as both
            // its deadline and the backoff it stands in for; only a stalled callback re-arming
            // itself makes those two differ.
            auto swHandle = _scheduleBackoffTimer(lk, remote, delay, delay);
            if (!swHandle.isOK()) {
                // Refused synchronously (e.g. the executor is shut down), like a refused
                // 'scheduleRemoteCommand()': the remote stays 'Idle' and the error is recorded.
                _cleanUpFailedBatch(lk, swHandle.getStatus(), *remote);
                _signalCurrentEventIfReady(lk);
                return;
            }
            // Entering 'InBackoff' after scheduling is safe: the callback needs '_mutex', which we
            // hold, so it cannot observe the remote before the state is set.
            _enterBackoff(lk, *remote, std::move(swHandle.getValue()));
            return;
        } else {
            _cleanUpFailedBatch(lk, parsedResponse.getStatus(), *remote);
        }
    } catch (const DBException& e) {
        remote->status = e.toStatus();

        // '_cleanUpFailedBatch()' can reset the status of the remote from non-OK to ok if
        // partial results are allowed.
        _cleanUpFailedBatch(lk, remote->status, *remote);
    }
    _signalCurrentEventIfReady(lk);  // Wake up anyone waiting on '_currentEvent'.
}

void AsyncResultsMerger::_cleanUpKilledBatch(WithLock lk) {
    tassert(11052311, "Expected kill started state", _lifecycleState == kKillStarted);

    // If this is the last callback to run then we are ready to free the ARM. We signal the
    // '_killCompleteInfo', which the caller of kill() may be waiting on.
    if (!_haveOutstandingBatchRequests(lk)) {
        tassert(
            11052312, "Expected shutdown to be invoked before freeing the ARM", _killCompleteInfo);
        _killCompleteInfo->signalFutures();

        _lifecycleState = kKillComplete;
    }
}

void AsyncResultsMerger::_cleanUpFailedBatch(WithLock lk, Status status, RemoteCursorData& remote) {
    // 'cleanUpFailedBatch()' can reset the remote's status from non-OK back to OK if partial
    // results are allowed.
    remote.cleanUpFailedBatch(status, _params.getAllowPartialResults());

    // If the remote's status still contains an error, and the AsyncResultsMerger's status is not
    // yet set to an error, set it. The first non-OK status will win here. Afterwards, the status of
    // the AsyncResultsMerger will never be changed back to non-OK.
    if (!remote.status.isOK() && _status.isOK()) {
        _status = remote.status;

        // Release memory for document buffers as early as possible.
        // This is ok, because once the AsyncResultsMerger has stored a non-OK '_status' value, it
        // does not return any further results.
        _clearBuffers(lk);
    }
}

void AsyncResultsMerger::_clearBuffers(WithLock lk) {
    // Clear buffers for all remotes.
    for (auto& remote : _remotes) {
        // Create a new docBuffer instance to make sure that the old one fully releases its memory.
        remote->docBuffer = decltype(remote->docBuffer)();
        remote->promisedMinSortKey.reset();
    }

    decltype(_promisedMinSortKeys) newPromisedMinSortKeys(
        PromisedMinSortKeyComparator(_params.getSort().value_or(BSONObj())));
    std::swap(_promisedMinSortKeys, newPromisedMinSortKeys);

    // 'std::priority_queue<T>' doesn't have a clear nor assign method, so we need to swap the
    // cleaned merge queue instead.
    decltype(_mergeQueue) newMergeQueue(
        _remotes.end(),
        _remotes.end(),
        MergingComparator(_params.getSort().value_or(BSONObj()), _params.getCompareWholeSortKey()));
    std::swap(_mergeQueue, newMergeQueue);
}

void AsyncResultsMerger::_processBatchResults(WithLock lk,
                                              const CursorResponse& cursorResponse,
                                              const RemoteCursorPtr& remote) {
    if (const auto& remoteMetrics = cursorResponse.getCursorMetrics()) {
        _metrics.aggregateCursorMetrics(*remoteMetrics);
    }

    // Save the batch in the remote's buffer.
    if (!_addBatchToBuffer(lk, remote, cursorResponse)) {
        return;
    }

    // If the cursor is tailable and we just received an empty batch, the next return value should
    // be boost::none in order to indicate the end of the batch. We do not ask for the next batch if
    // the cursor is tailable, as batches received from remote tailable cursors should be passed
    // through to the client as-is. (Note: tailable cursors are only valid on unsharded collections,
    // so the end of the batch from one shard means the end of the overall batch).
    if (_tailableMode == TailableModeEnum::kTailable && !remote->hasNext()) {
        tassert(
            11052313,
            fmt::format("Expected the number of remotes to be 1 instead of {}", _remotes.size()),
            _remotes.size() == 1);
        _eofNext = true;
    }
}

bool AsyncResultsMerger::_addBatchToBuffer(WithLock lk,
                                           const RemoteCursorPtr& remote,
                                           const CursorResponse& response) {
    tassert(8456107,
            "Expected _addBatchToBuffer() to be called for not-yet closed remote.",
            !remote->closed);

    _updateRemoteMetadata(lk, remote, response);

    // Once the AsyncResultsMerger contains a non-OK status or has received a kill command, it is
    // not necessary to buffer the received documents anymore. These can be immediately discarded so
    // the memory usage of the AsyncResultsMerger is not unnecessarily inflated.
    if (!_status.isOK() || _lifecycleState != kAlive) {
        return false;
    }

    for (const auto& obj : response.getBatch()) {
        // If there's a sort, we're expecting the remote node to have given us back a sort key.
        if (_params.getSort()) {
            auto key = obj[AsyncResultsMerger::kSortKeyField];
            if (!key) {
                remote->status =
                    Status(ErrorCodes::InternalError,
                           str::stream() << "Missing field '" << AsyncResultsMerger::kSortKeyField
                                         << "' in document: " << obj);
                _cleanUpFailedBatch(lk, remote->status, *remote);

                return false;
            } else if (!_params.getCompareWholeSortKey() && !key.isABSONObj()) {
                remote->status =
                    Status(ErrorCodes::InternalError,
                           str::stream() << "Field '" << AsyncResultsMerger::kSortKeyField
                                         << "' was not of type Object in document: " << obj);
                _cleanUpFailedBatch(lk, remote->status, *remote);
                return false;
            }
        }

        remote->docBuffer.push_back(obj);
    }

    // If we're doing a sorted merge, then we have to make sure to put this remote onto the merge
    // queue.
    if (_params.getSort() && !response.getBatch().empty()) {
        _mergeQueue.push(remote);
    }
    return true;
}

void AsyncResultsMerger::_signalCurrentEventIfReady(WithLock lk) {
    // We signal if we're ready to respond or if there are no more pending requests to be received.
    // In the latter case we expect the caller to schedule more getMore requests.
    if (_currentEvent.isValid() && (_ready(lk) || !_haveOutstandingBatchRequests(lk))) {
        // To prevent ourselves from signalling the event twice, we set '_currentEvent' as invalid
        // after signalling it.
        _executor->signalEvent(_currentEvent);
        _currentEvent = executor::TaskExecutor::EventHandle();
    }
}

bool AsyncResultsMerger::_haveOutstandingBatchRequests(WithLock) {
    return std::any_of(_remotes.begin(), _remotes.end(), [](const auto& remote) {
        return remote->hasInFlightWork();
    });
}

void AsyncResultsMerger::_scheduleKillCursors(WithLock lk, OperationContext* opCtx) {
    tassert(11052314,
            "Expected shutdown to be invoked before killing cursors for remote",
            _killCompleteInfo);

    for (const auto& remote : _remotes) {
        remote->scheduleKillCursors(lk, _executor.get(), opCtx);
    }
}

SharedSemiFuture<void> AsyncResultsMerger::kill(OperationContext* opCtx) {
    std::lock_guard<std::mutex> lk(_mutex);

    if (_killCompleteInfo) {
        tassert(11052315,
                "Unexpected alive state since shutdown was invoked before",
                _lifecycleState != kAlive);
        return _killCompleteInfo->getFuture();
    }

    tassert(11052316,
            "Expected alive state when starting shutting down the ARM",
            _lifecycleState == kAlive);
    _lifecycleState = kKillStarted;

    // Create "_killCompleteInfo", which we will signal as soon as all of our callbacks have
    // finished running.
    _killCompleteInfo.emplace();

    // Release memory for document buffers as early as possible.
    // This is ok, because once the AsyncResultsMerger has received a kill command, it does not
    // return any further results.
    _clearBuffers(lk);

    _scheduleKillCursors(lk, opCtx);

    // We do a last attempt to process the pending additional transaction participants if executing
    // under the same transaction. Processing additional participants on a different transaction
    // would result in modifying the list of participants of a transaction that has nothing to do
    // with the original one.
    _drainAndLatchAdditionalTransactionParticipants(opCtx, lk);

    // Shut the sub-baton down unconditionally, so no continuation scheduled from here on can run on
    // it. A continuation the sub-baton refuses fails over to the executor.
    _subBaton.shutdown();

    if (!_haveOutstandingBatchRequests(lk)) {
        _lifecycleState = kKillComplete;

        // Signal the future right now, as there's nothing to wait for.
        _killCompleteInfo->signalFutures();
        return _killCompleteInfo->getFuture();
    }

    // Cancel all of our callbacks. Once they all complete, the event will be signaled.
    for (const auto& remote : _remotes) {
        remote->cancelAsyncWork(lk, _executor.get());
    }

    return _killCompleteInfo->getFuture();
}

query_stats::DataBearingNodeMetrics AsyncResultsMerger::takeMetrics() {
    std::lock_guard<std::mutex> lk(_mutex);
    auto metrics = _metrics;
    _metrics = {};
    return metrics;
}

BSONObj AsyncResultsMerger::extractSortKey(const BSONObj& obj, bool compareWholeSortKey) {
    auto key = obj[kSortKeyField];
    tassert(10359101,
            str::stream() << "expecting sort key field '" << kSortKeyField << "' in input",
            key);
    if (compareWholeSortKey) {
        return key.wrap();
    }
    tassert(10359106, "expecting BSON type Array for sort keys", key.type() == BSONType::array);
    return key.embeddedObject();
}

//
// AsyncResultsMerger::RemoteCursorData
//

AsyncResultsMerger::RemoteCursorData::RemoteCursorData(
    AsyncResultsMerger::RemoteCursorData::IdType id,
    HostAndPort hostAndPort,
    NamespaceString cursorNss,
    CursorId establishedCursorId,
    ShardId shardId,
    const ShardTag& tag,
    bool partialResultsReturned,
    unique_function<Shard::OwnerRetryStrategy()> retryStrategyFactoryArg)
    : id(id),
      cursorId(establishedCursorId),
      cursorNss(std::move(cursorNss)),
      shardHostAndPort(std::move(hostAndPort)),
      shardId(std::move(shardId)),
      tag(tag),
      partialResultsReturned(partialResultsReturned),
      retryStrategyFactory(std::move(retryStrategyFactoryArg)),
      retryStrategy(retryStrategyFactory()) {
    // If the 'partialResultsReturned' flag is set, the cursorId must be zero (closed).
    tassert(11103800,
            "expecting partialResultsFlag to be set only for cursorId == 0",
            !(partialResultsReturned && cursorId != 0));
}

const HostAndPort& AsyncResultsMerger::RemoteCursorData::getTargetHost() const {
    return shardHostAndPort;
}

bool AsyncResultsMerger::RemoteCursorData::hasNext() const {
    return !docBuffer.empty();
}

bool AsyncResultsMerger::RemoteCursorData::exhausted() const {
    return cursorId == 0;
}

void AsyncResultsMerger::RemoteCursorData::scheduleKillCursors(WithLock,
                                                               executor::TaskExecutor* executor,
                                                               OperationContext* opCtx) {
    if (!cursorId || exhausted() || isAlreadyDead(status.code())) {
        return;
    }

    BSONObj cmdObj = KillCursorsCommandRequest(cursorNss, {cursorId}).toBSON();
    executor::RemoteCommandRequest request(getTargetHost(),
                                           cursorNss.dbName(),
                                           cmdObj,
                                           rpc::makeEmptyMetadata(),
                                           opCtx,
                                           /*fireAndForget=*/true);

    // The 'RemoteCommandRequest' takes the remaining time from the 'opCtx' parameter. If the cursor
    // was killed due to a maxTimeMs timeout, the remaining time will be 0, and the remote request
    // will not be sent. To avoid this, we remove the timeout for the remote 'killCursor' command.
    request.timeout = executor::RemoteCommandRequest::kNoTimeout;
    request.deadline = executor::RemoteCommandRequest::kNoDeadline;

    LOGV2_DEBUG(8456102,
                2,
                "scheduling killCursors command",
                "remoteHost"_attr = getTargetHost(),
                "shardId"_attr = shardId.toString());

    // Send kill request; discard callback handle, if any, or failure report, if not.
    executor
        ->scheduleRemoteCommand(request,
                                [host = getTargetHost()](auto const& args) {
                                    if (args.response.isOK()) {
                                        LOGV2_DEBUG(8928416,
                                                    2,
                                                    "killCursors succeeded",
                                                    "remoteHost"_attr = host.toString());
                                    } else {
                                        LOGV2_DEBUG(8928417,
                                                    2,
                                                    "killCursors failed",
                                                    "remoteHost"_attr = host.toString(),
                                                    "error"_attr = args.response);
                                    }
                                })
        .getStatus()
        .ignore();
}

void AsyncResultsMerger::RemoteCursorData::cancelAsyncWork(WithLock,
                                                           executor::TaskExecutor* executor) {
    std::visit(OverloadedVisitor{
                   [&](GetMoreInFlight& inFlight) {
                       if (inFlight.cbHandle.isValid()) {
                           executor->cancel(inFlight.cbHandle);
                       }
                   },
                   [&](InBackoff& backoff) {
                       // The timer callback runs early and changes the remote state to 'Idle'.
                       if (backoff.timerCallbackHandle.isValid()) {
                           executor->cancel(backoff.timerCallbackHandle);
                       }
                   },
                   [](Idle&) {
                       // Nothing to cancel.
                   },
               },
               state);
}

void AsyncResultsMerger::RemoteCursorData::cleanUpFailedBatch(Status status,
                                                              bool allowPartialResults) {
    // Unreachable host errors are swallowed if the 'allowPartialResults' option is set. We remove
    // the unreachable host entirely from consideration by marking it as exhausted.
    //
    // The ExchangePassthrough error code is an internal-only error code used specifically to
    // communicate that an error has occurred, but some other thread is responsible for returning
    // the error to the user. In order to avoid polluting the user's error message, we ignore such
    // errors with the expectation that all outstanding cursors will be closed promptly.
    if (allowPartialResults || status == ErrorCodes::ExchangePassthrough) {
        // Clear the results buffer and cursor id, and set 'partialResultsReturned' if appropriate.
        partialResultsReturned = (status != ErrorCodes::ExchangePassthrough);
        docBuffer.clear();
        this->status = Status::OK();
        cursorId = 0;
    } else {
        this->status = std::move(status);
    }
}

//
// AsyncResultsMerger::MergingComparator
//

bool AsyncResultsMerger::MergingComparator::operator()(const RemoteCursorPtr& lhs,
                                                       const RemoteCursorPtr& rhs) const {
    const BSONObj& leftDoc = lhs->docBuffer.front();
    const BSONObj& rightDoc = rhs->docBuffer.front();

    return compareSortKeys(extractSortKey(leftDoc, _compareWholeSortKey),
                           extractSortKey(rightDoc, _compareWholeSortKey),
                           _sort) > 0;
}

bool AsyncResultsMerger::PromisedMinSortKeyComparator::operator()(
    const MinSortKeyRemotePair& lhs, const MinSortKeyRemotePair& rhs) const {
    auto sortKeyComp = compareSortKeys(lhs.first, rhs.first, _sort);

    // First compare by sort keys, and if sort key values compare the same, compare by id value to
    // get a deterministic tie breaker.
    return sortKeyComp < 0 || (sortKeyComp == 0 && lhs.second->id < rhs.second->id);
}

}  // namespace mongo
