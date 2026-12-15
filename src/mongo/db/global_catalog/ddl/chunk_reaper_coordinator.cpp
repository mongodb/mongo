// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#include "mongo/db/global_catalog/ddl/chunk_reaper_coordinator.h"

#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/bson/timestamp.h"
#include "mongo/db/global_catalog/type_chunk.h"
#include "mongo/db/global_catalog/type_chunk_range.h"
#include "mongo/db/keypattern.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/query/find_command.h"
#include "mongo/db/query/write_ops/write_ops_gen.h"
#include "mongo/db/query/write_ops/write_ops_parsers.h"
#include "mongo/db/shard_role/shard_catalog/commit_collection_metadata_locally.h"
#include "mongo/db/sharding_environment/grid.h"
#include "mongo/db/topology/sharding_state.h"
#include "mongo/db/transaction/transaction_api.h"
#include "mongo/executor/inline_executor.h"
#include "mongo/executor/task_executor_pool.h"
#include "mongo/logv2/log.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/fail_point.h"
#include "mongo/util/str.h"

#include <algorithm>
#include <utility>
#include <vector>

#define MONGO_LOGV2_DEFAULT_COMPONENT ::mongo::logv2::LogComponent::kSharding

namespace mongo {
namespace {

// Makes a reaping transaction attempt fail after finding the chunks to reap but before deleting
// them, with an error the transaction API would retry.
MONGO_FAIL_POINT_DEFINE(chunkReaperFailBeforeDeletingChunks);

}  // namespace

ChunkReaperCoordinator::ChunkReaperCoordinator(ShardingCoordinatorService* service,
                                               const BSONObj& initialStateDoc)
    : ChunkOperationShardingCoordinator(service, "ChunkReaperCoordinator", initialStateDoc) {}

BSONObj ChunkReaperCoordinator::makeReapableChunksFilter(const ShardId& shardId,
                                                         Timestamp cutTimestamp) {
    // When a chunk is owned by a different shard, it is no longer updated in this shard.
    // `onCurrentShardSince` thus records the time at which the chunk left this shard.
    return BSON(ChunkType::shard.ne(shardId.toString())
                << ChunkType::onCurrentShardSince.lt(cutTimestamp));
}

void ChunkReaperCoordinator::checkIfOptionsConflict(const BSONObj& doc) const {
    const auto otherDoc = ChunkReaperCoordinatorDocument::parse(
        doc, IDLParserContext("ChunkReaperCoordinatorDocument"));

    uassert(ErrorCodes::ConflictingOperationInProgress,
            str::stream() << "Another chunk reaper operation for namespace "
                          << nss().toStringForErrorMsg()
                          << " is being executed with different parameters",
            _doc.getCollectionUUID() == otherDoc.getCollectionUUID() &&
                _doc.getCutTimestamp() == otherDoc.getCutTimestamp() &&
                _doc.getMaxChunksToReap() == otherDoc.getMaxChunksToReap());
}

ExecutorFuture<void> ChunkReaperCoordinator::_acquireLocksAsync(
    OperationContext* opCtx,
    std::shared_ptr<executor::ScopedTaskExecutor> executor,
    const CancellationToken& token) {
    return ExecutorFuture<void>(**executor).then([this, anchor = shared_from_this()] {
        // This coordinator doesn't persist any state document, si it should never be recovered from
        // disk. `registerSplitOrMergeChunk` would deadlock if called during recovery, so tassert
        // here to fail loudly instead of deadlocking.
        tassert(14038602,
                "ChunkReaperCoordinator is never persisted, so it can't be recovered",
                !_recoveredFromDisk);

        auto opCtxHolder = makeOperationContext();
        auto* opCtx = opCtxHolder.get();
        // Span the whole shard key space, since the chunks to reap can be anywhere.
        _scopedSplitMergeChunk.emplace(
            uassertStatusOK(ActiveMigrationsRegistry::get(opCtx).registerSplitOrMergeChunk(
                opCtx, nss(), ChunkRange(kMinBSONKey, kMaxBSONKey))));
    });
}

void ChunkReaperCoordinator::_releaseLocks(OperationContext* opCtx) {
    _scopedSplitMergeChunk.reset();
}

ExecutorFuture<void> ChunkReaperCoordinator::_runImpl(
    std::shared_ptr<executor::ScopedTaskExecutor> executor,
    const CancellationToken& token) noexcept {
    // The coordinator doesn't go through any phase, so that its state document is never persisted.
    return ExecutorFuture<void>(**executor)
        .then([this, anchor = shared_from_this()] { _checkCriticalSection(); })
        .then([this, anchor = shared_from_this()] {
            auto opCtxHolder = makeOperationContext();
            auto* opCtx = opCtxHolder.get();
            _registerChunkOperationStarted(opCtx);
            _checkChunkOperationsAllowed(opCtx);
            _reapChunks(opCtx);
        })
        .onError([this, anchor = shared_from_this()](const Status& status) {
            // Non-retryable errors end the coordinator. Without a persisted document there's no
            // abort reason to persist through triggerCleanup, so count it as aborted here (only
            // successful coordinators reach _onCleanup).
            if (!_isRetriableErrorForDDLCoordinator(status)) {
                auto opCtxHolder = makeOperationContext();
                ShardingStatistics::get(opCtxHolder.get())
                    .chunkOperationsStatistics.registerAborted(chunkOperationMetricType());
            }
            return status;
        });
}

void ChunkReaperCoordinator::_checkChunkOperationsAllowed(OperationContext* opCtx) {
    // Checked after registering in the ActiveMigrationsRegistry. If setAllowChunkOperations
    // disallows chunk operations after this check, it waits for this coordinator to finish.
    auto [metadata, allowChunkOps] = _getCollectionMetadata(opCtx);
    // Check for concurrent renames by checking that the UUID matches.
    const auto& collectionUuid = _doc.getCollectionUUID();
    uassert(ErrorCodes::ConflictingOperationInProgress,
            str::stream() << "Can't reap the chunks of collection " << collectionUuid
                          << " because it's no longer named " << nss().toStringForErrorMsg(),
            metadata.hasRoutingTable() && metadata.uuidMatches(collectionUuid));

    uassert(ErrorCodes::ConflictingOperationInProgress,
            str::stream() << "Can't reap the chunks of " << nss().toStringForErrorMsg()
                          << " because chunk operations for this collection are disallowed. "
                             "'allowChunkOperations' flag is "
                          << allowChunkOps << "; 'allowMigrations' flag is "
                          << metadata.allowMigrations(),
            allowChunkOps && metadata.allowMigrations());
}

void ChunkReaperCoordinator::_reapChunks(OperationContext* opCtx) {
    const auto& collectionUuid = _doc.getCollectionUUID();
    const auto cutTimestamp = _doc.getCutTimestamp();
    const auto chunkFilter = [&] {
        BSONObjBuilder builder(
            makeReapableChunksFilter(ShardingState::get(opCtx)->shardId(), cutTimestamp));
        collectionUuid.appendToBuilder(&builder, ChunkType::collectionUUID.name());
        return builder.obj();
    }();
    const int maxChunksToReap = _doc.getMaxChunksToReap();
    bool attempted = false;
    int numReapedChunks = 0;

    // The chunk deletions and the history floor updates must be atomic: a chunk must never be gone
    // without the floor accounting for it.
    const auto reapChunks = [&](const txn_api::TransactionClient& txnClient, ExecutorPtr txnExec) {
        // The coordinator is serialized with the other chunk operations on the collection, so a
        // failed attempt (e.g. on a write conflict) is not expected. Rather than retrying the
        // transaction, fail the coordinator, and let the next round try again.
        uassert(14038603,
                "ChunkReaper: the transaction failed, not retrying it",
                !std::exchange(attempted, true));

        FindCommandRequest findRequest(NamespaceString::kConfigShardCatalogChunksNamespace);
        findRequest.setFilter(chunkFilter);
        findRequest.setLimit(maxChunksToReap);
        // Fetch everything in a single batch, which bounds the size of the delete below.
        findRequest.setBatchSize(maxChunksToReap);
        findRequest.setSingleBatch(true);
        // Only the chunk id (to delete it) is needed.
        findRequest.setProjection(BSON(ChunkType::name.name() << 1));

        BSONArrayBuilder chunkIds;
        for (auto& chunk : txnClient.exhaustiveFindSync(findRequest)) {
            chunkIds.append(chunk[ChunkType::name.name()]);
            numReapedChunks++;
        }
        if (numReapedChunks == 0) {
            return SemiFuture<void>::makeReady();
        }

        if (MONGO_unlikely(chunkReaperFailBeforeDeletingChunks.shouldFail())) {
            // Network errors thrown before commit are retried by the transaction API.
            uasserted(ErrorCodes::HostUnreachable,
                      "Failing ChunkReaper transaction due to "
                      "'chunkReaperFailBeforeDeletingChunks' failpoint");
        }

        write_ops::DeleteOpEntry deleteEntry;
        deleteEntry.setQ(BSON(ChunkType::name.name() << BSON("$in" << chunkIds.arr())));
        deleteEntry.setMulti(true);
        write_ops::DeleteCommandRequest deleteRequest(
            NamespaceString::kConfigShardCatalogChunksNamespace, {std::move(deleteEntry)});
        const auto deleteReply =
            txnClient.runCommandSync(DatabaseName::kConfig, deleteRequest.toBSON());
        uassertStatusOK(getStatusFromWriteCommandReply(deleteReply));
        uassert(14038604,
                "ChunkReaper: deleted a different number of chunks than the ones found",
                deleteReply["n"].numberLong() == static_cast<long long>(numReapedChunks));

        // Raise the history floor of the collection to the cut timestamp, never lower it.
        const bool updated = shard_catalog_commit::commitHistoryFloorLocally(
            txnClient, collectionUuid, cutTimestamp);

        // This could happen if e.g. minSnapshotHistoryWindowInSeconds changes. Shouldn't be a
        // common occurrence, so print a warning.
        if (!updated) {
            LOGV2_WARNING(14038605,
                          "ChunkReaper: history floor wasn't updated for deleted chunks",
                          logAttrs(nss()),
                          "collectionUuid"_attr = collectionUuid);
        }

        return SemiFuture<void>::makeReady();
    };

    auto executor = Grid::get(opCtx)->getExecutorPool()->getFixedExecutor();
    auto inlineExecutor = std::make_shared<executor::InlineExecutor>();
    txn_api::SyncTransactionWithRetries txn(opCtx, executor, nullptr, inlineExecutor);
    txn.run(opCtx, reapChunks);

    _numReapedChunks.store(numReapedChunks);
    if (numReapedChunks > 0) {
        LOGV2(14038600,
              "ChunkReaper: reaped chunks",
              logAttrs(nss()),
              "collectionUuid"_attr = collectionUuid,
              "numChunks"_attr = numReapedChunks,
              "historyFloor"_attr = cutTimestamp);
    }
}

}  // namespace mongo
