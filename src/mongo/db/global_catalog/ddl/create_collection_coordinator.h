// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status.h"
#include "mongo/bson/bsonmisc.h"
#include "mongo/bson/bsonobj.h"
#include "mongo/bson/bsonobjbuilder.h"
#include "mongo/db/global_catalog/ddl/create_collection_coordinator_document_gen.h"
#include "mongo/db/global_catalog/ddl/sharded_ddl_commands_gen.h"
#include "mongo/db/global_catalog/ddl/sharding_coordinator_service.h"
#include "mongo/db/global_catalog/ddl/sharding_ddl_coordinator.h"
#include "mongo/db/global_catalog/shard_key_pattern.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/namespace_string_util.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/query/write_ops/write_ops.h"
#include "mongo/db/s/config/initial_split_policy.h"
#include "mongo/db/session/logical_session_id_gen.h"
#include "mongo/db/shard_role/shard_catalog/participant_block_gen.h"
#include "mongo/db/shard_role/shard_catalog/shard_filtering_metadata_refresh.h"
#include "mongo/executor/scoped_task_executor.h"
#include "mongo/executor/task_executor.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/cancellation.h"
#include "mongo/util/future.h"
#include "mongo/util/modules.h"
#include "mongo/util/uuid.h"

#include <memory>
#include <string>

#include <boost/move/utility_core.hpp>
#include <boost/optional/optional.hpp>

