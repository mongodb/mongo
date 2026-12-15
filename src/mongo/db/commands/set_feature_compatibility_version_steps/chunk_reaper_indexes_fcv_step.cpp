// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/client/index_spec.h"
#include "mongo/db/commands/set_feature_compatibility_version_steps/fcv_step.h"
#include "mongo/db/dbdirectclient.h"
#include "mongo/db/generic_argument_util.h"
#include "mongo/db/global_catalog/index_on_config.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/server_options.h"
#include "mongo/db/sharding_environment/sharding_feature_flags_gen.h"
#include "mongo/logv2/log.h"

#include <string>
#include <vector>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kSharding

namespace mongo {
namespace {

// Doesn't depend on the sharding state, unlike sharding_util::createIndexesOnCollection*, since a
// shard runs setFCV from addShard before it's initialized.
void createIndexes(OperationContext* opCtx,
                   const NamespaceString& nss,
                   const std::vector<IndexSpec_ForCatalog>& specs) {
    std::vector<BSONObj> indexSpecs;
    for (const auto& spec : specs) {
        IndexSpec index;
        index.addKeys(spec.keys);
        index.unique(spec.unique);
        indexSpecs.emplace_back(index.toBSON());
    }

    DBDirectClient client(opCtx);
    client.createIndexes(nss, indexSpecs, defaultMajorityWriteConcern().toBSON());
}

/**
 * Creates the shard catalog indexes that the ChunkReaper needs when upgrading to an FCV that
 * enables it. They are kept on downgrade: they are plain non-unique indexes that older binaries
 * maintain without relying on them, and recreating them on a later upgrade is a no-op.
 *
 * They are built here rather than at step up because the shard catalog may already be populated,
 * and step up can only build indexes on empty collections. Once the FCV enables the ChunkReaper,
 * step up requires them as well (see ensureShardServerIndexes).
 */
class ChunkReaperIndexesFCVStep : public FCVStep {
public:
    static ChunkReaperIndexesFCVStep* get(ServiceContext* serviceContext);

    std::string getStepName() const final {
        return "ChunkReaperIndexesFCVStep";
    }

private:
    // Consistent with ensureShardServerIndexes, this is gated on the --shardsvr command line rather
    // than on the shard identity.
    static bool isShardServer() {
        return serverGlobalParams.clusterRole.has(ClusterRole::ShardServer);
    }

    void upgradeServerMetadata(OperationContext* opCtx,
                               FCV originalVersion,
                               FCV requestedVersion) final {
        if (!isShardServer() ||
            !feature_flags::gChunkReaper.isEnabledOnTargetFCVButDisabledOnOriginalFCV(
                requestedVersion, originalVersion)) {
            return;
        }

        LOGV2(14038700, "Creating the shard catalog indexes for the ChunkReaper");
        createIndexes(opCtx,
                      NamespaceString::kConfigShardCatalogCollectionsNamespace,
                      getChunkReaperShardCatalogCollectionsIndexSpecs());
        createIndexes(opCtx,
                      NamespaceString::kConfigShardCatalogChunksNamespace,
                      getChunkReaperShardCatalogChunksIndexSpecs());
    }
};

const auto decoration = ServiceContext::declareDecoration<ChunkReaperIndexesFCVStep>();
const FCVStepRegistry::Registerer<ChunkReaperIndexesFCVStep> chunkReaperIndexesFCVStepRegisterer(
    "ChunkReaperIndexesFCVStep");

ChunkReaperIndexesFCVStep* ChunkReaperIndexesFCVStep::get(ServiceContext* serviceContext) {
    return &decoration(serviceContext);
}

}  // namespace
}  // namespace mongo
