// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/timestamp.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/repl/replica_set_aware_service.h"
#include "mongo/db/service_context.h"
#include "mongo/util/modules.h"
#include "mongo/util/periodic_runner.h"
#include "mongo/util/uuid.h"

#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <boost/optional.hpp>

namespace mongo {

/**
 * Runs on the primary of each shard and periodically removes chunks from the shard catalog that the
 * shard no longer owns and that are no longer reachable by point-in-time queries.
 */
class ChunkReaper : public ReplicaSetAwareServiceShardSvr<ChunkReaper> {
public:
    ChunkReaper() = default;

    /**
     * Obtains the service-wide instance.
     */
    static ChunkReaper* get(ServiceContext* serviceContext);
    static ChunkReaper* get(OperationContext* opCtx);

    void runOnce_forTest(OperationContext* opCtx);

private:
    ChunkReaper(const ChunkReaper&) = delete;
    ChunkReaper& operator=(const ChunkReaper&) = delete;

    /**
     * Runs a round: reaps up to 'chunkReaperBatchSize' chunks, collection by collection, each of
     * them with a ChunkReaperCoordinator.
     */
    void runOnce(OperationContext* opCtx);
    void runOnce(Client* client);

    /**
     * Returns the namespace and UUID of the collections that have chunks to reap as of
     * 'cutTimestamp'.
     */
    std::vector<std::pair<NamespaceString, UUID>> _findCollectionsWithChunksToReap(
        OperationContext* opCtx, Timestamp cutTimestamp);

    /**
     * Reaps up to 'maxChunksToReap' chunks of the given collection with a ChunkReaperCoordinator.
     * Returns the number of reaped chunks, or `CommandNotSupported` if the feature flag got
     * disabled.
     */
    StatusWith<int> _reapCollectionChunks(OperationContext* opCtx,
                                          const NamespaceString& nss,
                                          const UUID& uuid,
                                          Timestamp cutTimestamp,
                                          int maxChunksToReap);

    void _start(OperationContext* opCtx);
    void _stop();

    // ReplicaSetAwareService entry points.
    void onStepUpComplete(OperationContext* opCtx, long long term) final;

    void onShutdown() final;

    void onStepDown() final;

    std::string getServiceName() const final {
        return "ChunkReaper";
    }

    // Unimplemented methods (no-op).
    void onStartup(OperationContext* opCtx) final {}
    void onSetCurrentConfig(OperationContext* opCtx) final {}
    void onConsistentDataAvailable(OperationContext* opCtx,
                                   bool isMajority,
                                   bool isRollback) final {}
    void onStepUpBegin(OperationContext* opCtx, long long term) final {}
    void onRollbackBegin() final {}
    void onBecomeArbiter() final {}

    std::mutex _mutex;
    PeriodicJobAnchor _anchor;
};

}  // namespace mongo
