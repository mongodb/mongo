// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/op_observer/record_ids_group_membership_fcv_op_observer.h"

#include "mongo/bson/bsonelement.h"
#include "mongo/bson/bsontypes.h"
#include "mongo/db/feature_compatibility_version_parser.h"
#include "mongo/db/repl/replication_process.h"
#include "mongo/db/rss/persistence_provider.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/db/server_options.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/version/releases.h"

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kReplication

namespace mongo {

void RecordIdsGroupMembershipFcvOpObserver::_onFcvDocumentWrite(OperationContext* opCtx,
                                                                const BSONObj& doc) {
    auto idElement = doc["_id"];
    if (idElement.type() != BSONType::string ||
        idElement.String() != multiversion::kParameterName) {
        return;
    }

    // Membership is dormant when the persistence provider mandates replicated RecordIds, where
    // rid replication is provider-driven.
    if (rss::ReplicatedStorageService::get(opCtx)
            .getPersistenceProvider()
            .shouldUseReplicatedRecordIds()) {
        return;
    }

    // The transition is read from the document being written, never from the in-memory FCV
    // snapshot, which lags this write (it flips at commit) and may lag further on an applying
    // node. Every transitional write of the downgrade qualifies; the first one is the fence, and
    // the clear is idempotent for the ones that follow it.
    const auto newVersion = uassertStatusOK(FeatureCompatibilityVersionParser::parse(doc));
    if (!ServerGlobalParams::FCVSnapshot::isUpgradingOrDowngrading(newVersion)) {
        return;
    }
    const auto transition = multiversion::getTransitionFCVInfo(newVersion);
    if (transition.to > transition.from ||
        !gFeatureFlagRecordIdsReplicated.isDisabledOnTargetFCVButEnabledOnOriginalFCV(
            transition.to, transition.from)) {
        return;
    }

    auto* replicationProcess = repl::ReplicationProcess::get(opCtx->getServiceContext());
    if (!replicationProcess) {
        return;
    }
    auto* consistencyMarkers = replicationProcess->getConsistencyMarkers();
    // Read the membership before the clear dissolves it, and log only when the node was holding
    // a group: the fence is a no-op on groupless nodes.
    const auto heldMembership = consistencyMarkers->getEffectiveRecordIdsGroupId(opCtx);
    consistencyMarkers->clearRecordIdsGroupId(
        opCtx, repl::ReplicationConsistencyMarkers::RecordIdsGroupIdClearMode::kFenced);
    if (heldMembership) {
        LOGV2(13822300,
              "Cleared Replicated RecordIds group membership at featureCompatibilityVersion "
              "downgrade",
              "groupId"_attr = heldMembership->groupId,
              "foundingOpTime"_attr = heldMembership->foundingOpTime,
              "fromVersion"_attr = multiversion::toString(transition.from),
              "toVersion"_attr = multiversion::toString(transition.to));
    }
}

void RecordIdsGroupMembershipFcvOpObserver::onInserts(
    OperationContext* opCtx,
    const CollectionPtr& coll,
    std::vector<InsertStatement>::const_iterator first,
    std::vector<InsertStatement>::const_iterator last,
    const std::vector<RecordId>& recordIds,
    const std::vector<bool>& fromMigrate,
    bool defaultFromMigrate,
    OpStateAccumulator* opAccumulator) {
    if (!coll->ns().isServerConfigurationCollection()) {
        return;
    }
    // The FCV document is a singleton written by upsert; an insert of it is the first write on a
    // node that had no document.
    for (auto it = first; it != last; ++it) {
        _onFcvDocumentWrite(opCtx, it->doc);
    }
}

void RecordIdsGroupMembershipFcvOpObserver::onUpdate(OperationContext* opCtx,
                                                     const OplogUpdateEntryArgs& args,
                                                     OpStateAccumulator* opAccumulator) {
    if (args.updateArgs->update.isEmpty() || !args.coll->ns().isServerConfigurationCollection()) {
        return;
    }
    _onFcvDocumentWrite(opCtx, args.updateArgs->updatedDoc);
}

}  // namespace mongo
