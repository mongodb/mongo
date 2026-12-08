// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/repl/new_primary_noop.h"

#include "mongo/db/namespace_string.h"
#include "mongo/db/op_observer/op_observer.h"
#include "mongo/db/repl/oplog.h"
#include "mongo/db/repl/oplog_entry.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/db/server_options.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/lock_manager/exception_util.h"
#include "mongo/db/shard_role/shard_catalog/catalog_raii.h"
#include "mongo/db/storage/exceptions.h"
#include "mongo/db/storage/write_unit_of_work.h"
#include "mongo/db/version_context.h"
#include "mongo/logv2/log.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/uuid.h"

#include <utility>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kReplication

namespace mongo {
namespace repl {

// Throws a WriteConflictException after the minted groupId document is inserted, but before the
// step-up no-op's WriteUnitOfWork commits.
MONGO_FAIL_POINT_DEFINE(throwWriteConflictAfterMintingRecordIdsGroupId);

BSONObj makeNewPrimaryNoopObject(const boost::optional<RecordIdsGroupMembership>& groupToAnnounce) {
    NewPrimaryNoopObject o{std::string{kNewPrimaryMsg}};
    if (groupToAnnounce) {
        o.setRecordIdsGroup(
            NewPrimaryRecordIdsGroup{groupToAnnounce->groupId, groupToAnnounce->foundingOpTime});
    }
    return o.toBSON();
}

void writeNewPrimaryNoopAndPossiblyMintGroupId(OperationContext* opCtx,
                                               ReplicationConsistencyMarkers* consistencyMarkers) {
    // A persistence provider that mandates replicated RecordIds must never mint or announce a
    // groupId: its membership is a fixed sentinel, and it never stores the marker (see
    // ReplicationConsistencyMarkers::initInternalCollections).
    const bool providerMandatesRids = rss::ReplicatedStorageService::get(opCtx)
                                          .getPersistenceProvider()
                                          .shouldUseReplicatedRecordIds();

    // A groupless primary mints if the feature is enabled and we don't already have a group. A
    // primary that holds a groupId always re-announces it. An uninitialized FCV is treated as
    // last-LTS.
    //
    // Since the provider and flag are fixed for the process lifetime, and FCV cannot change
    // because this node cannot yet accept the setFCV write, it's safe to decide whether we should
    // mint from outside the step-up no-op's WriteUnitOfWork.
    boost::optional<RecordIdsGroupMembership> heldGroup;
    if (!providerMandatesRids) {
        heldGroup = consistencyMarkers->getEffectiveRecordIdsGroupId(opCtx);
    }
    const bool mint = !providerMandatesRids && !heldGroup &&
        gFeatureFlagRecordIdsReplicated.isEnabledUseLastLTSFCVWhenUninitialized(
            VersionContext::getDecoration(opCtx),
            serverGlobalParams.featureCompatibility.acquireFCVSnapshot());

    OpTime noopOpTime;
    writeConflictRetry(
        opCtx, "logging transition to primary to oplog", NamespaceString::kRsOplogNamespace, [&] {
            AutoGetOplogFastPath oplogWrite(opCtx, OplogAccessMode::kWrite);
            WriteUnitOfWork wuow(opCtx);

            // Reserve the no-op's slot up front so that a minted groupId's foundingOpTime is the
            // no-op's own OpTime. The groupId is generated inside the retry loop: a write conflict
            // aborts the whole mint, so re-minting on retry is fine.
            const OplogSlot slot = getNextOpTime(opCtx);
            if (mint) {
                heldGroup = RecordIdsGroupMembership{UUID::gen(), slot};
            }

            opCtx->getServiceContext()->getOpObserver()->onInternalOpMessage(
                opCtx,
                {},
                boost::none,
                makeNewPrimaryNoopObject(heldGroup),
                boost::none,
                boost::none,
                boost::none,
                boost::none,
                slot);

            // The groupId document insert commits at this WriteUnitOfWork's commit timestamp,
            // which the oplog insert above sets to the no-op's OpTime, so the mint is timestamped
            // and atomic with its fencing entry.
            if (mint) {
                consistencyMarkers->setRecordIdsGroupId(
                    opCtx, heldGroup->groupId, heldGroup->foundingOpTime);
                if (MONGO_unlikely(throwWriteConflictAfterMintingRecordIdsGroupId.shouldFail())) {
                    throwWriteConflictException("throwWriteConflictAfterMintingRecordIdsGroupId");
                }
            }

            wuow.commit();
            noopOpTime = slot;
        });

    if (mint) {
        LOGV2(13810601,
              "Minted a Replicated RecordIds groupId at step-up",
              "groupId"_attr = heldGroup->groupId,
              "foundingOpTime"_attr = heldGroup->foundingOpTime);
    } else if (heldGroup) {
        LOGV2(13810602,
              "Re-announced the held Replicated RecordIds groupId at step-up",
              "groupId"_attr = heldGroup->groupId,
              "foundingOpTime"_attr = heldGroup->foundingOpTime,
              "newPrimaryNoopOpTime"_attr = noopOpTime);
    }
}

}  // namespace repl
}  // namespace mongo
