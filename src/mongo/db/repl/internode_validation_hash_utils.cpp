// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/repl/internode_validation_hash_utils.h"

#include "mongo/db/feature_flag.h"
#include "mongo/db/repl/replication_coordinator.h"
#include "mongo/db/replicated_fast_count/replicated_fast_count_enabled.h"
#include "mongo/db/rss/replicated_storage_service.h"
#include "mongo/db/server_feature_flags_gen.h"
#include "mongo/db/server_options.h"
#include "mongo/db/service_context.h"
#include "mongo/db/shard_role/shard_catalog/clustered_collection_util.h"
#include "mongo/db/storage/storage_engine.h"
#include "mongo/db/topology/cluster_role.h"
#include "mongo/db/version_context.h"

// The //src/third_party/xxhash target is header-only and defines XXH_INLINE_ALL for its consumers,
// so XXH3 is inlined into the hashing functions below.
#include <xxhash.h>

namespace mongo {
namespace repl {

bool isOnFirstStorageCheckpoint(OperationContext* opCtx) {
    auto* replCoord = ReplicationCoordinator::get(opCtx);
    auto* storageEngine = opCtx->getServiceContext()->getStorageEngine();
    if (!replCoord || !storageEngine || !storageEngine->supportsRecoverToStableTimestamp()) {
        return false;
    }
    const auto recoveryTs = replCoord->getRecoveryTimestamp();
    const auto currentCheckpointTs = storageEngine->getLastStableRecoveryTimestamp();
    return recoveryTs && currentCheckpointTs && *currentCheckpointTs <= *recoveryTs;
}

CollectionHash computeDocValidationHash(ConstDataRange doc) {
    // XXH3 is a non-cryptographic hash, so this value is only used to guard against replication
    // bugs and storage corruption.
    return CollectionHash{XXH3_64bits(doc.data(), doc.length())};
}

CollectionHash computeDocValidationHash(const BSONObj& doc) {
    return computeDocValidationHash(ConstDataRange(doc.objdata(), doc.objsize()));
}

CollectionHash computeUpdateValidationHash(const BSONObj& preImage, const BSONObj& postImage) {
    return computeDocValidationHash(preImage) ^ computeDocValidationHash(postImage);
}

namespace {
/**
 * The feature flags are checked in addition to the persistence provider, not as a temporary
 * stand-in for it. They let the validation be exercised on a replica set whose provider does not
 * ask for it, and they are the intended enablement mechanism for storage models that are FCV-gated
 * rather than provider-gated.
 */
bool isPerDocumentFlagEnabled(const VersionContext& vCtx,
                              const ServerGlobalParams::FCVSnapshot& fcvSnapshot) {
    return gFeatureFlagContinuousInternodeValidationPerDocument
        .isEnabledUseLatestFCVWhenUninitialized(vCtx, fcvSnapshot);
}

/**
 * The persistence provider decides whether continuous internode validation is part of the
 * storage model, in which case it is enabled independently of the FCV-gated feature flags.
 */
bool providerUsesContinuousInternodeValidation(OperationContext* opCtx) {
    return rss::ReplicatedStorageService::get(opCtx)
        .getPersistenceProvider()
        .shouldUseContinuousInternodeValidation();
}
}  // namespace

bool isContinuousInternodeValidationPerDocumentEnabled(OperationContext* opCtx) {
    // Validation hashes are carried on oplog entries, so they are only meaningful on a replica set.
    if (MONGO_unlikely(!ReplicationCoordinator::get(opCtx)->getSettings().isReplSet())) {
        return false;
    }

    return providerUsesContinuousInternodeValidation(opCtx) ||
        isPerDocumentFlagEnabled(VersionContext::getDecoration(opCtx),
                                 serverGlobalParams.featureCompatibility.acquireFCVSnapshot());
}

bool isContinuousInternodeValidationPerCollectionEnabled(OperationContext* opCtx) {
    if (MONGO_unlikely(!ReplicationCoordinator::get(opCtx)->getSettings().isReplSet())) {
        return false;
    }

    if (serverGlobalParams.clusterRole.has(ClusterRole::ShardServer)) {
        return false;
    }

    if (repl::disableContinuousInternodeValidationPerCollection.load()) {
        return false;
    }

    return isContinuousInternodeValidationPerDocumentEnabled(opCtx);
}

bool isCollectionHashEligible(const CollectionPtr& coll) {
    // A document's record id has to be reproducible on every node for its hash to be verifiable.
    if (!coll->areRecordIdsReplicated() &&
        !(coll->isClustered() && clustered_util::isClusteredOnId(coll->getClusteredInfo()))) {
        return false;
    }
    return isReplicatedFastCountEligible(coll->ns());
}
}  // namespace repl
}  // namespace mongo
