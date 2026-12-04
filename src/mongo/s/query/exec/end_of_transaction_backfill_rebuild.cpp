// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/s/query/exec/end_of_transaction_backfill_rebuild.h"

#include "mongo/base/error_codes.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/auth/authorization_session.h"
#include "mongo/db/auth/privilege.h"
#include "mongo/db/change_stream_metrics_util.h"
#include "mongo/db/cursor_in_use_info.h"
#include "mongo/db/pipeline/aggregation_request_helper.h"
#include "mongo/db/pipeline/change_stream_helpers.h"
#include "mongo/db/pipeline/end_of_transaction_rebuild_state.h"
#include "mongo/db/query/await_data_state.h"
#include "mongo/db/query/getmore_command_gen.h"
#include "mongo/db/query/query_knob_descriptors_execution.h"
#include "mongo/db/sharding_environment/grid.h"
#include "mongo/logv2/log.h"
#include "mongo/s/query/exec/cluster_client_cursor_impl.h"
#include "mongo/s/query/exec/cluster_cursor_manager.h"
#include "mongo/s/query/planner/cluster_aggregate.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/scopeguard.h"
#include "mongo/util/str.h"
#include "mongo/util/time_support.h"
#include "mongo/util/timer.h"

#include <string_view>
#include <utility>
#include <vector>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kQuery

