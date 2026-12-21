// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonobj.h"
#include "mongo/db/op_observer/op_observer.h"
#include "mongo/db/op_observer/op_observer_noop.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/shard_role/shard_catalog/collection.h"
#include "mongo/util/modules.h"

#include <vector>

namespace [[MONGO_MOD_PUBLIC]] mongo {

/**
 * OpObserver for this node's Replicated RecordIds group membership.
 *
 * Observes writes to the FCV document under admin.system.version. When the write moves the FCV
 * into a downgrade that crosses below the version at which featureFlagRecordIdsReplicated is
 * enabled, it clears this node's membership, on the primary running setFCV and on every node
 * applying the entry alike, inside the write's WriteUnitOfWork. The clear therefore commits
 * atomically with the fencing entry, at the fencing entry's timestamp, and is reverted together
 * with it by rollback.
 *
 * The downgrade's first transitional write is the fence. setFCV's Global S barrier between that
 * write and the downgrade's final write drains every write that started before the fence, which is
 * what lets emission follow the FCV document rather than membership.
 *
 * Must be registered after OpObserverImpl, which logs the entry and thereby timestamps the
 * WriteUnitOfWork on the primary; the clear derives its shape from that timestamp.
 */
class RecordIdsGroupMembershipFcvOpObserver final : public OpObserverNoop {
    RecordIdsGroupMembershipFcvOpObserver(const RecordIdsGroupMembershipFcvOpObserver&) = delete;
    RecordIdsGroupMembershipFcvOpObserver& operator=(const RecordIdsGroupMembershipFcvOpObserver&) =
        delete;

public:
    RecordIdsGroupMembershipFcvOpObserver() = default;
    ~RecordIdsGroupMembershipFcvOpObserver() override = default;

    NamespaceFilters getNamespaceFilters() const final {
        return {NamespaceFilter::kSystem, NamespaceFilter::kSystem};
    }

    void onInserts(OperationContext* opCtx,
                   const CollectionPtr& coll,
                   std::vector<InsertStatement>::const_iterator first,
                   std::vector<InsertStatement>::const_iterator last,
                   const std::vector<RecordId>& recordIds,
                   const std::vector<bool>& fromMigrate,
                   bool defaultFromMigrate,
                   OpStateAccumulator* opAccumulator = nullptr) final;

    void onUpdate(OperationContext* opCtx,
                  const OplogUpdateEntryArgs& args,
                  OpStateAccumulator* opAccumulator = nullptr) final;

private:
    /**
     * Clears membership if 'doc' is the FCV document and the write moves the FCV into a downgrade
     * below the feature's gate. Shared by the insert and update paths, since the FCV document is
     * written through an upsert.
     */
    static void _onFcvDocumentWrite(OperationContext* opCtx, const BSONObj& doc);
};

}  // namespace mongo
