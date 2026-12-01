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

#include <string_view>
#include <vector>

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