namespace mongo {

using namespace std::literals::string_view_literals;

namespace {

// Forces a getMore's end-of-transaction backfill rebuild to fail. An optional 'errorCode' field
// overrides the default error; an optional 'phase' field ("beforeRebuild", the default, or
// "afterRegister") selects whether the failure is injected before the nested rebuild runs or after
// it registered the replacement cursor but before that cursor is pinned.
MONGO_FAIL_POINT_DEFINE(failEndOfTransactionBackfillRebuild);

// Pauses a getMore after the rebuild registered the replacement cursor but before pinning it, so
// another operation can touch the replacement mid-rebuild.
MONGO_FAIL_POINT_DEFINE(hangAfterEndOfTransactionBackfillRebuildRegister);

// Forces the nested rebuild to return an empty, already-closed result, as when the rebuilt
// namespace or shard is gone.
MONGO_FAIL_POINT_DEFINE(failEndOfTransactionBackfillRebuildEmptyResult);

// Forces the oplog re-scan that a getMore's transparent end-of-transaction rebuild performs on its
// replacement cursor to fail, so the deferred recording of a rebuild whose re-scan fails can be
// tested.
MONGO_FAIL_POINT_DEFINE(failEndOfTransactionBackfillRebuildResume);

// Pauses a getMore after the rebuilt stream's replacement cursor is pinned but before the caller's
// next read performs its oplog re-scan, for the configured number of 'seconds'. A short awaitData
// deadline then expires during the re-scan, so the read returns an empty batch and the re-scan
// resumes on a later getMore.
MONGO_FAIL_POINT_DEFINE(delayEndOfTransactionBackfillRescan);

/**
 * Throws when the 'failEndOfTransactionBackfillRebuild' fail point is configured for 'phase'. An
 * absent 'phase' field means "beforeRebuild"; the optional 'errorCode' field overrides the default
 * error. Call only while the fail point is active.
 */
void failEndOfTransactionBackfillRebuildAtPhase(const BSONObj& data, std::string_view phase) {
    const std::string configuredPhase =
        data.hasField("phase") ? data["phase"].String() : "beforeRebuild";
    if (configuredPhase != phase) {
        return;
    }
    auto errorCode =
        data["errorCode"] ? data["errorCode"].safeNumberLong() : ErrorCodes::ChangeStreamFatalError;
    uasserted(errorCode, "Hit the 'failEndOfTransactionBackfillRebuild' fail point");
}

}  // namespace

StatusWith<ClusterCursorManager::PinnedCursor> checkOutCursorWithRetries(
    OperationContext* opCtx,
    CursorId cursorId,
    AuthorizationSession* authzSession,
    std::string_view commandName) {
    auto cursorManager = Grid::get(opCtx)->getCursorManager();
    AuthzCheckFn authChecker = [&authzSession](AuthzCheckFnInputType userName) -> Status {
        return authzSession->isCoauthorizedWith(userName)
            ? Status::OK()
            : Status(ErrorCodes::Unauthorized, "User not authorized to access cursor");
    };

    Backoff retryBackoff{Seconds(1), Milliseconds::max()};

    const size_t maxAttempts = internalQueryGetMoreMaxCursorPinRetryAttempts.loadRelaxed();
    for (size_t attempt = 1; attempt <= maxAttempts; ++attempt) {
        auto statusWithCursorPin =
            cursorManager->checkOutCursor(cursorId,
                                          opCtx,
                                          authChecker,
                                          ClusterCursorManager::AuthCheck::kCheckSession,
                                          commandName);
        auto status = statusWithCursorPin.getStatus();
        if (status.isOK()) {
            return statusWithCursorPin;
        }
        // We only return CursorInUse errors if the command that is holding the cursor is
        // "releaseMemory".
        if (attempt == maxAttempts || status.code() != ErrorCodes::CursorInUse) {
            return statusWithCursorPin;
        }
        auto extraInfo = status.extraInfo<CursorInUseInfo>();
        if (extraInfo == nullptr || extraInfo->commandName() != "releaseMemory") {
            return statusWithCursorPin;
        }
        Milliseconds sleepDuration = retryBackoff.nextSleep();
        LOGV2_DEBUG(10546601,
                    3,
                    "getMore failed to pin cursor, because it is held by releaseMemory "
                    "command. Will retry after sleep.",
                    "sleepDuration"_attr = sleepDuration,
                    "attempt"_attr = attempt);
        opCtx->sleepFor(sleepDuration);
    }
    MONGO_UNREACHABLE_TASSERT(10546600);
}

EndOfTransactionBackfillRebuildTracker::~EndOfTransactionBackfillRebuildTracker() {
    resolve(/*succeeded=*/false);
}

void EndOfTransactionBackfillRebuildTracker::startRebuild(int64_t rebuildElapsedMicros) {
    tassert(14036400, "an end-of-transaction rebuild attempt is already in flight", !_pending);
    _pending = PendingRebuild{rebuildElapsedMicros, Timer{}};

    // Force the re-scan to fail, to exercise recording a rebuild whose re-scan fails.
    if (MONGO_unlikely(failEndOfTransactionBackfillRebuildResume.shouldFail())) {
        uasserted(ErrorCodes::ChangeStreamFatalError,
                  "Hit the 'failEndOfTransactionBackfillRebuildResume' fail point");
    }
}

void EndOfTransactionBackfillRebuildTracker::resolve(bool succeeded) {
    if (!_pending) {
        return;
    }
    change_stream::recordEndOfTransactionRebuildLatency(_pending->rebuildElapsedMicros +
                                                        _pending->rescanTimer.micros());
    if (succeeded) {
        change_stream::recordEndOfTransactionRebuildSucceeded();
    }
    _pending.reset();
}

EndOfTransactionBackfillRebuildOutcome performEndOfTransactionBackfillRebuild(
    OperationContext* opCtx,
    const GetMoreCommandRequest& cmd,
    AuthorizationSession* authzSession,
    CursorId cursorId,
    Timestamp backfillFloor,
    const BSONObj& resumeToken,
    StatusWith<ClusterCursorManager::PinnedCursor>& pinnedCursor,
    std::vector<BSONObj>& batch) {
    // Tracks the current cursor: the old one now, the replacement once the rebuild pins it.
    auto& cursor = pinnedCursor.getValue();

    const int rebuildsSoFar = cursor->getChangeStreamState().rebuildCount;

    // Bound kickback-driven rebuilds over the stream's lifetime; once exhausted, fail rather
    // than loop.
    const int maxRebuilds =
        QueryKnobConfiguration::get(opCtx).getChangeStreamEndOfTransactionMaxRebuilds();
    if (rebuildsSoFar >= maxRebuilds) {
        change_stream::recordEndOfTransactionRebuildFailed();
    }
    uassert(ErrorCodes::ChangeStreamFatalError,
            str::stream() << "The change stream exceeded the maximum number of end-of-transaction "
                             "backfill rebuilds ('changeStreamEndOfTransactionMaxRebuilds' = "
                          << maxRebuilds << ")",
            rebuildsSoFar < maxRebuilds);

    // Measures the rebuild from catching the lookback kickback (this getMore is already past the
    // catch when it calls here) to the rebuilt stream resuming at the consumer's resume position.
    // Recorded for every attempt that gets past the rebuild cap, successful or not.
    Timer rebuildTimer;

    // Capture what the rebuild needs before the old cursor is deregistered. Use the unredacted
    // command, since the diagnostic copy may have had its pipeline stripped and cannot be re-run.
    const BSONObj originatingCommand = cursor->getChangeStreamState().originatingCommand;
    const PrivilegeVector privileges = cursor->getOriginatingPrivileges();

    // The batch is discarded and re-fetched below, so drop its delivered-document accounting
    // first to avoid double counting.
    cursor->discardInProgressBatchMetrics();

    // Move the old cursor's metrics onto the replacement so the rebuild does not reset the
    // stream's accounting to zero.
    auto lifetimeMetrics = cursor->takeLifetimeMetrics();

    // Keep the cursor id registered across the rebuild: detaching leaves a placeholder marked
    // in-use by this getMore, so a concurrent killCursors or getMore sees it as in-use rather
    // than CursorNotFound, and a kill arriving during the rebuild is not lost.
    cursor.detachCursorKeepingEntry();

    // Set once the replacement cursor is pinned and the moved accounting folded into it; it then
    // records the stream's accounting on close, so the failure path must not. If it is never
    // adopted, the failure path records the accounting instead.
    bool replacementAdopted = false;

    EndOfTransactionBackfillRebuildOutcome outcome;

    // A rebuild that closed cleanly has no replacement to re-scan, so its latency and success are
    // recorded here. A rebuild that registered a replacement is not recorded until the caller has
    // read the replacement to the consumer's resume position, so that the latency includes the
    // oplog re-scan; see 'EndOfTransactionBackfillRebuildOutcome::rebuildPendingResume'. The
    // latency is sampled on scope exit for every attempt that got past the cap, whether it
    // succeeded or failed partway; only a success bumps the success counter.
    bool rebuildSucceeded = false;
    bool deferRebuildOutcome = false;
    ScopeGuard recordRebuildOutcome([&] {
        if (deferRebuildOutcome) {
            return;
        }
        change_stream::recordEndOfTransactionRebuildLatency(rebuildTimer.micros());
        if (rebuildSucceeded) {
            change_stream::recordEndOfTransactionRebuildSucceeded();
        }
    });

    // Clean up after a failed rebuild: remove the placeholder it left registered and, when no
    // replacement adopted the moved accounting, record that accounting directly so the stream's
    // lifespan and read counters are not lost. An adopted replacement records the lifespan itself,
    // so recording here would add a second, shortened sample.
    auto cleanUpFailedRebuild = [&] {
        Grid::get(opCtx)->getCursorManager()->removeDetachedPlaceholder(opCtx, cursorId);
        if (!replacementAdopted) {
            ClusterClientCursorImpl::recordOrphanedLifetimeMetrics(opCtx, lifetimeMetrics);
        }
    };

    // If the rebuild leaves no adopted replacement, record the metrics moved off the old cursor
    // so the stream's lifespan and read counters are not lost.
    try {
        // Force the rebuild to fail before the nested rebuild runs, so the failure-path accounting
        // can be tested.
        failEndOfTransactionBackfillRebuild.execute([](const BSONObj& data) {
            failEndOfTransactionBackfillRebuildAtPhase(data, "beforeRebuild");
        });

        // Seed the nested rebuild's budget with this stream's lifetime count plus this rebuild,
        // so the nested aggregate continues the shared budget.
        change_stream::kEndOfTransactionRebuildState(opCtx).rebuildCount = rebuildsSoFar + 1;

        auto rebuilt = rebuildChangeStreamForBackfill(
            opCtx, originatingCommand, privileges, backfillFloor, resumeToken, cursorId);

        // If the rebuilt stream closed without a cursor there is nothing to pin: remove the
        // placeholder and close the logical stream, rather than pin an unregistered id and
        // surface a spurious CursorNotFound.
        if (rebuilt.getCursorId() == 0) {
            ClusterClientCursorImpl::recordOrphanedLifetimeMetrics(opCtx, lifetimeMetrics);
            Grid::get(opCtx)->getCursorManager()->removeDetachedPlaceholder(opCtx, cursorId);

            // An empty, already-closed rebuild carries no post-batch resume token; fall back to
            // the token last handed to the consumer so the stream ends cleanly.
            outcome.postBatchResumeToken = rebuilt.getPostBatchResumeToken().value_or(resumeToken);
            outcome.registeredReplacementCursor = false;

            // The replacement was to re-fetch this batch's events from the consumer's resume
            // position but closed without doing so; returning the batch would hand the consumer
            // events after the reported resume token, causing duplicates. Drop it.
            batch.clear();
            rebuildSucceeded = true;
            return outcome;
        }

        // The rebuilt cursor is registered under the same id; pin it and continue reading.

        // Pause after the rebuild registered its replacement cursor but before this getMore pins
        // it, so another operation can touch the replacement while the rebuild is in flight.
        if (MONGO_unlikely(hangAfterEndOfTransactionBackfillRebuildRegister.shouldFail())) {
            hangAfterEndOfTransactionBackfillRebuildRegister.pauseWhileSet();
        }

        // Fail after the rebuild succeeded, to exercise the failure path with a live replacement
        // cursor.
        failEndOfTransactionBackfillRebuild.execute([](const BSONObj& data) {
            failEndOfTransactionBackfillRebuildAtPhase(data, "afterRegister");
        });

        pinnedCursor = checkOutCursorWithRetries(
            opCtx, cursorId, authzSession, GetMoreCommandRequest::kCommandParameterFieldName);
        uassertStatusOK(pinnedCursor.getStatus());

        // Fold the moved accounting into the replacement as soon as it is pinned, so the stream
        // records a single lifespan; from here on the failure path must not record it.
        cursor->addLifetimeMetrics(lifetimeMetrics);
        replacementAdopted = true;

        // Honor a killCursors that arrived during the rebuild by killing the rebuilt cursor.
        if (opCtx->isKillPending()) {
            cursor.returnCursor(ClusterCursorManager::CursorState::Exhausted);
            uasserted(ErrorCodes::CursorKilled, "cursor was killed while being rebuilt");
        }
    } catch (DBException& ex) {
        cleanUpFailedRebuild();
        // Mark the failure as having happened during a rebuild attempt, then rethrow it so the
        // caller still sees the original code and error, augmented with this context.
        ex.addContext("During an end-of-transaction change stream backfill rebuild");
        throw;
    } catch (...) {
        // A non-DBException cannot carry context, so only clean up before rethrowing it.
        cleanUpFailedRebuild();
        throw;
    }

    // Carry the stream's lifetime rebuild count forward: the nested rebuild seeds the replacement
    // from the decoration and advances it, so read it back rather than assuming exactly one.
    cursor->getChangeStreamState().rebuildCount =
        change_stream::kEndOfTransactionRebuildState(opCtx).rebuildCount;

    // The replacement was pinned by the nested aggregate, bypassing
    // setUpOperationContextStateForGetMore, so its results merger has no await-data timeout.
    // Re-apply the client's timeout so this fetch waits as asked and the outbound shard getMores
    // carry the matching 'maxTimeMS'; the opCtx-level 'waitForInsertsDeadline' still bounds it.
    if (cursor->isTailableAndAwaitData()) {
        tassert(
            13878208,
            "Cursor type does not support maxTimeMS on getMore",
            cursor->setAwaitDataTimeout(Milliseconds{cmd.getMaxTimeMS().value_or(1000)}).isOK());
        // The rebuild discarded the batch, so restore the await-data wait flag that a result in it
        // may have cleared; otherwise the merger returns an empty batch without waiting.
        awaitDataState(opCtx).shouldWaitForInserts = true;
    }

    // Test-only: delay the caller's next read, which performs the replacement's oplog re-scan, so a
    // short awaitData deadline can expire during the re-scan.
    delayEndOfTransactionBackfillRescan.execute(
        [](const BSONObj& data) { sleepmillis(data["seconds"].safeNumberLong() * 1000); });

    // The replacement's oplog re-scan has not run yet: it happens on the caller's next read of the
    // replacement cursor. Hand the attempt off so the caller records its latency and success once
    // the replacement has resumed at the consumer's resume position, rather than recording them
    // here, before the re-scan. A replacement that fails that re-scan must not be a success.
    outcome.rebuildPendingResume = true;
    outcome.rebuildElapsedMicros = rebuildTimer.micros();
    deferRebuildOutcome = true;
    return outcome;
}

CursorResponse rebuildChangeStreamForBackfill(OperationContext* opCtx,
                                              const BSONObj& originatingCommand,
                                              const PrivilegeVector& privileges,
                                              Timestamp backfillFrom,
                                              const BSONObj& resumeToken,
                                              CursorId forcedCursorId) {
    auto request = aggregation_request_helper::parseFromBSON(
        originatingCommand, boost::none, boost::none, SerializationContext::stateDefault());

    // Authorize the internal-only 'backfillingStartAtOperationTime' field added below for this
    // rebuild; the decoration is scoped to this getMore, so consumer input is still rejected.
    auto& rebuildState = change_stream::kEndOfTransactionRebuildState(opCtx);
    // Restore these on every exit path so the nested rebuild cannot leave the decoration set for
    // the rest of the getMore. 'rebuildCount' is untouched: the caller sets and reads it back.
    const bool previousRebuildInProgress = rebuildState.rebuildInProgress;
    const bool previousRebuildInGetMore = rebuildState.rebuildInGetMore;
    const BSONObj previousOriginatingCommand = rebuildState.originatingCommand;
    ScopeGuard restoreRebuildState([&rebuildState,
                                    previousRebuildInProgress,
                                    previousRebuildInGetMore,
                                    previousOriginatingCommand] {
        rebuildState.rebuildInProgress = previousRebuildInProgress;
        rebuildState.rebuildInGetMore = previousRebuildInGetMore;
        rebuildState.originatingCommand = previousOriginatingCommand;
    });

    rebuildState.rebuildInProgress = true;
    // The nested aggregate must not record query stats; the enclosing getMore records them once.
    rebuildState.rebuildInGetMore = true;
    // The getMore's op description is the getMore document, so record the original aggregate
    // command for the replacement cursor's originating command.
    rebuildState.originatingCommand = originatingCommand;

    // Rebuild from 'backfillFrom' while suppressing events before the client's current resume
    // position, so nothing already delivered is re-emitted. Unlike the aggregate-path retry, a
    // getMore rebuild always has the resume token and never re-resolves a later "now".
    change_stream::setBackfillingStartOnChangeStreamStage(request, backfillFrom, resumeToken);

    // The rebuilt stream is read via getMore, so request an empty initial batch.
    auto cursor = request.getCursor();
    cursor.setBatchSize(0);
    request.setCursor(cursor);

    // Preserve the cursor id the client already knows.
    setForcedCursorId(opCtx, forcedCursorId);
    // Clear the override on every exit path so a stale one cannot be picked up by a later
    // registration on the same operation context.
    ScopeGuard clearForcedCursorIdGuard([opCtx] { clearForcedCursorId(opCtx); });

    BSONObjBuilder result;
    uassertStatusOK(ClusterAggregate::runAggregate(
        opCtx,
        ClusterAggregate::Namespaces{request.getNamespace(), request.getNamespace()},
        request,
        privileges,
        boost::none,
        &result,
        "rebuildChangeStreamForBackfill"sv));

    // Force an empty, already-closed result, as when the rebuilt namespace or shard is gone.
    if (MONGO_unlikely(failEndOfTransactionBackfillRebuildEmptyResult.shouldFail())) {
        result.resetToEmpty();
        appendCursorResponseObject(0LL, request.getNamespace(), BSONArray(), boost::none, &result);
    }

    return parseChangeStreamRebuildResponse(request.getNamespace(), result.obj());
}

CursorResponse parseChangeStreamRebuildResponse(const NamespaceString& nss,
                                                const BSONObj& aggregateResult) {
    // When the rebuilt namespace or shard is gone, the nested aggregate returns an empty,
    // already-closed cursor with no command status; surface it as an empty cursor.
    if (!aggregateResult.hasField("ok")) {
        return CursorResponse(nss, CursorId(0), std::vector<BSONObj>{});
    }
    return uassertStatusOK(CursorResponse::parseFromBSON(aggregateResult, nullptr, nss.tenantId()));
}

}  // namespace mongo
