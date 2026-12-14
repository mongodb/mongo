// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/db/session/session_txn_record_gen.h"
#include "mongo/util/modules.h"

#include <variant>

namespace [[MONGO_MOD_PUBLIC]] mongo {

/**
 * The session's complete record. Replaces its entry unless the entry is newer. A prepare that is
 * not its transaction's first entry has no startOpTime; the install takes it from the session's
 * entry for the same transaction.
 */
struct SessionRecordReplace {
    SessionTxnRecord record;
};

/**
 * An update to the in-memory session table, derived from the oplog.
 *
 * TODO (SERVER-140833): Add the erase kind, for a delete of a config.transactions row, and the
 * clear kind, for a drop or rename of config.transactions, together with their producers.
 */
using SessionRecordUpdate = std::variant<SessionRecordReplace>;

}  // namespace mongo
