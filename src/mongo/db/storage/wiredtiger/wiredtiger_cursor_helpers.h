// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/storage/wiredtiger/wiredtiger_recovery_unit.h"
#include "mongo/util/modules.h"

#include <wiredtiger.h>

namespace mongo {

class OperationContext;
class PseudoRandom;

// Helper functions that wrap around their respective WT_CURSOR data modification calls. These are
// used to change the RecoveryUnit's state when a write has been performed on the snapshot.
int wiredTigerCursorInsert(WiredTigerRecoveryUnit&, WT_CURSOR* cursor);
int wiredTigerCursorModify(WiredTigerRecoveryUnit&,
                           WT_CURSOR* cursor,
                           WT_MODIFY* entries,
                           int nentries);
int wiredTigerCursorUpdate(WiredTigerRecoveryUnit&, WT_CURSOR* cursor);
int wiredTigerCursorRemove(WiredTigerRecoveryUnit&, WT_CURSOR* cursor);

/**
 * Chooses the WT cursor `allowOverwrite` parameter for a write. When the caller's default is
 * non-blind and `providerAllowsBlindWrite` is true (e.g. non-primary oplog application where
 * the primary has already validated the write), samples true with probability
 * gWiredTigerBlindWriteRatio. Otherwise returns `defaultOverwrite` so existing behavior is
 * preserved. Overwrite only makes inserts and updates blind; it does not change removes.
 */
bool chooseBlindWriteOverwrite(bool defaultOverwrite,
                               bool providerAllowsBlindWrite,
                               PseudoRandom& prng);

/**
 * Returns true if a remove should open its cursor with `blind_remove`: wiredTigerBlindRemoveEnabled
 * is true and canUseBlindRemove() holds.
 */
bool chooseBlindRemove(OperationContext* opCtx);

/**
 * Returns true if 'opCtx' may use a `blind_remove` cursor: the node is not in point-in-time
 * restore, the operation does not enforce constraints, and the persistence provider allows blind
 * writes. Follower oplog application is the main such case. Ignores wiredTigerBlindRemoveEnabled,
 * which can be turned off after the cursor is opened.
 */
bool canUseBlindRemove(OperationContext* opCtx);

}  // namespace mongo