namespace mongo {

namespace create_collection_util {
/**
 * Returns the optimization strategy for building initial chunks based on the input parameters
 * and the collection state.
 *
 * If dataShard is specified, isUnsplittable must be true, because we can only select the shard
 * that will hold the data for unsplittable collections.
 */
[[MONGO_MOD_NEEDS_REPLACEMENT]] std::unique_ptr<InitialSplitPolicy> createPolicy(
    OperationContext* opCtx,
    const ShardKeyPattern& shardKeyPattern,
    bool presplitHashedZones,
    std::vector<TagsType> tags,
    size_t numShards,
    bool collectionIsEmpty,
    bool isUnsplittable,
    boost::optional<ShardId> dataShard,
    boost::optional<std::vector<ShardId>> availableShardIds = boost::none);

/**
 * Generates, using a ShardsvrCreateCollectionRequest as source, a CreateCommand that
 * can be used with the command execution framework to create a collection on this
 * shard server.
 *
 * TODO(SERVER-81447): build CreateCommand by simply extracting CreateCollectionRequest
 * from ShardsvrCreateCollectionRequest. Also, see SERVER-65865.
 */
[[MONGO_MOD_NEEDS_REPLACEMENT]] CreateCommand makeCreateCommand(
    OperationContext* opCtx,
    const NamespaceString& nss,
    const ShardsvrCreateCollectionRequest& request);

}  // namespace create_collection_util

struct [[MONGO_MOD_NEEDS_REPLACEMENT]] OptionsAndIndexes {
    BSONObj options;
    std::vector<BSONObj> indexSpecs;
    BSONObj idIndexSpec;
};

class [[MONGO_MOD_NEEDS_REPLACEMENT]] CreateCollectionCoordinator
    : public RecoverableShardingDDLCoordinator<CreateCollectionCoordinatorDocument> {
public:
    CreateCollectionCoordinator(ShardingCoordinatorService* service, const BSONObj& initialState)
        : RecoverableShardingDDLCoordinator(service, "CreateCollectionCoordinator", initialState),
          _request(_doc.getShardsvrCreateCollectionRequest()),
          _critSecReason(BSON("command"
                              << "createCollection"
                              << "ns"
                              << NamespaceStringUtil::serialize(
                                     originalNss(), SerializationContext::stateDefault()))) {}

    ~CreateCollectionCoordinator() override = default;


    void checkIfOptionsConflict(const BSONObj& coorDoc) const override;

    void appendCommandInfo(BSONObjBuilder* cmdInfoBuilder) const override;

    CreateCollectionResponse getResult(OperationContext* opCtx);

    const ShardsvrCreateCollectionRequest& getOriginalRequest() {
        return _request;
    };

protected:
    const NamespaceString& nss() const override;

    bool isInCriticalSection(Phase phase) const override;

    // Concurrent creates of config.system.sessions (one per shard's LogicalSessionCache refresh)
    // can race with the lsidTTLIndex build started by the winning create. The failure is benign
    // and self-correcting on the next refresh, so don't log it at error severity.
    bool _shouldLogCompletionErrorAsWarning(const Status& status) const override {
        return status.code() == ErrorCodes::BackgroundOperationInProgressForNamespace &&
            originalNss() == NamespaceString::kLogicalSessionsNamespace;
    }

private:
    bool _mustAlwaysMakeProgress() override;

    ExecutorFuture<void> _runImpl(std::shared_ptr<executor::ScopedTaskExecutor> executor,
                                  const CancellationToken& token) noexcept override;

    ExecutorFuture<void> _cleanupOnAbort(std::shared_ptr<executor::ScopedTaskExecutor> executor,
                                         const CancellationToken& token,
                                         const Status& status) noexcept override;

    // Check the command arguments passed and validate that the collection has not been tracked from
    // another request.
    void _checkPreconditions(OperationContext* opCtx);

    // Enter to the critical section on the coordinator for the namespace and its buckets namespace.
    // Only blocks writes.
    void _enterWriteCriticalSectionOnCoordinator(OperationContext* opCtx);

    // Translate the request parameters and persist them in the coordinator document.
    void _translateRequestParameters(OperationContext* opCtx);

    // Enter to the critical section on the coordinator for the namespace and its buckets namespace.
    // Only blocks writes. Additionally, checks if the collection is empty and sets the
    // collectionExistsAndIsEmpty parameter on the coordiantor document.
    void _enterWriteCriticalSectionOnDataShardAndCheckCollectionEmpty(
        OperationContext* opCtx,
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
        const CancellationToken& token);

    // Clone the indexes from the data shard to the coordinator. This ensures that the coordinator
    // has the most up to date indexes.
    void _syncIndexesOnCoordinator(OperationContext* opCtx,
                                   const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
                                   const CancellationToken& token);

    // Ensure that the collection is created locally and build the shard key index if necessary.
    void _createCollectionOnCoordinator(
        OperationContext* opCtx,
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
        const CancellationToken& token);

    // Enter to the critical section on the specified shards. Blocks writes and reads.
    void _enterCriticalSectionOnShards(
        OperationContext* opCtx,
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
        const CancellationToken& token,
        const NamespaceString& nss,
        const std::vector<ShardId>& shardIds,
        CriticalSectionBlockTypeEnum blockType);

    // Enter to the critical section on all the shards. Blocks writes and reads.
    void _enterCriticalSection(OperationContext* opCtx,
                               const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
                               const CancellationToken& token);

    // Fetches the collection options and indexes from the specified shard.
    OptionsAndIndexes _getCollectionOptionsAndIndexes(OperationContext* opCtx,
                                                      const ShardId& fromShard);

    // Broadcast create collection to the other shards.
    void _createCollectionOnParticipants(
        OperationContext* opCtx,
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
        const CancellationToken& token);

    // Commits the create collection operation to the global catalog within a transaction.
    void _commitOnGlobalCatalog(OperationContext* opCtx,
                                const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
                                const CancellationToken& token);


    // Commits the create collection operation to the shard catalog with a command.
    void _commitOnShardCatalog(OperationContext* opCtx,
                               const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
                               const CancellationToken& token);

    // Ensure that the change stream event gets emitted and install the new filtering metadata.
    void _setPostCommitMetadata(OperationContext* opCtx,
                                const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
                                const CancellationToken& token);

    // Exit from the critical section on all the shards, unblocking reads and writes. On the
    // participant shards, it is set to clear the filtering metadata after exiting the critical
    // section.
    void _exitCriticalSection(OperationContext* opCtx,
                              const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
                              const CancellationToken& token);

    // Exit critical sections on participant shards.
    void _exitCriticalSectionOnShards(OperationContext* opCtx,
                                      bool throwIfReasonDiffers,
                                      std::shared_ptr<executor::ScopedTaskExecutor> executor,
                                      const CancellationToken& token,
                                      const std::vector<ShardId>& shardIds);

    // Support methods to generate the events required by change stream readers before/after the
    // commit to the global catalog.
    void _notifyChangeStreamReadersOnUpcomingCommit(
        OperationContext* opCtx,
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
        const CancellationToken& token);
    void _notifyChangeStreamReadersOnPlacementChanged(
        OperationContext* opCtx,
        const Timestamp& commitTime,
        const std::shared_ptr<executor::ScopedTaskExecutor>& executor,
        const CancellationToken& token);

    const mongo::ShardsvrCreateCollectionRequest _request;

    const BSONObj _critSecReason;

    // Set on successful completion of the coordinator
    boost::optional<CreateCollectionResponse> _result;

    // The fields below are populated on the first execution. They will need to be re-calculated on
    // following executions of the coordinator in case of error.
    boost::optional<UUID> _uuid;
    boost::optional<bool> _collectionEmpty;
    boost::optional<InitialSplitPolicy::ShardCollectionConfig> _initialChunks;
};

}  // namespace mongo
