// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/bson/bsonobj.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/global_catalog/ddl/chunk_operation_sharding_coordinator.h"
#include "mongo/db/global_catalog/ddl/chunk_reaper_coordinator_document_gen.h"
#include "mongo/db/s/active_migrations_registry.h"
#include "mongo/db/sharding_environment/shard_id.h"
#include "mongo/platform/atomic.h"
#include "mongo/util/modules.h"

#include <boost/optional.hpp>

namespace mongo {

/**
 * Reaps the chunks of a single collection: in one local transaction, deletes from the shard catalog
 * up to 'maxChunksToReap' chunks of the collection that this shard no longer owns and that are no
 * longer reachable by point-in-time queries, and raises the history floor of the collection
 * accordingly.
 *
 * Like the other chunk operations, the coordinator registers itself in the ActiveMigrationsRegistry
 * for its namespace and checks that chunk operations are allowed on it, so it serializes with the
 * other chunk operations and with setAllowChunkOperations. The commit is a local transaction, so
 * the coordinator doesn't take the recoverable critical section, and it can always be abandoned.
 * For the same reason its state document is never persisted: a coordinator interrupted by a
 * failover is not recovered, the next ChunkReaper round on the new primary just starts over.
 */
class ChunkReaperCoordinator final
    : public ChunkOperationShardingCoordinator<ChunkReaperCoordinatorDocument> {
public:
    ChunkReaperCoordinator(ShardingCoordinatorService* service, const BSONObj& initialStateDoc);

    /**
     * Returns the filter that matches the chunks that can be reaped as of 'cutTimestamp', across
     * all collections.
     */
    static BSONObj makeReapableChunksFilter(const ShardId& shardId, Timestamp cutTimestamp);

    void checkIfOptionsConflict(const BSONObj& doc) const final;

    /**
     * The reaper only modifies the shard catalog, never user data.
     */
    bool canAlwaysStartWhenUserWritesAreDisabled() const final {
        return true;
    }

    /**
     * Number of chunks reaped by this coordinator. Only meaningful once it completed successfully.
     */
    int getNumReapedChunks() const {
        return _numReapedChunks.load();
    }

protected:
    bool isInCriticalSection(Phase phase) const override {
        return false;
    }

    ChunkOperationsStatistics::ChunkOperationType chunkOperationMetricType() const override {
        return ChunkOperationsStatistics::ChunkOperationType::kChunkReaper;
    }

private:
    /**
     * The commit is a single transaction, so it never leaves the shard catalog in an intermediate
     * state: on a non-retryable error it is abandoned, and the next round starts over.
     */
    bool _mustAlwaysMakeProgress() final {
        return false;
    }

    ExecutorFuture<void> _acquireLocksAsync(OperationContext* opCtx,
                                            std::shared_ptr<executor::ScopedTaskExecutor> executor,
                                            const CancellationToken& token) override;

    void _releaseLocks(OperationContext* opCtx) override;

    /**
     * The coordinator doesn't issue any retryable write with its session (its commit is a local
     * transaction), so there's nothing for a causality barrier to invalidate.
     */
    void _performCausalityBarrier(const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
                                  const CancellationToken& token) override {}

    ExecutorFuture<void> _runImpl(std::shared_ptr<executor::ScopedTaskExecutor> executor,
                                  const CancellationToken& token) noexcept override;

    /**
     * Throws ConflictingOperationInProgress if chunk operations are disallowed on the collection.
     */
    void _checkChunkOperationsAllowed(OperationContext* opCtx);

    void _reapChunks(OperationContext* opCtx);

    boost::optional<ScopedSplitMergeChunk> _scopedSplitMergeChunk;

    Atomic<int> _numReapedChunks{0};
};

}  // namespace mongo
