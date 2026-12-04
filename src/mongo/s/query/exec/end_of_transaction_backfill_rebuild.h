// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status_with.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/auth/privilege.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/query/client_cursor/cursor_id.h"
#include "mongo/db/query/client_cursor/cursor_response.h"
#include "mongo/s/query/exec/cluster_cursor_manager.h"
#include "mongo/util/modules.h"
#include "mongo/util/timer.h"

#include <cstdint>
#include <string_view>
#include <vector>

#include <boost/optional.hpp>

namespace [[MONGO_MOD_PUBLIC]] mongo {

class AuthorizationSession;
class GetMoreCommandRequest;
class OperationContext;

/**
 * The outcome of a getMore's transparent end-of-transaction change stream rebuild.
 */
struct EndOfTransactionBackfillRebuildOutcome {
    // The post-batch resume token to report, meaningful only when 'registeredReplacementCursor'
    // is false and the rebuilt stream carried no token of its own.
    BSONObj postBatchResumeToken;

    // Whether the rebuilt stream registered a replacement cursor; false means it closed without
    // a cursor and the logical stream is exhausted.
    bool registeredReplacementCursor = true;

    // Set when a replacement cursor was registered but its oplog re-scan has not yet resumed at
    // the consumer's resume position. The re-scan runs only on the caller's next read of the
    // replacement cursor, so the caller must record the attempt's latency and success once the
    // replacement resumes (delivers an event, or catches up to the end of the oplog with nothing to
    // deliver), or its latency alone if the re-scan fails. A rebuild that closed without a cursor
    // has no re-scan and is recorded before this function returns.
    bool rebuildPendingResume = false;

    // Microseconds elapsed from catching the kickback to returning this outcome. The caller adds
    // the re-scan time and records the total when 'rebuildPendingResume' is set.
    int64_t rebuildElapsedMicros = 0;
};

/**
 * Tracks a getMore's in-flight transparent end-of-transaction rebuild while the replacement
 * cursor's oplog re-scan runs, recording the rebuild's latency and success once the replacement
 * resumes or the attempt fails.
 *
 * The re-scan runs on the next read of the replacement cursor, so the outcome is not known when
 * 'performEndOfTransactionBackfillRebuild' returns. The caller starts tracking when the outcome
 * reports 'rebuildPendingResume' and resolves the attempt on each read of the replacement: a
 * non-error read means the re-scan resumed at the consumer's resume position or caught up to the
 * end of the oplog with nothing to deliver, either of which counts as a success. A read that fails,
 * or a getMore that unwinds first (recorded by the destructor), records the latency without a
 * success.
 *
 * The attempt is held only for the current getMore. A read that returns end-of-stream while the
 * re-scan is still running (the getMore's awaitData deadline expired) resolves the attempt early,
 * so its latency can be short by one getMore's worth of re-scan; the stream itself is unaffected.
 */
class EndOfTransactionBackfillRebuildTracker {
public:
    EndOfTransactionBackfillRebuildTracker() = default;
    ~EndOfTransactionBackfillRebuildTracker();

    EndOfTransactionBackfillRebuildTracker(const EndOfTransactionBackfillRebuildTracker&) = delete;
    EndOfTransactionBackfillRebuildTracker& operator=(
        const EndOfTransactionBackfillRebuildTracker&) = delete;

    /**
     * Starts tracking a rebuild that registered a replacement cursor but whose re-scan has not yet
     * resumed. 'rebuildElapsedMicros' is the time spent in the rebuild itself.
     */
    void startRebuild(int64_t rebuildElapsedMicros);

    /**
     * Records the in-flight rebuild attempt, if any: its latency and, when 'succeeded', the success
     * counter, then clears it. 'succeeded' is false when the re-scan failed or the getMore is
     * unwinding before the replacement resumed. A no-op when no attempt is in flight.
     */
    void resolve(bool succeeded);

private:
    struct PendingRebuild {
        // Time spent in the rebuild itself, before the replacement was registered.
        int64_t rebuildElapsedMicros = 0;
        // Started when the replacement was registered; its elapsed time is the re-scan time.
        Timer rescanTimer;
    };
    boost::optional<PendingRebuild> _pending;
};

/**
 * Checks out the cursor with 'cursorId' from the cursor manager, retrying while it is held by a
 * concurrent 'releaseMemory' command. Returns the pinned cursor, or the error if it cannot be
 * checked out.
 */
StatusWith<ClusterCursorManager::PinnedCursor> checkOutCursorWithRetries(
    OperationContext* opCtx,
    CursorId cursorId,
    AuthorizationSession* authzSession,
    std::string_view commandName);

/**
 * Rebuilds the change stream behind 'pinnedCursor' in place to satisfy an end-of-transaction
 * lookback kickback, preserving the cursor id. On success the replacement cursor is moved into
 * 'pinnedCursor'. If the rebuilt stream closed without a cursor, 'batch' is cleared and the
 * outcome carries the resume token. Throws after removing the rebuild placeholder on failure.
 *
 * The rebuild's oplog re-scan runs lazily, on the caller's next read of the replacement cursor, so
 * a rebuild that registered a replacement reports 'rebuildPendingResume' and does not record its
 * latency or success: the caller records them once the replacement has resumed at the consumer's
 * resume position.
 */
EndOfTransactionBackfillRebuildOutcome performEndOfTransactionBackfillRebuild(
    OperationContext* opCtx,
    const GetMoreCommandRequest& cmd,
    AuthorizationSession* authzSession,
    CursorId cursorId,
    Timestamp backfillFloor,
    const BSONObj& resumeToken,
    StatusWith<ClusterCursorManager::PinnedCursor>& pinnedCursor,
    std::vector<BSONObj>& batch);

/**
 * Rebuilds a change stream that raised the end-of-transaction lookback kickback. Re-runs
 * 'originatingCommand' with the backfill start point at 'backfillFrom' and, when 'resumeToken'
 * is non-empty, 'resumeAfter' set to it, so no delivered event is re-emitted. The rebuilt
 * cursor keeps the client's 'forcedCursorId' and its first batch is empty.
 */
CursorResponse rebuildChangeStreamForBackfill(OperationContext* opCtx,
                                              const BSONObj& originatingCommand,
                                              const PrivilegeVector& privileges,
                                              Timestamp backfillFrom,
                                              const BSONObj& resumeToken,
                                              CursorId forcedCursorId);

/**
 * Interprets the reply of the nested aggregate that 'rebuildChangeStreamForBackfill' runs. When
 * the rebuilt namespace or shard is gone, the reply is an empty, already-closed result with no
 * command status, so it is surfaced as an empty cursor.
 */
CursorResponse parseChangeStreamRebuildResponse(const NamespaceString& nss,
                                                const BSONObj& aggregateResult);

}  // namespace mongo
