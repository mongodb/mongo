// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonobj.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/repl/optime.h"
#include "mongo/db/repl/replication_consistency_markers.h"
#include "mongo/util/modules.h"

#include <boost/optional/optional.hpp>

namespace mongo {
namespace [[MONGO_MOD_PARENT_PRIVATE]] repl {

/**
 * Returns the 'o' object of the new-primary no-op: {msg: "new primary"}, plus the announced
 * Replicated RecordIds group's groupId and foundingOpTime when 'groupToAnnounce' is set. Parsed
 * back by DurableOplogEntry::getNewPrimaryRecordIdsGroup().
 */
BSONObj makeNewPrimaryNoopObject(const boost::optional<RecordIdsGroupMembership>& groupToAnnounce);

/**
 * Writes the new-primary no-op that marks this node's transition to primary.
 *
 * Unless the persistence provider mandates replicated RecordIds, in which case nothing is ever
 * minted or announced, the no-op announces this primary's Replicated RecordIds group membership:
 *  - A primary that already holds a groupId re-announces it and writes nothing else.
 *  - A groupless primary with featureFlagRecordIdsReplicated enabled at the latest FCV mints a new
 *    groupId, with the no-op's own OpTime as its foundingOpTime, and persists it in the same
 *    WriteUnitOfWork as the no-op, so that the mint commits atomically at the no-op's timestamp.
 *  - Any other groupless primary's no-op carries no group fields.
 *
 * Minting relies on the groupId collection, which replication startup creates when the feature
 * flag is enabled (see ReplicationConsistencyMarkers::initInternalCollections).
 */
void writeNewPrimaryNoopAndPossiblyMintGroupId(OperationContext* opCtx,
                                               ReplicationConsistencyMarkers* consistencyMarkers);

}  // namespace repl
}  // namespace mongo
